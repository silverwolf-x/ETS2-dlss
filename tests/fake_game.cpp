// Stand-in for eurotrucks2.exe. The renderer comes up and presents first; dinput8.dll (the proxy, found in the exe
// folder) is loaded at runtime. The proxy must still hook the swapchain that already exists, see the shaders created
// after it, capture a frame, draw its menu (CI has no key to press, so environment variables open the menu and ask for
// the capture) and leave ResizeBuffers working while the menu is up.
// Like ETS2, it takes DirectInput8Create from the proxy by name. Like an overlay, it points DirectInput's device methods
// elsewhere while the proxy hooks the game's keyboard, then puts them back: the proxy's hooks must still see the reads,
// and window messages must be held back too.
// Every frame also runs a small copy of ETS2's TAA offscreen: a depth packer reading view-space z from t12.w, then the
// resolve, its 14 constant rows written into a dynamic buffer and bound at an offset. The proxy must find both passes,
// read the render size and jitter where the game mapped them, and hand the frame to DLSS, or leave it to the TAA.
//   fake_game.exe        WARP device (CI): no DLSS, so the game's TAA keeps every frame
//   fake_game.exe --hw   high-performance GPU; with nvngx_dlss.dll next to it, DLSS must take the TAA's place
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dinput.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "contract.h"
#include "vtbl_slots.h"

using Microsoft::WRL::ComPtr;
namespace contract = ets2dlss::contract;

namespace {

constexpr float kClear[4] = {0.1f, 0.2f, 0.3f, 1.0f};
constexpr std::array kClearBytes{26, 51, 77};  // kClear as UNORM8, give or take rounding
// In the pixel shader's slot 0: the capture must dump these for the full-screen draw.
constexpr float kConstants[4] = {1.5f, -0.25f, 42.0f, 7.0f};
constexpr char kConstantsText[] = "1.5 -0.25 42 7";

using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, void*);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
GetDeviceStateFn g_realGetDeviceState = nullptr;
GetDeviceDataFn g_realGetDeviceData = nullptr;

// Stand-ins for an overlay's DirectInput methods: they pass every call on.
HRESULT STDMETHODCALLTYPE OverlayGetDeviceState(IDirectInputDevice8W* self, DWORD size, void* data) {
  return g_realGetDeviceState(self, size, data);
}
HRESULT STDMETHODCALLTYPE OverlayGetDeviceData(IDirectInputDevice8W* self, DWORD size, DIDEVICEOBJECTDATA* events,
                                               DWORD* count, DWORD flags) {
  return g_realGetDeviceData(self, size, events, count, flags);
}

// Points a vtable slot at a function and returns what it held.
void* SwapSlot(void* object, unsigned slot, void* function) {
  void** entry = *static_cast<void***>(object) + slot;
  DWORD protect = 0;
  VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &protect);
  void* previous = *entry;
  *entry = function;
  VirtualProtect(entry, sizeof(void*), protect, &protect);
  return previous;
}

// A full-screen triangle in the clear colour: the frame has a draw to capture, and the menu checks still find the clear
// colour wherever the menu is not. depth_main and taa_main stand in for ETS2's depth packer and TAA resolve.
constexpr char kShaderSource[] = R"(
struct Vertex { float4 position : SV_Position; float4 uv : TEXCOORD0; };
Vertex vs_main(uint id : SV_VertexID) {
  Vertex v;
  v.uv = float4((id << 1) & 2, id & 2, 0, 0);
  v.position = float4(v.uv.xy * float2(2, -2) + float2(-1, 1), 0, 1);
  return v;
}
float4 ps_main() : SV_Target { return float4(0.1, 0.2, 0.3, 1); }

cbuffer Taa : register(b0) { float4 c[14]; }
Texture2D<float4> color : register(t1);
Texture2D<float4> view : register(t12);
SamplerState colorSampler : register(s1);
float4 depth_main(Vertex v) : SV_Target { return view.Load(int3(v.position.xy, 0)).w; }
void taa_main(Vertex v, out float4 o0 : SV_Target0, out float4 o1 : SV_Target1) {
  o0 = color.SampleLevel(colorSampler, v.uv.xy + c[8].xy, 0);
  o1 = o0;
}
)";

// The TAA's constants, laid out the way ETS2 1.62 lays them out (see src/dlss.cpp), for a camera standing still.
constexpr UINT kTaaFirstConstant = 16;  // bound at an offset into the buffer, as the game binds it
constexpr UINT kTaaConstantCount = 16;  // offsets and counts go in steps of 16 constants
using TaaRows = std::array<std::array<float, 4>, 14>;
TaaRows MakeTaaRows(UINT width, UINT height) {
  const float w = static_cast<float>(width);
  const float h = static_cast<float>(height);
  return {{
      {1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, -1, -0.2f}, {0, 0, -1, 0},  // view to previous clip, near plane at 0.2
      {}, {}, {}, {},
      {0.25f / w, -0.125f / h, 0.1f, 0.1f},  // a jitter of (0.25, -0.125) render pixels, in UV
      {},
      {1, 1, 1, 1},  // UV scale
      {w, h, 1, 1},  // render size
      {},
      {1, -1, -2, 2},  // view rays: with rows 0-3, each pixel reprojects onto itself, give or take the jitter
  }};
}
constexpr float kScene[4] = {0.1f, 0.2f, 0.3f, -10.0f};  // the TAA's colour, with view-space z in w

int Fail(std::string_view what, HRESULT hr = S_OK) {
  std::println(stderr, "FAIL: {} (hr=0x{:08X})", what, static_cast<unsigned long>(hr));
  return 1;
}

std::filesystem::path ExeDir() {
  std::wstring buffer(32768, L'\0');
  buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
  return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path DataDir() { return ExeDir() / contract::kDataDirName; }

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::stringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

std::string ReadLog() { return ReadFile(DataDir() / contract::kLogFileName); }

ComPtr<IDXGIAdapter1> HighPerformanceAdapter() {
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
  }
  return adapter;
}

// An offscreen texture the TAA reads or draws to.
struct Target {
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11ShaderResourceView> view;
};

struct Game {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> swapChain;
  ComPtr<ID3D11VertexShader> vertexShader;
  ComPtr<ID3D11PixelShader> pixelShader;
  ComPtr<ID3D11Buffer> constants;
  ComPtr<ID3D11DeviceContext1> context1;  // binds the TAA's constants at an offset
  ComPtr<ID3D11PixelShader> depthShader;
  ComPtr<ID3D11PixelShader> taaShader;
  ComPtr<ID3D11Buffer> taaConstants;
  Target scene;  // the TAA's colour input, view-space z in w
  Target history;
  Target output;
  // WARP gets a small frame; a GPU gets the game's render size on the machine this was checked on.
  UINT taaWidth = 640;
  UINT taaHeight = 360;
  TaaRows taaRows = MakeTaaRows(640, 360);
  int stateFailures = 0;  // mismatches CheckTaaState found

  HRESULT Frame() {
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> view;
    HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &view);
    if (FAILED(hr)) return hr;
    context->ClearRenderTargetView(view.Get(), kClear);
    if (pixelShader) {
      D3D11_TEXTURE2D_DESC desc{};
      backBuffer->GetDesc(&desc);
      const D3D11_VIEWPORT viewport{.TopLeftX = 0.0f,
                                    .TopLeftY = 0.0f,
                                    .Width = static_cast<float>(desc.Width),
                                    .Height = static_cast<float>(desc.Height),
                                    .MinDepth = 0.0f,
                                    .MaxDepth = 1.0f};
      context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
      context->RSSetViewports(1, &viewport);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(vertexShader.Get(), nullptr, 0);
      context->PSSetShader(pixelShader.Get(), nullptr, 0);
      context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
      context->Draw(3, 0);
      context->OMSetRenderTargets(0, nullptr, nullptr);
    }
    if (taaShader) DrawTaa();
    return swapChain->Present(0, 0);
  }

  // The depth packer, then the TAA resolve. The constants are written into a dynamic buffer every frame, as the game
  // writes its ring of them.
  void DrawTaa() {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(taaConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
    std::memcpy(static_cast<std::byte*>(mapped.pData) + std::size_t{kTaaFirstConstant} * 16, taaRows.data(),
                sizeof(taaRows));
    context->Unmap(taaConstants.Get(), 0);
    context->ClearRenderTargetView(scene.target.Get(), kScene);
    const D3D11_VIEWPORT viewport{.TopLeftX = 0.0f,
                                  .TopLeftY = 0.0f,
                                  .Width = static_cast<float>(taaWidth),
                                  .Height = static_cast<float>(taaHeight),
                                  .MinDepth = 0.0f,
                                  .MaxDepth = 1.0f};
    context->RSSetViewports(1, &viewport);
    context1->PSSetConstantBuffers1(0, 1, taaConstants.GetAddressOf(), &kTaaFirstConstant, &kTaaConstantCount);
    context->OMSetRenderTargets(1, history.target.GetAddressOf(), nullptr);
    context->PSSetShaderResources(12, 1, scene.view.GetAddressOf());
    context->PSSetShader(depthShader.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11RenderTargetView* const targets[] = {output.target.Get(), history.target.Get()};
    context->OMSetRenderTargets(2, targets, nullptr);
    context->PSSetShaderResources(1, 1, scene.view.GetAddressOf());
    context->PSSetShader(taaShader.Get(), nullptr, 0);
    context->Draw(3, 0);
    CheckTaaState();
    ID3D11ShaderResourceView* const unbound[13]{};
    context->PSSetShaderResources(0, 13, unbound);
    context->OMSetRenderTargets(0, nullptr, nullptr);
  }

  // Right after the TAA draw, which the proxy may have drawn in the game's place: the game's state is as it set it up.
  void ExpectState(std::string_view what, const void* got, const void* expected) {
    if (got == expected) return;
    std::println(stderr, "FAIL: state after the TAA draw: {} got {} expected {}", what, got, expected);
    ++stateFailures;
  }
  void ExpectState(std::string_view what, UINT got, UINT expected) {
    if (got == expected) return;
    std::println(stderr, "FAIL: state after the TAA draw: {} got {} expected {}", what, got, expected);
    ++stateFailures;
  }
  void CheckTaaState() {
    ComPtr<ID3D11PixelShader> shader;
    context->PSGetShader(&shader, nullptr, nullptr);
    ExpectState("pixel shader", shader.Get(), taaShader.Get());
    ComPtr<ID3D11ShaderResourceView> color;
    context->PSGetShaderResources(1, 1, &color);
    ExpectState("PS t1", color.Get(), scene.view.Get());
    ComPtr<ID3D11Buffer> buffer;
    UINT first = 0;
    UINT count = 0;
    context1->PSGetConstantBuffers1(0, 1, &buffer, &first, &count);
    ExpectState("PS b0", buffer.Get(), taaConstants.Get());
    ExpectState("PS b0 first constant", first, kTaaFirstConstant);
    ExpectState("PS b0 constant count", count, kTaaConstantCount);
    std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rawTargets{};
    ComPtr<ID3D11DepthStencilView> depthTarget;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawTargets.data(), &depthTarget);
    std::array<ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
    for (std::size_t i = 0; i < targets.size(); ++i) targets[i].Attach(rawTargets[i]);
    const std::array<ID3D11RenderTargetView*, 2> expected{output.target.Get(), history.target.Get()};
    for (std::size_t i = 0; i < targets.size(); ++i) {
      ExpectState(std::format("RT{}", i), targets[i].Get(), i < expected.size() ? expected[i] : nullptr);
    }
    ExpectState("DSV", depthTarget.Get(), nullptr);
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    UINT viewportCount = static_cast<UINT>(viewports.size());
    context->RSGetViewports(&viewportCount, viewports.data());
    ExpectState("viewport count", viewportCount, 1u);
    ExpectState("viewport width", static_cast<UINT>(viewports[0].Width), taaWidth);
    ExpectState("viewport height", static_cast<UINT>(viewports[0].Height), taaHeight);
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&topology);
    ExpectState("topology", static_cast<UINT>(topology), static_cast<UINT>(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST));
  }

  // One pixel of the current back buffer. FLIP_SEQUENTIAL keeps what was presented two frames ago, menu included,
  // until the next Frame() clears it.
  std::array<std::uint8_t, 4> Pixel(UINT x, UINT y) {
    std::array<std::uint8_t, 4> rgba{};
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return rgba;
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    desc.Width = 1;
    desc.Height = 1;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return rgba;
    const D3D11_BOX box{.left = x, .top = y, .front = 0, .right = x + 1, .bottom = y + 1, .back = 1};
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, backBuffer.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      std::memcpy(rgba.data(), mapped.pData, rgba.size());
      context->Unmap(staging.Get(), 0);
    }
    return rgba;
  }
};

HRESULT Compile(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
  ComPtr<ID3DBlob> errors;
  const HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "fake_game", nullptr, nullptr, entry, target, 0,
                                0, &blob, &errors);
  if (FAILED(hr) && errors) std::println(stderr, "{}", static_cast<const char*>(errors->GetBufferPointer()));
  return hr;
}

// The name the proxy gives a shader: the first 8 bytes of the checksum that follows "DXBC".
std::string Fingerprint(ID3DBlob* blob) {
  std::uint64_t hash = 0;
  std::memcpy(&hash, static_cast<const std::byte*>(blob->GetBufferPointer()) + 4, sizeof(hash));
  return std::format("{:016x}", hash);
}

struct ShaderNames {
  std::string pixel;
  std::string taa;
  std::string depth;
};

HRESULT CreateTarget(ID3D11Device* device, UINT width, UINT height, Target& out) {
  const D3D11_TEXTURE2D_DESC desc{.Width = width,
                                  .Height = height,
                                  .MipLevels = 1,
                                  .ArraySize = 1,
                                  .Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
                                  .SampleDesc = {.Count = 1, .Quality = 0},
                                  .Usage = D3D11_USAGE_DEFAULT,
                                  .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                  .CPUAccessFlags = 0,
                                  .MiscFlags = 0};
  ComPtr<ID3D11Texture2D> texture;
  HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
  if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(texture.Get(), nullptr, &out.target);
  if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(texture.Get(), nullptr, &out.view);
  return hr;
}

HRESULT CreatePipeline(Game& game, ShaderNames& names) {
  ComPtr<ID3DBlob> vertexCode;
  ComPtr<ID3DBlob> pixelCode;
  ComPtr<ID3DBlob> depthCode;
  ComPtr<ID3DBlob> taaCode;
  HRESULT hr = Compile("vs_main", "vs_5_0", vertexCode);
  if (SUCCEEDED(hr)) hr = Compile("ps_main", "ps_5_0", pixelCode);
  if (SUCCEEDED(hr)) hr = Compile("depth_main", "ps_5_0", depthCode);
  if (SUCCEEDED(hr)) hr = Compile("taa_main", "ps_5_0", taaCode);
  if (FAILED(hr)) return hr;
  names = {.pixel = Fingerprint(pixelCode.Get()), .taa = Fingerprint(taaCode.Get()), .depth = Fingerprint(depthCode.Get())};
  // The proxy knows ETS2's TAA by fingerprint and reads this game's from the environment with the first pixel shader.
  const std::string taaShaders = names.taa + "," + names.depth;
  SetEnvironmentVariableW(contract::kTaaShadersEnv, std::wstring(taaShaders.begin(), taaShaders.end()).c_str());
  const auto pixel = [&game](ID3DBlob* code, ComPtr<ID3D11PixelShader>& shader) {
    return game.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
  };
  hr = game.device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr,
                                       &game.vertexShader);
  if (SUCCEEDED(hr)) hr = pixel(pixelCode.Get(), game.pixelShader);
  if (SUCCEEDED(hr)) hr = pixel(depthCode.Get(), game.depthShader);
  if (SUCCEEDED(hr)) hr = pixel(taaCode.Get(), game.taaShader);
  if (SUCCEEDED(hr)) hr = game.context.As(&game.context1);
  if (SUCCEEDED(hr)) hr = CreateTarget(game.device.Get(), game.taaWidth, game.taaHeight, game.scene);
  if (SUCCEEDED(hr)) hr = CreateTarget(game.device.Get(), game.taaWidth, game.taaHeight, game.history);
  if (SUCCEEDED(hr)) hr = CreateTarget(game.device.Get(), game.taaWidth, game.taaHeight, game.output);
  if (FAILED(hr)) return hr;
  D3D11_BUFFER_DESC desc{.ByteWidth = sizeof(kConstants), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
  const D3D11_SUBRESOURCE_DATA data{.pSysMem = kConstants, .SysMemPitch = 0, .SysMemSlicePitch = 0};
  if (FAILED(hr = game.device->CreateBuffer(&desc, &data, &game.constants))) return hr;
  desc.ByteWidth = 4096;
  desc.Usage = D3D11_USAGE_DYNAMIC;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  return game.device->CreateBuffer(&desc, nullptr, &game.taaConstants);
}

// Polls the proxy's log until every marker is in it, presenting a frame each time round if given a game. On timeout,
// prints what is missing and the log.
bool WaitForLog(std::span<const std::string> markers, Game* game) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  for (;;) {
    if (game != nullptr) {
      if (const HRESULT hr = game->Frame(); FAILED(hr)) {
        Fail("Present after the proxy loaded", hr);
        return false;
      }
    }
    const std::string log = ReadLog();
    const bool complete = std::ranges::all_of(markers, [&log](const std::string& marker) { return log.contains(marker); });
    if (complete) return true;
    if (std::chrono::steady_clock::now() > deadline) {
      for (const std::string& marker : markers) {
        if (!log.contains(marker)) std::println(stderr, "FAIL: log lacks '{}'", marker);
      }
      std::println("--- log ---\n{}", log);
      return false;
    }
    Sleep(10);
  }
}

// With the menu open the game's input is held back: DirectInput reads, through the methods put back after the proxy
// hooked, and key presses in window messages; a key release still gets through.
int CheckInputHeldBack(HWND window, IDirectInputDevice8W* keyboard) {
  int failures = 0;
  std::array<BYTE, 256> keys{};
  keyboard->GetDeviceState(static_cast<DWORD>(keys.size()), keys.data());  // not acquired, so it fails, but is seen
  const std::string read = std::format("{}: keyboard via GetDeviceState", contract::kInputRead);
  if (!WaitForLog(std::span(&read, 1), nullptr)) failures += Fail("a DirectInput read bypassed the hook");
  MSG msg{};
  PostMessageW(window, WM_KEYDOWN, 'W', 0x00110001);
  if (!PeekMessageW(&msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) || msg.message != WM_NULL) {
    failures += Fail("WM_KEYDOWN reached the window with the menu open");
  }
  PostMessageW(window, WM_KEYUP, 'W', static_cast<LPARAM>(0xC0110001));
  if (!PeekMessageW(&msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) || msg.message != WM_KEYUP) {
    failures += Fail("WM_KEYUP held back with the menu open");
  }
  return failures;
}

int CheckCapture(const std::string& pixelShader) {
  std::filesystem::path path;
  std::error_code ignored;
  for (const auto& entry : std::filesystem::directory_iterator(DataDir() / contract::kCapturesDirName, ignored)) {
    path = entry.path();
  }
  if (path.empty()) return Fail("no capture file");
  const std::string capture = ReadFile(path);
  std::println("--- capture ---\n{}", capture);
  int failures = 0;
  const std::string expected[] = {"Draw(3,0) ", "ps=" + pixelShader, kConstantsText, pixelShader + ".ps asm"};
  for (const std::string& text : expected) {
    if (!capture.contains(text)) {
      std::println(stderr, "FAIL: capture lacks '{}'", text);
      ++failures;
    }
  }
  const std::string listing = ReadFile(DataDir() / contract::kShadersDirName / (pixelShader + ".ps.asm"));
  if (!listing.contains("ps_5_0")) failures += Fail("no ps_5_0 disassembly of the captured shader");
  return failures;
}

bool DiffersFromClear(const std::array<std::uint8_t, 4>& rgba, int tolerance) {
  for (std::size_t c = 0; c < kClearBytes.size(); ++c) {
    if (std::abs(static_cast<int>(rgba[c]) - kClearBytes[c]) > tolerance) return true;
  }
  return false;
}

// The menu sits at (24, 24) at these sizes: (28, 60) is inside its body, the far corner is outside it.
bool MenuVisible(Game& game, UINT width, UINT height) {
  for (int i = 0; i < 3; ++i) {
    if (FAILED(game.Frame())) return false;
  }
  const auto inside = game.Pixel(28, 60);
  const auto corner = game.Pixel(width - 4, height - 4);
  std::println("{}x{}: menu pixel {},{},{}; corner {},{},{}", width, height, inside[0], inside[1], inside[2], corner[0],
               corner[1], corner[2]);
  return DiffersFromClear(inside, 10) && !DiffersFromClear(corner, 1);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const bool hardware = argc > 1 && std::wstring_view(argv[1]) == L"--hw";

  const WNDCLASSW windowClass{
      .lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"ets2dlss_fake_game"};
  RegisterClassW(&windowClass);
  HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"fake game", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                nullptr, windowClass.hInstance, nullptr);
  if (window == nullptr) return Fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));

  ComPtr<IDXGIAdapter1> adapter;
  if (hardware) {
    adapter = HighPerformanceAdapter();
    if (!adapter) return Fail("no hardware adapter");
  }
  Game game;
  if (hardware) {
    game.taaWidth = 2560;
    game.taaHeight = 2000;
    game.taaRows = MakeTaaRows(game.taaWidth, game.taaHeight);
  }
  // 11.1: the TAA's constants are bound at an offset, as ETS2 binds them.
  constexpr D3D_FEATURE_LEVEL kLevel = D3D_FEATURE_LEVEL_11_1;
  HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, 0, &kLevel,
                                 1, D3D11_SDK_VERSION, &game.device, nullptr, &game.context);
  if (FAILED(hr)) return Fail("D3D11CreateDevice", hr);

  ComPtr<IDXGIDevice> dxgiDevice;
  ComPtr<IDXGIAdapter> deviceAdapter;
  ComPtr<IDXGIFactory> factory;
  if (FAILED(hr = game.device.As(&dxgiDevice)) || FAILED(hr = dxgiDevice->GetAdapter(&deviceAdapter)) ||
      FAILED(hr = deviceAdapter->GetParent(IID_PPV_ARGS(&factory)))) {
    return Fail("reach the DXGI factory", hr);
  }
  DXGI_SWAP_CHAIN_DESC desc{.BufferDesc = {.Width = 640, .Height = 360, .Format = DXGI_FORMAT_R8G8B8A8_UNORM},
                            .SampleDesc = {.Count = 1, .Quality = 0},
                            .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
                            .BufferCount = 2,
                            .OutputWindow = window,
                            .Windowed = TRUE,
                            .SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL};
  if (FAILED(hr = factory->CreateSwapChain(game.device.Get(), &desc, &game.swapChain))) return Fail("CreateSwapChain", hr);

  // The renderer runs before input exists.
  for (int frame = 0; frame < 3; ++frame) {
    if (FAILED(hr = game.Frame())) return Fail("Present before the proxy loads", hr);
  }

  // A clean data directory, so nothing from an earlier run satisfies the checks, with shader dumping switched on.
  std::error_code ignored;
  std::filesystem::remove_all(DataDir(), ignored);
  std::filesystem::create_directories(DataDir(), ignored);
  WritePrivateProfileStringW(contract::kSettingsSection, contract::kDumpShadersKey, L"1",
                             (DataDir() / contract::kSettingsFileName).c_str());
  SetEnvironmentVariableW(contract::kOpenMenuEnv, L"1");
  SetEnvironmentVariableW(contract::kCaptureEnv, L"1");

  // DirectInput as the proxy forwards to it, loaded first, with its device methods pointed at an overlay's.
  const HMODULE system = LoadLibraryW(L"\\\\.\\GLOBALROOT\\SystemRoot\\System32\\dinput8.dll");
  const auto systemCreate = reinterpret_cast<CreateFn>(system != nullptr ? GetProcAddress(system, "DirectInput8Create") : nullptr);
  ComPtr<IDirectInput8W> earlyInput;
  ComPtr<IDirectInputDevice8W> earlyKeyboard;
  if (systemCreate == nullptr ||
      FAILED(hr = systemCreate(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &earlyInput, nullptr)) ||
      FAILED(hr = earlyInput->CreateDevice(GUID_SysKeyboard, &earlyKeyboard, nullptr))) {
    return Fail("DirectInput keyboard before the proxy", hr);
  }
  g_realGetDeviceState = reinterpret_cast<GetDeviceStateFn>(
      SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceState, reinterpret_cast<void*>(&OverlayGetDeviceState)));
  g_realGetDeviceData = reinterpret_cast<GetDeviceDataFn>(
      SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceData, reinterpret_cast<void*>(&OverlayGetDeviceData)));

  // By path: by name, the loader would hand back the DirectInput already loaded.
  HMODULE proxy = LoadLibraryW((ExeDir() / L"dinput8.dll").c_str());
  if (proxy == nullptr) return Fail("LoadLibraryW(dinput8.dll)", HRESULT_FROM_WIN32(GetLastError()));
  wchar_t proxyPath[MAX_PATH]{};
  GetModuleFileNameW(proxy, proxyPath, MAX_PATH);
  if (!std::filesystem::equivalent(proxyPath, ExeDir() / L"dinput8.dll", ignored)) {
    return Fail("dinput8.dll did not come from the exe folder");
  }

  const auto create = reinterpret_cast<CreateFn>(GetProcAddress(proxy, "DirectInput8Create"));
  ComPtr<IDirectInput8W> input;
  ComPtr<IDirectInputDevice8W> keyboard;
  if (create == nullptr) return Fail("the proxy does not export DirectInput8Create");
  if (FAILED(hr = create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &input, nullptr)) ||
      FAILED(hr = input->CreateDevice(GUID_SysKeyboard, &keyboard, nullptr))) {
    return Fail("DirectInput keyboard through the proxy", hr);
  }
  HMODULE owner = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(create), &owner);
  if (owner != proxy) return Fail("DirectInput8Create is forwarded, so the proxy never sees the game's devices");

  // The proxy hooks from its own thread. Shaders made once its hooks are in must be seen, though the device is older.
  const std::string hooks[] = {
      std::string(contract::kHooked) + " IDXGISwapChain::Present ",
      std::string(contract::kHooked) + " ID3D11Device::CreatePixelShader ",
      std::string(contract::kHooked) + " ID3D11DeviceContext::Draw ",
      std::string(contract::kGameDevice) + ": keyboard (W)",
      std::string(contract::kHooked) + " IDirectInput8W::CreateDevice ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceState ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceData ",
      std::string(contract::kHooked) + " GetMessageW ",
      std::string(contract::kHooked) + " PeekMessageW ",
      std::string(contract::kSlotRedirected) + " ",
  };
  if (!WaitForLog(hooks, nullptr)) return 1;
  // The overlay puts DirectInput's methods back: from here on reads go straight to DirectInput's own code.
  SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceState, reinterpret_cast<void*>(g_realGetDeviceState));
  SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceData, reinterpret_cast<void*>(g_realGetDeviceData));
  ShaderNames shaders;
  if (FAILED(hr = CreatePipeline(game, shaders))) return Fail("shaders, constants and targets for the frame", hr);

  const std::string milestones[] = {
      contract::kFirstPresent,
      contract::kNgxInit,
      contract::kOverlayDrawn,
      // The default key, named as the footer shows it ("Num 0" once, from a scan code without its extended bit).
      std::string(contract::kMenuKey) + " Insert (45)",
      contract::kCaptureWritten,
      // Both TAA passes found, the constants read where the game mapped them, and the frame handed to DLSS; on WARP
      // DLSS cannot run, and the game's TAA keeps the frame.
      std::string(contract::kTaaShader) + ": taa " + shaders.taa,
      std::string(contract::kTaaShader) + ": depth " + shaders.depth,
      std::format("{}: render {}x{}, jitter (0.2500, -0.1250) px", contract::kTaaConstants, game.taaWidth, game.taaHeight),
      // The swapchain is 640x360: the TAA matches it on WARP; on a GPU it runs at the game's scaled scene size.
      hardware ? std::format("{}: TAA {}x{}, output 640x360", contract::kRenderScale, game.taaWidth, game.taaHeight)
               : std::format("{}: TAA {}x{} matches output", contract::kRenderScale, game.taaWidth, game.taaHeight),
      std::string(contract::kDlssPipeline) + ": ready",
      hardware ? std::format("{}: DLAA {}x{}", contract::kDlssActive, game.taaWidth, game.taaHeight)
               : std::string(contract::kDlssFallback) + ": DLSS 不可用",
      // On a GPU, DLSS's first frame must also finish there.
      hardware ? std::string(contract::kDlssGpu) + ": 1 frames finished" : std::string(contract::kDlssPipeline) + ": ready",
  };
  if (!WaitForLog(milestones, &game)) return 1;

  // One more frame, now that DLSS has had its go at the TAA: every TAA draw so far must have left the game's state alone.
  hr = game.Frame();
  int failures = FAILED(hr) ? Fail("Present after the milestones", hr) : 0;
  if (game.stateFailures != 0) failures += Fail("the game's state changed across the TAA draw");
  failures += CheckCapture(shaders.pixel);
  failures += CheckInputHeldBack(window, keyboard.Get());
  if (!MenuVisible(game, 640, 360)) failures += Fail("menu not on the back buffer");
  // Like the game on a mode change: the proxy must hold no reference to the back buffer.
  game.context->ClearState();
  if (FAILED(hr = game.swapChain->ResizeBuffers(0, 800, 450, DXGI_FORMAT_UNKNOWN, 0))) {
    failures += Fail("ResizeBuffers with the menu open", hr);
  } else {
    if (!MenuVisible(game, 800, 450)) failures += Fail("menu not on the back buffer after ResizeBuffers");
    // The TAA keeps its size while the output grew, as when the game's Scaling is not 100%: the proxy says so.
    const std::string scaled =
        std::format("{}: TAA {}x{}, output 800x450", contract::kRenderScale, game.taaWidth, game.taaHeight);
    if (!WaitForLog(std::span(&scaled, 1), &game)) failures += Fail("no render scale mismatch after ResizeBuffers");
  }
  // On a GPU, DLSS keeps running for a while: a GPU hang only shows once the driver has reset the device, two seconds
  // or more later.
  if (hardware) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    int frames = 0;
    while (std::chrono::steady_clock::now() < end && SUCCEEDED(hr = game.Frame())) ++frames;
    const HRESULT removed = game.device->GetDeviceRemovedReason();
    std::println("{} frames with DLSS on; last Present 0x{:08X}, device removed reason 0x{:08X}", frames,
                 static_cast<unsigned long>(hr), static_cast<unsigned long>(removed));
    if (FAILED(hr) || FAILED(removed)) failures += Fail("the device was lost while DLSS ran", FAILED(removed) ? removed : hr);
  }

  std::println("--- log ---\n{}", ReadLog());
  return failures == 0 ? 0 : 1;
}
