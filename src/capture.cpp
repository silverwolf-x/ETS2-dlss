#include "capture.h"

#include <windows.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "contract.h"
#include "runtime.h"

namespace ets2dlss::capture {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::array<std::string_view, 3> kStageNames{"vs", "ps", "cs"};
constexpr UINT kMaxConstantBytes = 1024;  // per buffer: 16 matrices

struct Shader {
  std::uint64_t hash;
  Stage stage;
};

std::shared_mutex g_shaderMutex;
// By object address. A released shader's entry stays until a new shader takes the address.
std::unordered_map<const void*, Shader> g_shaders;
std::atomic<bool> g_dumpShaders{false};
std::atomic<bool> g_requested{false};

struct Recording {
  std::string header;
  std::string resources;
  std::string calls;
  std::unordered_map<const void*, int> ids;          // resource -> rN, numbered as first seen
  std::unordered_map<std::uint64_t, Stage> shaders;  // used by this frame
  int count = 0;
};

std::mutex g_recordMutex;           // deferred contexts may record on other threads
Recording* g_recording = nullptr;   // under g_recordMutex
thread_local bool t_recording = false;  // the copy and map a constant dump makes must not record themselves
std::string g_lastFile;             // render thread

template <class... Args>
void Append(std::string& out, std::format_string<Args...> format, Args&&... args) {
  std::format_to(std::back_inserter(out), format, std::forward<Args>(args)...);
}

}  // namespace

// "DXBC" is followed by a 128-bit checksum of the rest of the blob: its first half names the shader at no cost.
std::uint64_t Fingerprint(const void* bytecode, std::size_t length) {
  const auto* bytes = static_cast<const unsigned char*>(bytecode);
  std::uint64_t hash = 0;
  if (length >= 12 && std::memcmp(bytes, "DXBC", 4) == 0) {
    std::memcpy(&hash, bytes + 4, sizeof(hash));
    return hash;
  }
  hash = 14695981039346656037ull;  // FNV-1a for anything that is not DXBC
  for (std::size_t i = 0; i < length; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  return hash;
}

namespace {

std::string ShaderName(std::uint64_t hash, Stage stage) {
  return std::format("{:016x}.{}", hash, kStageNames[static_cast<std::size_t>(std::to_underlying(stage))]);
}

std::filesystem::path ShaderFile(std::string_view name, std::string_view extension) {
  std::string file(name);
  file += extension;
  return DataDir() / contract::kShadersDirName / file;
}

void DumpBytecode(std::uint64_t hash, Stage stage, const void* bytecode, std::size_t length) {
  static std::once_flag madeDir;
  std::call_once(madeDir, [] {
    std::error_code ignored;
    std::filesystem::create_directories(DataDir() / contract::kShadersDirName, ignored);
  });
  // CREATE_NEW: a shader the game creates again is skipped, and two threads never write one file.
  const HANDLE file = CreateFileW(ShaderFile(ShaderName(hash, stage), ".dxbc").c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, bytecode, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(file);
}

// Views, buffers and shaders the Get* calls handed out with a reference.
template <class T, std::size_t N>
struct Bound {
  T* items[N]{};
  Bound() = default;
  Bound(const Bound&) = delete;
  Bound& operator=(const Bound&) = delete;
  ~Bound() {
    for (T* item : items) {
      if (item != nullptr) item->Release();
    }
  }
};

void DescribeResource(std::string& out, int id, ID3D11Resource* resource) {
  D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  resource->GetType(&dimension);
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11Buffer> buffer;
  if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    Append(out, "r{} tex2d {}x{} f{} mips {} array {} msaa {} usage {} bind 0x{:X} misc 0x{:X}\n", id, desc.Width,
           desc.Height, std::to_underlying(desc.Format), desc.MipLevels, desc.ArraySize, desc.SampleDesc.Count,
           std::to_underlying(desc.Usage), desc.BindFlags, desc.MiscFlags);
  } else if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&buffer)))) {
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    Append(out, "r{} buffer {} bytes usage {} bind 0x{:X} misc 0x{:X} stride {}\n", id, desc.ByteWidth,
           std::to_underlying(desc.Usage), desc.BindFlags, desc.MiscFlags, desc.StructureByteStride);
  } else {
    Append(out, "r{} dimension {}\n", id, std::to_underlying(dimension));
  }
}

int ResourceId(Recording& r, ID3D11Resource* resource) {
  const auto [it, added] = r.ids.try_emplace(resource, static_cast<int>(r.ids.size()));
  if (added) DescribeResource(r.resources, it->second, resource);
  return it->second;
}

std::string ShaderLabel(Recording& r, const void* shader) {
  if (shader == nullptr) return "-";
  std::shared_lock lock(g_shaderMutex);
  const auto it = g_shaders.find(shader);
  if (it == g_shaders.end()) return std::format("unknown@{}", shader);  // created before the hooks went in
  r.shaders.try_emplace(it->second.hash, it->second.stage);
  return std::format("{:016x}", it->second.hash);
}

template <class Desc, class View, std::size_t N>
void AppendViews(Recording& r, const char* label, const Bound<View, N>& views) {
  std::string list;
  for (std::size_t slot = 0; slot < N; ++slot) {
    View* view = views.items[slot];
    if (view == nullptr) continue;
    Desc desc{};
    view->GetDesc(&desc);
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    if (!list.empty()) list += ' ';
    Append(list, "{}:r{}/f{}", slot, ResourceId(r, resource.Get()), std::to_underlying(desc.Format));
  }
  if (!list.empty()) Append(r.calls, " {}=[{}]", label, list);
}

// The bytes a shader sees: with D3D11.1 binding, a window of the buffer.
void DumpConstants(std::string& out, ID3D11DeviceContext* context, std::size_t slot, ID3D11Buffer* buffer, UINT offset,
                   UINT bytes) {
  D3D11_BUFFER_DESC desc{};
  buffer->GetDesc(&desc);
  ComPtr<ID3D11Device> device;
  buffer->GetDevice(&device);
  D3D11_BUFFER_DESC stagingDesc{};
  stagingDesc.ByteWidth = desc.ByteWidth;
  stagingDesc.Usage = D3D11_USAGE_STAGING;
  stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Buffer> staging;
  if (FAILED(device->CreateBuffer(&stagingDesc, nullptr, &staging))) return;
  context->CopyResource(staging.Get(), buffer);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
  const auto* values = reinterpret_cast<const float*>(static_cast<const std::byte*>(mapped.pData) + offset);
  Append(out, "\n    cb{}:", slot);
  for (UINT i = 0; i < bytes / 4; ++i) {
    out += i != 0 && i % 4 == 0 ? " | " : " ";
    Append(out, "{}", values[i]);
  }
  context->Unmap(staging.Get(), 0);
}

void AppendConstants(Recording& r, ID3D11DeviceContext* context, Stage stage, bool dump) {
  constexpr UINT kSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
  Bound<ID3D11Buffer, kSlots> buffers;
  UINT first[kSlots]{};
  UINT count[kSlots]{};
  ComPtr<ID3D11DeviceContext1> context1;
  if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context1)))) {
    if (stage == Stage::Compute) {
      context1->CSGetConstantBuffers1(0, kSlots, buffers.items, first, count);
    } else {
      context1->PSGetConstantBuffers1(0, kSlots, buffers.items, first, count);
    }
  } else if (stage == Stage::Compute) {
    context->CSGetConstantBuffers(0, kSlots, buffers.items);
  } else {
    context->PSGetConstantBuffers(0, kSlots, buffers.items);
  }
  std::string list;
  UINT offsets[kSlots]{};
  UINT sizes[kSlots]{};
  for (UINT slot = 0; slot < kSlots; ++slot) {
    if (buffers.items[slot] == nullptr) continue;
    D3D11_BUFFER_DESC desc{};
    buffers.items[slot]->GetDesc(&desc);
    offsets[slot] = std::min(first[slot] * 16, desc.ByteWidth);
    sizes[slot] = desc.ByteWidth - offsets[slot];
    if (count[slot] != 0) sizes[slot] = std::min(sizes[slot], count[slot] * 16);
    if (!list.empty()) list += ' ';
    Append(list, "{}:r{}/{}B", slot, ResourceId(r, buffers.items[slot]), desc.ByteWidth);
    if (offsets[slot] != 0) Append(list, "@{}", offsets[slot]);
  }
  if (!list.empty()) Append(r.calls, " cb=[{}]", list);
  // Reading back needs Map, which only the immediate context has.
  if (!dump || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
  for (UINT slot = 0; slot < kSlots; ++slot) {
    if (buffers.items[slot] == nullptr) continue;
    DumpConstants(r.calls, context, slot, buffers.items[slot], offsets[slot], std::min(sizes[slot], kMaxConstantBytes));
  }
}

void DescribeDraw(Recording& r, ID3D11DeviceContext* context, bool fullscreen) {
  ComPtr<ID3D11VertexShader> vertexShader;
  ComPtr<ID3D11PixelShader> pixelShader;
  context->VSGetShader(&vertexShader, nullptr, nullptr);
  context->PSGetShader(&pixelShader, nullptr, nullptr);
  Append(r.calls, " vs={} ps={}", ShaderLabel(r, vertexShader.Get()), ShaderLabel(r, pixelShader.Get()));
  D3D11_VIEWPORT viewport{};
  UINT viewports = 1;
  context->RSGetViewports(&viewports, &viewport);
  if (viewports != 0) {
    Append(r.calls, " vp={}x{}", viewport.Width, viewport.Height);
    if (viewport.TopLeftX != 0.0f || viewport.TopLeftY != 0.0f) Append(r.calls, "+{}+{}", viewport.TopLeftX, viewport.TopLeftY);
  }
  Bound<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
  Bound<ID3D11DepthStencilView, 1> depth;
  context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets.items, depth.items);
  AppendViews<D3D11_RENDER_TARGET_VIEW_DESC>(r, "rt", targets);
  AppendViews<D3D11_DEPTH_STENCIL_VIEW_DESC>(r, "ds", depth);
  Bound<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> inputs;
  context->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, inputs.items);
  AppendViews<D3D11_SHADER_RESOURCE_VIEW_DESC>(r, "srv", inputs);
  AppendConstants(r, context, Stage::Pixel, fullscreen);
}

void DescribeDispatch(Recording& r, ID3D11DeviceContext* context) {
  ComPtr<ID3D11ComputeShader> computeShader;
  context->CSGetShader(&computeShader, nullptr, nullptr);
  Append(r.calls, " cs={}", ShaderLabel(r, computeShader.Get()));
  Bound<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> inputs;
  context->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, inputs.items);
  AppendViews<D3D11_SHADER_RESOURCE_VIEW_DESC>(r, "srv", inputs);
  Bound<ID3D11UnorderedAccessView, D3D11_PS_CS_UAV_REGISTER_COUNT> outputs;
  context->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, outputs.items);
  AppendViews<D3D11_UNORDERED_ACCESS_VIEW_DESC>(r, "uav", outputs);
  AppendConstants(r, context, Stage::Compute, true);
}

bool Disassemble(const std::string& name) {
  const std::filesystem::path listing = ShaderFile(name, ".asm");
  std::error_code ignored;
  if (std::filesystem::exists(listing, ignored)) return true;
  std::ifstream in(ShaderFile(name, ".dxbc"), std::ios::binary);
  if (!in) return false;
  const std::vector<char> code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  ComPtr<ID3DBlob> text;
  if (FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text))) return false;
  const auto* chars = static_cast<const char*>(text->GetBufferPointer());
  std::size_t length = text->GetBufferSize();
  while (length != 0 && chars[length - 1] == '\0') --length;
  std::ofstream(listing, std::ios::binary).write(chars, static_cast<std::streamsize>(length));
  return true;
}

void Finish(Recording& r) {
  const std::filesystem::path dir = DataDir() / contract::kCapturesDirName;
  std::error_code ignored;
  std::filesystem::create_directories(dir, ignored);
  SYSTEMTIME now{};
  GetLocalTime(&now);
  const std::filesystem::path path = dir / std::format("frame_{:04}{:02}{:02}_{:02}{:02}{:02}_{:03}.txt", now.wYear,
                                                       now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                                                       now.wMilliseconds);
  std::string shaders;
  for (const auto& [hash, stage] : r.shaders) {
    const std::string name = ShaderName(hash, stage);
    const char* state = Disassemble(name) ? "asm"
                        : g_dumpShaders.load(std::memory_order_relaxed) ? "no bytecode"
                                                                        : "DumpShaders=0";
    Append(shaders, "{} {}\n", name, state);
  }
  std::ofstream file(path, std::ios::binary);
  file << r.header << "\n## resources\n" << r.resources << "\n## calls\n" << r.calls << "\n## shaders\n" << shaders;
  file.close();  // complete on disk before the log line announces it
  g_lastFile = Utf8(path.filename().wstring());
  spdlog::info("{}: {} ({} calls, {} resources, {} shaders)", contract::kCaptureWritten, Utf8(path.wstring()), r.count,
               r.ids.size(), r.shaders.size());
}

}  // namespace

void SetDumpShaders(bool dump) { g_dumpShaders.store(dump, std::memory_order_relaxed); }

void OnShaderCreated(Stage stage, const void* bytecode, std::size_t length, const void* shader) {
  const std::uint64_t hash = Fingerprint(bytecode, length);
  {
    std::unique_lock lock(g_shaderMutex);
    g_shaders.insert_or_assign(shader, Shader{hash, stage});
  }
  if (g_dumpShaders.load(std::memory_order_relaxed)) DumpBytecode(hash, stage, bytecode, length);
}

void Record(ID3D11DeviceContext* context, const Call& call) {
  if (t_recording) return;
  t_recording = true;
  {
    std::scoped_lock lock(g_recordMutex);
    if (g_recording != nullptr) {
      Recording& r = *g_recording;
      Append(r.calls, "#{} {}(", r.count++, call.name);
      for (bool first = true; const long long arg : std::span(call.args).first(static_cast<std::size_t>(call.argc))) {
        if (!first) r.calls += ',';
        first = false;
        Append(r.calls, "{}", arg);
      }
      r.calls += ')';
      if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) r.calls += " deferred";
      switch (call.kind) {
        case Kind::Draw: DescribeDraw(r, context, call.fullscreen); break;
        case Kind::Dispatch: DescribeDispatch(r, context); break;
        case Kind::Copy:
          Append(r.calls, " dst=r{} src=r{}", ResourceId(r, call.dst), ResourceId(r, call.src));
          break;
        case Kind::Execute: break;
      }
      r.calls += '\n';
    }
  }
  t_recording = false;
}

void Request() {
  g_requested.store(true, std::memory_order_relaxed);
  spdlog::info("capture requested");
}

void AfterPresent(IDXGISwapChain* swapChain) {
  if (!g_requested.exchange(false, std::memory_order_relaxed)) return;
  auto recording = std::make_unique<Recording>();
  DXGI_SWAP_CHAIN_DESC desc{};
  swapChain->GetDesc(&desc);
  Append(recording->header,
         "# ets2dlss {} frame capture: one frame, Present to Present\n# swapchain {}x{} f{}\n"
         "# formats are DXGI_FORMAT values; rN are resources, numbered as first seen\n",
         ETS2DLSS_VERSION, desc.BufferDesc.Width, desc.BufferDesc.Height, std::to_underlying(desc.BufferDesc.Format));
  {
    std::scoped_lock lock(g_recordMutex);
    g_recording = recording.release();
  }
  detail::active.store(true, std::memory_order_relaxed);
}

void BeforePresent() {
  if (!Active()) return;
  detail::active.store(false, std::memory_order_relaxed);
  std::unique_ptr<Recording> recording;
  {
    std::scoped_lock lock(g_recordMutex);
    recording.reset(std::exchange(g_recording, nullptr));
  }
  if (recording) Finish(*recording);
}

const std::string& LastFile() { return g_lastFile; }

}  // namespace ets2dlss::capture
