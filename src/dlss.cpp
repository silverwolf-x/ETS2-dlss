#include "dlss.h"

#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <expected>
#include <format>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capture.h"
#include "context_lock.h"
#include "contract.h"
#include "ngx.h"
#include "settings.h"

namespace ets2dlss::dlss {
namespace {

using Microsoft::WRL::ComPtr;

// ETS2 1.62's TAA resolve and the pass before it that packs depth for it, by the checksum in their DXBC headers. The
// TAA reads colour from t1, per-pixel flags from t15 and 14 rows of cb0; the packer reads view-space z from t12.w.
constexpr std::uint64_t kTaaShader = 0xb5bb6baa6b3e199eull;
constexpr std::uint64_t kDepthShader = 0xbc2b24341f2a4a6cull;
constexpr UINT kColorSlot = 1;
constexpr UINT kOutputSlot = 2;  // free in the TAA: the resolve below reads DLSS's output from it
constexpr UINT kViewZSlot = 12;
// cb0 rows: 0-3 current view to previous clip, 8.xy jitter in UV, 10 UV scale, 11.xy render size, 13 view rays.
constexpr UINT kTaaRows = 14;
constexpr UINT kJitterRow = 8;
constexpr UINT kSizeRow = 11;
constexpr UINT kScaleRow = 10;
constexpr UINT kRowBytes = 16;
constexpr UINT kGroupSize = 8;  // numthreads below

// Depth and camera motion for DLSS, per render pixel. Motion is the TAA's own reprojection: the point is rebuilt from
// view-space depth along the jittered view ray, taken to the previous frame's clip space by rows 0-3, and the jitter
// added back, which leaves previous minus current un-jittered UV. No dilation: DLSS does its own. The UV scales (rows 10
// and 11) are left out here and in the resolve: Inspect takes only frames where they are 1.
constexpr std::string_view kInputsSource = R"(
cbuffer Taa : register(b0) { float4 c[14]; }
Texture2D<float4> view : register(t0);
RWTexture2D<float> depthOut : register(u0);
RWTexture2D<float2> motionOut : register(u1);
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
  float z = view.Load(int3(id, 0)).w;
  float d = z < 0 ? -z : 65504;
  float2 uv = (float2(id) + 0.5) / c[11].xy;
  float4 p = float4(-d * float3(c[13].xy + uv * c[10].zw * c[13].zw, 1), 1);
  float3 clip = float3(dot(c[0], p), dot(c[1], p), dot(c[3], p));
  float2 motion = 0;
  if (clip.z > 0) motion = (clip.xy / clip.z * float2(0.5, -0.5) + 0.5 + c[8].xy) - uv;
  motionOut[id] = motion;
  depthOut[id] = saturate(-c[2].w / d);
}
)";

// Drawn in the TAA's place, with its targets, vertices, constants, colour and flags still bound: RT0 gets DLSS's colour
// with the alpha the TAA would pass on, RT1 the same colour as next frame's history with the TAA's flag bit, so the
// game's TAA carries on from it when DLSS is switched off.
constexpr std::string_view kResolveSource = R"(
cbuffer Taa : register(b0) { float4 c[14]; }
Texture2D<float4> color : register(t1);
Texture2D<float4> upscaled : register(t2);
Texture2D<uint4> flags : register(t15);
SamplerState colorSampler : register(s1);
void main(float4 position : SV_Position, float4 uv : TEXCOORD0, out float4 o0 : SV_Target0, out float4 o1 : SV_Target1) {
  int3 pixel = int3(uv.xy * c[11].xy, 0);
  float3 rgb = upscaled.Load(pixel).rgb;
  o0 = float4(rgb, color.SampleLevel(colorSampler, uv.xy + c[8].xy, 0).a);
  o1 = float4(rgb, (flags.Load(pixel).x & 1) ? 1 : 0);
}
)";

struct Fingerprints {
  std::uint64_t taa = kTaaShader;
  std::uint64_t depth = kDepthShader;
};

// The game's, or the stand-in game's from kTaaShadersEnv ("taa,depth" in hex).
Fingerprints GameShaders() {
  Fingerprints shaders;
  std::array<wchar_t, 64> value{};
  const DWORD length = GetEnvironmentVariableW(contract::kTaaShadersEnv, value.data(), static_cast<DWORD>(value.size()));
  if (length == 0 || length >= value.size()) return shaders;
  wchar_t* end = nullptr;
  shaders.taa = std::wcstoull(value.data(), &end, 16);
  if (end != nullptr && *end == L',') shaders.depth = std::wcstoull(end + 1, nullptr, 16);
  return shaders;
}

// Developer bisection (Settings::dlssSkip): the stages left out.
constexpr unsigned kSkipInputs = 1;
constexpr unsigned kSkipNgx = 2;
constexpr unsigned kSkipResolve = 4;

std::atomic<ID3D11PixelShader*> g_taaShader{nullptr};
std::atomic<ID3D11PixelShader*> g_depthShader{nullptr};

// Dynamic constant buffers the TAA has read from, and where the game last mapped each. Only the render thread adds a
// buffer, and keeps a reference to it, so an address never comes to name another buffer. Slots fill from the front;
// g_watchedSlots counts the ones in use, so Map looks at no slot at all until the TAA has been seen.
struct Watched {
  std::atomic<ID3D11Resource*> buffer{nullptr};
  std::atomic<void*> data{nullptr};
};
constexpr std::size_t kWatchedSlots = 8;
std::array<Watched, kWatchedSlots> g_watched;
std::atomic<std::size_t> g_watchedSlots{0};
// Render thread only.
std::array<ComPtr<ID3D11Buffer>, kWatchedSlots> g_watchedRefs;
std::size_t g_nextWatched = 0;  // the slot the next buffer not yet watched takes, round-robin
bool g_evictionLogged = false;

std::atomic<bool> g_applied{false};  // Apply has run: the settings below are the ini's
std::atomic<bool> g_enabled{false};
std::atomic<int> g_preset{0};
std::atomic<bool> g_invertJitter{false};
std::atomic<unsigned> g_skip{0};
// The swapchain's size, set by the thread that presents: width in the high half, 0 before the first Present.
std::atomic<std::uint64_t> g_outputSize{0};

// Render thread from here on.

// The TAA's bindings as last checked, so a frame that binds the same objects skips the queries. The references keep
// the addresses from coming to name other objects while they are compared against.
struct Bindings {
  ComPtr<ID3D11ShaderResourceView> colorView;
  ComPtr<ID3D11RenderTargetView> targetView;
  ComPtr<ID3D11Resource> color;              // colorView's texture, for NGX
  ngx::Size size;                            // {} when the colour input and the target differ in size
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the colour view's, or its texture's when the view leaves it open
  ComPtr<ID3D11Buffer> constants;
  UINT constantBytes = 0;
  bool dynamic = false;
  ComPtr<ID3D11ShaderResourceView> viewZ;
  bool viewZValid = false;
};

struct Pipeline {
  ID3D11DeviceContext* immediate = nullptr;  // the context this was made for; device keeps it alive
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext1> context;
  ComPtr<ID3D11ComputeShader> inputs;
  ComPtr<ID3D11PixelShader> resolve;
  bool broken = false;
  ngx::Size size;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // of the output texture
  ComPtr<ID3D11Texture2D> depth;
  ComPtr<ID3D11Texture2D> motion;
  ComPtr<ID3D11Texture2D> output;
  ComPtr<ID3D11UnorderedAccessView> depthView;
  ComPtr<ID3D11UnorderedAccessView> motionView;
  ComPtr<ID3D11ShaderResourceView> outputView;
  ComPtr<ID3D11Query> heartbeat;
  std::uint64_t beatFrames = 0;  // DLSS frames before the pending heartbeat; 0 when none is pending
  std::uint64_t nextBeat = 1;
  Bindings bound;
};

Pipeline g;
// The context Resolve last locked and its ID3D11Multithread, queried once per context.
struct LockTarget {
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Multithread> multithread;
};
LockTarget g_lock;
ComPtr<ID3D11ShaderResourceView> g_viewZ;  // from the depth packer, until the TAA pass after it
std::uint64_t g_taaFrame = 0;               // depth packer draws so far
std::uint64_t g_resolvedFrame = 0;          // the last of them DLSS drew
std::uint64_t g_evaluations = 0;
bool g_active = false;
bool g_constantsLogged = false;
ngx::Size g_reportedSize;  // what RenderSize() hands out, as last set
std::vector<std::string> g_logged;
// The TAA's size against the output. A pair counts once it has held for kScaleSettleFrames TAA frames in a row, so the
// frames between the game resizing the swapchain and re-creating its targets go unreported; each pair is logged once.
constexpr unsigned kScaleSettleFrames = 3;
RenderScale g_scaleSeen;
unsigned g_scaleFrames = 0;
std::vector<RenderScale> g_scalesLogged;

// Also read by the menu, on the thread that presents.
std::mutex g_statusMutex;
std::string g_status = "未检测到游戏的 TAA";
ngx::Size g_renderSize;  // the game's TAA, once its constants matched its colour input
RenderScale g_scale;     // the pair last settled; render == output when the game does not scale

void SetStatus(std::string status) {
  const std::lock_guard lock(g_statusMutex);
  g_status = std::move(status);
}

// Takes the status lock only when the size changed.
void ReportRenderSize(ngx::Size size) {
  if (size == g_reportedSize) return;
  g_reportedSize = size;
  const std::lock_guard lock(g_statusMutex);
  g_renderSize = size;
}

// Each TAA frame whose constants checked out: one atomic load and a compare while nothing changes.
void CheckRenderScale(ngx::Size render) {
  const std::uint64_t packed = g_outputSize.load(std::memory_order_relaxed);
  const RenderScale scale{.render = render,
                          .output = {.width = static_cast<unsigned>(packed >> 32),
                                     .height = static_cast<unsigned>(packed & 0xFFFFFFFFu)}};
  if (scale.output.width == 0) return;
  if (scale != g_scaleSeen) {
    g_scaleSeen = scale;
    g_scaleFrames = 0;
  }
  if (g_scaleFrames == kScaleSettleFrames || ++g_scaleFrames < kScaleSettleFrames) return;
  {
    const std::lock_guard lock(g_statusMutex);
    g_scale = scale;
  }
  if (std::ranges::contains(g_scalesLogged, scale)) return;
  g_scalesLogged.push_back(scale);
  if (scale.render == scale.output) {
    spdlog::info("{}: TAA {}x{} matches output", contract::kRenderScale, render.width, render.height);
    return;
  }
  spdlog::info("{}: TAA {}x{}, output {}x{} — game scaling is not 100%; DLAA runs at the scene size and the game scales it "
               "to the output; set the game's scaling to 100% for native DLAA",
               contract::kRenderScale, render.width, render.height, scale.output.width, scale.output.height);
}

// The same reason frame after frame costs one compare: only this thread writes g_status, so it reads it without the lock.
bool Fallback(std::string_view reason) {
  if (reason == g_status) return false;
  g_active = false;
  if (!std::ranges::contains(g_logged, reason)) {
    spdlog::info("{}: {}", contract::kDlssFallback, reason);
    g_logged.emplace_back(reason);
  }
  SetStatus(std::string(reason));
  return false;
}

std::unexpected<std::string_view> Reject(std::string_view reason) { return std::unexpected(reason); }

ID3D11Multithread* Multithread(ID3D11DeviceContext* context) {
  if (context != g_lock.context.Get()) {
    g_lock.context = context;
    g_lock.multithread = MultithreadOf(context);
  }
  return g_lock.multithread.Get();
}

// An event query behind DLSS's work at 1, 10, 100... frames: once it completes, every DLSS frame up to it has finished on
// the GPU, so a GPU hang shows how far DLSS got. The frames in between issue nothing.
void Heartbeat(ID3D11DeviceContext* context) {
  if (!g.heartbeat) return;
  if (g.beatFrames != 0) {
    if (context->GetData(g.heartbeat.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    spdlog::info("{}: {} frames finished", contract::kDlssGpu, g.beatFrames);
    g.beatFrames = 0;
    g.nextBeat *= 10;
  }
  if (g_evaluations < g.nextBeat) return;
  context->End(g.heartbeat.Get());
  g.beatFrames = g_evaluations;
}

// The game's constants, read where it wrote them. D3D11 does not promise that memory after Unmap: a fault leaves the
// frame to the game, and the values are checked against the render size before use.
bool ReadGuarded(void* out, const void* from, std::size_t size) {
  __try {
    std::memcpy(out, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Where the game last mapped buffer; nullptr until it maps it again after the TAA is first seen reading it. A buffer not
// watched yet takes the next slot in turn, the oldest buffer's once all are taken, so buffers the TAA has moved on from
// never hold every slot.
const void* MappedAddress(ID3D11Buffer* buffer) {
  const ID3D11Resource* const resource = buffer;
  const std::size_t used = g_watchedSlots.load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < used; ++i) {
    const Watched& watched = g_watched[i];
    if (watched.buffer.load(std::memory_order_acquire) == resource) return watched.data.load(std::memory_order_acquire);
  }
  const std::size_t i = g_nextWatched++ % kWatchedSlots;
  if (used == kWatchedSlots && !g_evictionLogged) {
    g_evictionLogged = true;
    spdlog::info("{}: more than {} constant buffers, watching them in turn", contract::kTaaConstants, kWatchedSlots);
  }
  // Emptied before it names the new buffer, and the old buffer let go only after that.
  g_watched[i].data.store(nullptr, std::memory_order_release);
  g_watched[i].buffer.store(buffer, std::memory_order_release);
  g_watchedRefs[i] = buffer;
  if (used < kWatchedSlots) g_watchedSlots.store(used + 1, std::memory_order_release);
  return nullptr;
}

// A new device: the buffers watched so far were the old one's.
void ForgetWatched() {
  g_watchedSlots.store(0, std::memory_order_release);
  for (std::size_t i = 0; i < kWatchedSlots; ++i) {
    g_watched[i].data.store(nullptr, std::memory_order_release);
    g_watched[i].buffer.store(nullptr, std::memory_order_release);
    g_watchedRefs[i].Reset();
  }
  g_nextWatched = 0;
}

D3D11_TEXTURE2D_DESC TextureDesc(ID3D11Resource* resource) {
  D3D11_TEXTURE2D_DESC desc{};
  ComPtr<ID3D11Texture2D> texture;
  if (resource != nullptr && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) texture->GetDesc(&desc);
  return desc;
}

bool Compile(std::string_view source, const char* target, ComPtr<ID3DBlob>& code) {
  ComPtr<ID3DBlob> errors;
  const HRESULT hr = D3DCompile(source.data(), source.size(), "ets2dlss", nullptr, nullptr, "main", target,
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (FAILED(hr)) {
    spdlog::error("{}: {} did not compile: {}", contract::kDlssPipeline, target,
                  errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
  }
  return SUCCEEDED(hr);
}

bool CreatePipeline(ID3D11DeviceContext* context) {
  // Every frame after the first: the same immediate context, so the same device. No GetDevice.
  if (context == g.immediate) [[likely]] return !g.broken;
  ComPtr<ID3D11Device> device;
  context->GetDevice(&device);
  if (g.device == device) {
    g.immediate = context;
    return !g.broken;
  }
  ngx::ReleaseFeature();
  g = {};
  g.device = device;
  g.immediate = context;
  // NGX starts over on this device.
  ForgetWatched();
  ngx::Init(device.Get());
  ComPtr<ID3DBlob> inputs;
  ComPtr<ID3DBlob> resolve;
  g.broken = !(SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&g.context))) && Compile(kInputsSource, "cs_5_0", inputs) &&
               Compile(kResolveSource, "ps_5_0", resolve) &&
               SUCCEEDED(device->CreateComputeShader(inputs->GetBufferPointer(), inputs->GetBufferSize(), nullptr, &g.inputs)) &&
               SUCCEEDED(device->CreatePixelShader(resolve->GetBufferPointer(), resolve->GetBufferSize(), nullptr, &g.resolve)));
  if (g.broken) {
    spdlog::error("{}: failed", contract::kDlssPipeline);
    return false;
  }
  const D3D11_QUERY_DESC event{.Query = D3D11_QUERY_EVENT, .MiscFlags = 0};
  if (FAILED(device->CreateQuery(&event, &g.heartbeat))) spdlog::warn("{}: no GPU heartbeat", contract::kDlssPipeline);
  ID3D11Multithread* const multithread = Multithread(context);
  const bool shared = multithread != nullptr && multithread->GetMultithreadProtected() != FALSE;
  spdlog::info("{}: ready, multithread protected {}", contract::kDlssPipeline, shared);
  return true;
}

bool CreateTargets(ngx::Size size, DXGI_FORMAT colorFormat) {
  if (g.size == size && g.format == colorFormat) return true;
  g.size = {};
  const auto texture = [size](DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& out) {
    const D3D11_TEXTURE2D_DESC desc{.Width = size.width,
                                    .Height = size.height,
                                    .MipLevels = 1,
                                    .ArraySize = 1,
                                    .Format = format,
                                    .SampleDesc = {.Count = 1, .Quality = 0},
                                    .Usage = D3D11_USAGE_DEFAULT,
                                    .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                                    .CPUAccessFlags = 0,
                                    .MiscFlags = 0};
    out.Reset();
    return SUCCEEDED(g.device->CreateTexture2D(&desc, nullptr, &out));
  };
  g.depthView.Reset();
  g.motionView.Reset();
  g.outputView.Reset();
  if (!(texture(DXGI_FORMAT_R32_FLOAT, g.depth) && texture(DXGI_FORMAT_R16G16_FLOAT, g.motion) &&
        texture(colorFormat, g.output) && SUCCEEDED(g.device->CreateUnorderedAccessView(g.depth.Get(), nullptr, &g.depthView)) &&
        SUCCEEDED(g.device->CreateUnorderedAccessView(g.motion.Get(), nullptr, &g.motionView)) &&
        SUCCEEDED(g.device->CreateShaderResourceView(g.output.Get(), nullptr, &g.outputView)))) {
    return false;
  }
  g.size = size;
  g.format = colorFormat;
  return true;
}

// The colour input and target as last checked, again only when the game bound other views.
void CheckViews(Bindings& b, ComPtr<ID3D11ShaderResourceView>&& colorView, ComPtr<ID3D11RenderTargetView>&& targetView) {
  if (colorView.Get() == b.colorView.Get() && targetView.Get() == b.targetView.Get()) return;
  ComPtr<ID3D11Resource> color;
  ComPtr<ID3D11Resource> target;
  colorView->GetResource(&color);
  targetView->GetResource(&target);
  const D3D11_TEXTURE2D_DESC colorDesc = TextureDesc(color.Get());
  const D3D11_TEXTURE2D_DESC targetDesc = TextureDesc(target.Get());
  // The view's format: a typeless texture leaves it to the view. DLSS's output gets the same.
  D3D11_SHADER_RESOURCE_VIEW_DESC colorViewDesc{};
  colorView->GetDesc(&colorViewDesc);
  const ngx::Size size{colorDesc.Width, colorDesc.Height};
  const bool matching = size.width != 0 && size == ngx::Size{targetDesc.Width, targetDesc.Height};
  b.colorView = std::move(colorView);
  b.targetView = std::move(targetView);
  b.color = std::move(color);
  b.size = matching ? size : ngx::Size{};
  b.format = colorViewDesc.Format != DXGI_FORMAT_UNKNOWN ? colorViewDesc.Format : colorDesc.Format;
}

// What one TAA pass hands DLSS, once it checked out.
struct TaaFrame {
  ID3D11Resource* color = nullptr;  // held by g.bound
  ID3D11Buffer* constants = nullptr;
  UINT firstConstant = 0;
  UINT constantCount = 0;
  ngx::Size size;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  float jitterX = 0.0f;  // render pixels
  float jitterY = 0.0f;
};

// The TAA pass's inputs, checked in this order; the first that fails is the frame's fallback reason. Descriptions come
// from g.bound while the game binds the same objects; the constants are read and checked every frame.
std::expected<TaaFrame, std::string_view> Inspect(ID3D11DeviceContext* context) {
  ComPtr<ID3D11ShaderResourceView> colorView;
  ComPtr<ID3D11RenderTargetView> targetView;
  ComPtr<ID3D11Buffer> constants;
  UINT first = 0;
  UINT count = 0;
  context->PSGetShaderResources(kColorSlot, 1, &colorView);
  context->OMGetRenderTargets(1, &targetView, nullptr);
  g.context->PSGetConstantBuffers1(0, 1, &constants, &first, &count);
  if (!colorView || !targetView || !constants || count < kTaaRows) return Reject("TAA 的输入不全");
  Bindings& b = g.bound;
  CheckViews(b, std::move(colorView), std::move(targetView));
  const ngx::Size size = b.size;
  if (size.width == 0) return Reject("TAA 的输入输出尺寸不同");
  if (constants.Get() != b.constants.Get()) {
    D3D11_BUFFER_DESC bufferDesc{};
    constants->GetDesc(&bufferDesc);
    b.constants = constants;
    b.constantBytes = bufferDesc.ByteWidth;
    b.dynamic = bufferDesc.Usage == D3D11_USAGE_DYNAMIC;
  }
  if (!b.dynamic || (first + kTaaRows) * kRowBytes > b.constantBytes) return Reject("TAA 的常量不在动态缓冲里");
  const void* const mapped = MappedAddress(constants.Get());
  if (mapped == nullptr) return Reject("等游戏再写一次 TAA 的常量");
  std::array<std::array<float, 4>, kTaaRows - kJitterRow> rows{};  // rows 8 to 13
  if (!ReadGuarded(rows.data(), static_cast<const std::byte*>(mapped) + std::size_t{first + kJitterRow} * kRowBytes,
                   sizeof(rows))) {
    return Reject("读不到 TAA 的常量");
  }
  const std::array<float, 4>& sizeRow = rows[kSizeRow - kJitterRow];
  const float jitterX = rows[0][0] * static_cast<float>(size.width);
  const float jitterY = rows[0][1] * static_cast<float>(size.height);
  if (sizeRow[0] != static_cast<float>(size.width) || sizeRow[1] != static_cast<float>(size.height) ||
      !(std::abs(jitterX) <= 1.0f) || !(std::abs(jitterY) <= 1.0f)) {
    return Reject("TAA 的常量和渲染尺寸对不上");
  }
  ReportRenderSize(size);
  CheckRenderScale(size);
  if (!g_constantsLogged) {
    g_constantsLogged = true;
    spdlog::info("{}: render {}x{}, jitter ({:.4f}, {:.4f}) px", contract::kTaaConstants, size.width, size.height, jitterX,
                 jitterY);
  }
  // The inputs shader and the resolve take the TAA's UV as the colour texture's own: no scaling to a part of it.
  const std::array<float, 4>& scaleRow = rows[kScaleRow - kJitterRow];
  if (sizeRow[2] != 1.0f || sizeRow[3] != 1.0f || scaleRow[0] != 1.0f || scaleRow[1] != 1.0f) {
    return Reject("TAA 的UV 缩放不是 1");
  }
  if (!g_viewZ) return Reject("这一帧没有视图深度");
  if (g_viewZ.Get() != b.viewZ.Get()) {
    D3D11_SHADER_RESOURCE_VIEW_DESC viewZDesc{};
    g_viewZ->GetDesc(&viewZDesc);
    b.viewZ = g_viewZ;
    b.viewZValid =
        viewZDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && viewZDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  }
  if (!b.viewZValid) return Reject("视图深度的格式不对");
  return TaaFrame{.color = b.color.Get(),
                  .constants = b.constants.Get(),
                  .firstConstant = first,
                  .constantCount = count,
                  .size = size,
                  .format = b.format,
                  .jitterX = jitterX,
                  .jitterY = jitterY};
}

// Fills g.depth and g.motion, and puts back the compute bindings it replaced.
void DispatchInputs(ID3D11DeviceContext* context, const TaaFrame& frame) {
  const auto bind = [context](ID3D11ComputeShader* shader, ID3D11ShaderResourceView* view, ID3D11UnorderedAccessView* depth,
                              ID3D11UnorderedAccessView* motion, ID3D11Buffer* constants, UINT first, UINT count) {
    constexpr UINT kKeepCounters[] = {~0u, ~0u};
    ID3D11UnorderedAccessView* const outputs[] = {depth, motion};
    context->CSSetUnorderedAccessViews(0, 2, outputs, kKeepCounters);
    context->CSSetShaderResources(0, 1, &view);
    // Plain first, for a buffer the game bound without a range: the count read back for one is unspecified, and the
    // runtime drops a ranged call with an invalid count.
    context->CSSetConstantBuffers(0, 1, &constants);
    if (count != 0) g.context->CSSetConstantBuffers1(0, 1, &constants, &first, &count);
    context->CSSetShader(shader, nullptr, 0);
  };
  ComPtr<ID3D11ComputeShader> shader;
  ComPtr<ID3D11ShaderResourceView> view;
  ComPtr<ID3D11UnorderedAccessView> depth;
  ComPtr<ID3D11UnorderedAccessView> motion;
  ComPtr<ID3D11Buffer> constants;
  UINT first = 0;
  UINT count = 0;
  context->CSGetShader(&shader, nullptr, nullptr);
  context->CSGetShaderResources(0, 1, &view);
  context->CSGetUnorderedAccessViews(0, 1, &depth);
  context->CSGetUnorderedAccessViews(1, 1, &motion);
  g.context->CSGetConstantBuffers1(0, 1, &constants, &first, &count);
  bind(g.inputs.Get(), g_viewZ.Get(), g.depthView.Get(), g.motionView.Get(), frame.constants, frame.firstConstant,
       frame.constantCount);
  context->Dispatch((frame.size.width + kGroupSize - 1) / kGroupSize, (frame.size.height + kGroupSize - 1) / kGroupSize, 1);
  bind(shader.Get(), view.Get(), depth.Get(), motion.Get(), constants.Get(), first, count);
}

// The TAA pass, with the game's state as it set it up for its own shader, taa.
bool Resolve(ID3D11DeviceContext* context, ID3D11PixelShader* taa, UINT start, DrawFn draw) {
  // The settings arrive with the first Present; a TAA pass drawn before that is the game's, with nothing to report.
  if (!g_applied.load(std::memory_order_acquire)) return false;
  if (!g_enabled.load(std::memory_order_relaxed)) {
    ngx::ReleaseFeature();
    return Fallback("已关闭，游戏自己的 TAA 在用");
  }
  const ContextLock lock(Multithread(context));
  if (!CreatePipeline(context)) return Fallback("DLSS 的着色器建不起来，见日志");
  const std::expected<TaaFrame, std::string_view> checked = Inspect(context);
  if (!checked) return Fallback(checked.error());
  const TaaFrame& frame = *checked;
  if (const ngx::Status& status = ngx::GetStatus(); !status.available) {
    return Fallback(std::format("DLSS 不可用：{}", status.detail));
  }
  // A new size (the game re-made its targets, e.g. for another Scaling): new textures, and DLSS starts its history over.
  const bool resized = g.size != frame.size;
  if (!CreateTargets(frame.size, frame.format)) return Fallback("建不了 DLSS 的纹理");

  const unsigned skip = g_skip.load(std::memory_order_relaxed);
  const float sign = g_invertJitter.load(std::memory_order_relaxed) ? -1.0f : 1.0f;
  // Our own passes put back the few bindings they replace. NGX needs no guard: on D3D11 it preserves the immediate
  // context's state itself (DLSS Programming Guide, "Contexts and Command Lists").
  if ((skip & kSkipInputs) == 0) DispatchInputs(context, frame);
  if ((skip & kSkipNgx) == 0 &&
      !ngx::Evaluate(context, {.color = frame.color,
                               .depth = g.depth.Get(),
                               .motion = g.motion.Get(),
                               .output = g.output.Get(),
                               .size = frame.size,
                               .jitterX = sign * frame.jitterX,
                               .jitterY = sign * frame.jitterY,
                               .reset = resized || g_resolvedFrame + 1 != g_taaFrame,
                               .preset = g_preset.load(std::memory_order_relaxed)})) {
    return Fallback("DLSS 运行失败，见日志");
  }
  ++g_evaluations;
  Heartbeat(context);
  g_resolvedFrame = g_taaFrame;
  if ((skip & kSkipResolve) != 0) return false;

  ComPtr<ID3D11ShaderResourceView> replaced;
  context->PSGetShaderResources(kOutputSlot, 1, &replaced);
  context->PSSetShaderResources(kOutputSlot, 1, g.outputView.GetAddressOf());
  context->PSSetShader(g.resolve.Get(), nullptr, 0);
  draw(context, 3, start);
  context->PSSetShader(taa, nullptr, 0);
  context->PSSetShaderResources(kOutputSlot, 1, replaced.GetAddressOf());
  if (!g_active) {
    g_active = true;
    spdlog::info("{}: DLAA {}x{}, preset {}, jitter sign {}", contract::kDlssActive, frame.size.width, frame.size.height,
                 g_preset.load(std::memory_order_relaxed), sign);
    SetStatus(std::format("已接管：DLAA {}×{}", frame.size.width, frame.size.height));
  }
  return true;
}

}  // namespace

void OnPixelShader(const void* bytecode, std::size_t length, ID3D11PixelShader* shader) {
  static const Fingerprints shaders = GameShaders();
  const std::uint64_t hash = capture::Fingerprint(bytecode, length);
  if (hash != shaders.taa && hash != shaders.depth) return;
  (hash == shaders.taa ? g_taaShader : g_depthShader).store(shader, std::memory_order_release);
  spdlog::info("{}: {} {:016x} at {}", contract::kTaaShader, hash == shaders.taa ? "taa" : "depth", hash,
               static_cast<void*>(shader));
}

void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, void* data) {
  const std::size_t used = g_watchedSlots.load(std::memory_order_acquire);
  if (used == 0 || resource == nullptr) return;
  for (std::size_t i = 0; i < used; ++i) {
    Watched& watched = g_watched[i];
    if (watched.buffer.load(std::memory_order_acquire) != resource) continue;
    // A deferred context's mapping belongs to its recording, not to what the immediate context draws with.
    if (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) watched.data.store(data, std::memory_order_release);
    return;
  }
}

bool Draw(ID3D11DeviceContext* context, unsigned vertices, unsigned start, DrawFn draw) {
  if (vertices != 3) return false;
  ID3D11PixelShader* const taa = g_taaShader.load(std::memory_order_acquire);
  ID3D11PixelShader* const depth = g_depthShader.load(std::memory_order_acquire);
  if (taa == nullptr && depth == nullptr) return false;
  ComPtr<ID3D11PixelShader> bound;
  context->PSGetShader(&bound, nullptr, nullptr);
  if (!bound || (bound.Get() != taa && bound.Get() != depth)) return false;
  if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
  if (bound.Get() == depth) {
    // The depth packer starts a frame's TAA work, on the thread that draws it: ETS2 presents on another.
    ++g_taaFrame;
    g_viewZ.Reset();
    context->PSGetShaderResources(kViewZSlot, 1, &g_viewZ);
    return false;
  }
  const bool resolved = Resolve(context, bound.Get(), start, draw);
  g_viewZ.Reset();
  return resolved;
}

void Apply(const Settings& settings) {
  g_enabled.store(settings.enabled, std::memory_order_relaxed);
  g_preset.store(settings.preset, std::memory_order_relaxed);
  g_invertJitter.store(settings.invertJitter, std::memory_order_relaxed);
  const unsigned skip = (settings.dlssSkip.inputs ? kSkipInputs : 0u) | (settings.dlssSkip.ngx ? kSkipNgx : 0u) |
                        (settings.dlssSkip.resolve ? kSkipResolve : 0u);
  if (g_skip.exchange(skip, std::memory_order_relaxed) != skip && skip != 0) {
    spdlog::warn("{}: leaving out inputs {}, ngx {}, resolve {}", contract::kDlssPipeline, settings.dlssSkip.inputs,
                 settings.dlssSkip.ngx, settings.dlssSkip.resolve);
  }
  g_applied.store(true, std::memory_order_release);
}

std::string StatusText() {
  const std::lock_guard lock(g_statusMutex);
  return g_status;
}

std::optional<ngx::Size> RenderSize() {
  const std::lock_guard lock(g_statusMutex);
  if (g_renderSize.width == 0) return std::nullopt;
  return g_renderSize;
}

void OnOutputSize(unsigned width, unsigned height) {
  g_outputSize.store((std::uint64_t{width} << 32) | height, std::memory_order_relaxed);
}

std::optional<RenderScale> GameScaling() {
  const std::lock_guard lock(g_statusMutex);
  if (g_scale.render.width == 0 || g_scale.render == g_scale.output) return std::nullopt;
  return g_scale;
}

}  // namespace ets2dlss::dlss
