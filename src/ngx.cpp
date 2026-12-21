#include "ngx.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "contract.h"
#include "runtime.h"

namespace ets2dlss::ngx {
namespace {

// With NVSDK_NGX_ENGINE_TYPE_CUSTOM, NGX wants a GUID-shaped project id.
constexpr char kProjectId[] = "610038a0-78ab-413c-ab4b-d9dbf186ced3";
constexpr char kEngineVersion[] = "0.1";

Status g_status;
// Kept for NGX_DLSS_GET_OPTIMAL_SETTINGS, which needs the capability parameters rather than allocated ones.
NVSDK_NGX_Parameter* g_caps = nullptr;
// Allocated once, for every create and evaluate.
NVSDK_NGX_Parameter* g_parameters = nullptr;
NVSDK_NGX_Handle* g_feature = nullptr;
Size g_featureSize;
int g_featurePreset = 0;
NVSDK_NGX_Result g_lastError = NVSDK_NGX_Result_Success;
// The device Init last ran on, whether NGX came up on it or not.
Microsoft::WRL::ComPtr<ID3D11Device> g_device;

void NVSDK_CONV OnNgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
  std::string_view text(message != nullptr ? message : "");
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
  spdlog::info("ngx: {}", text);
}

std::string ResultText(NVSDK_NGX_Result result) {
  const wchar_t* text = GetNGXResultAsString(result);
  return std::format("0x{:08X} ({})", static_cast<unsigned>(result), text != nullptr ? Utf8(text) : std::string("?"));
}

int GetInt(NVSDK_NGX_Parameter* parameters, const char* name) {
  int value = 0;
  NVSDK_NGX_Parameter_GetI(parameters, name, &value);
  return value;
}

std::string AdapterName(ID3D11Device* device) {
  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc{};
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
      FAILED(adapter->GetDesc(&desc))) {
    return "?";
  }
  return Utf8(desc.Description);
}

std::string FileVersion(const std::filesystem::path& path) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
  if (size == 0) return "未找到，请放在 dinput8.dll 旁边";
  std::vector<std::byte> data(size);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT length = 0;
  if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || info == nullptr) {
    return "版本未知";
  }
  return std::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                     HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
}

NVSDK_NGX_PerfQuality_Value ToPerfQuality(DlssMode mode) {
  switch (mode) {
    case DlssMode::Dlaa: return NVSDK_NGX_PerfQuality_Value_DLAA;
    case DlssMode::Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case DlssMode::Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
    case DlssMode::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case DlssMode::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    case DlssMode::Count: break;
  }
  return NVSDK_NGX_PerfQuality_Value_DLAA;
}

void LogError(const char* what, NVSDK_NGX_Result result) {
  if (result == g_lastError) return;
  g_lastError = result;
  spdlog::warn("dlss {}: {}", what, ResultText(result));
}

bool CreateFeature(ID3D11DeviceContext* context, Size size, int preset) {
  if (g_feature != nullptr && size == g_featureSize && preset == g_featurePreset) return true;
  ReleaseFeature();
  NVSDK_NGX_Result result = NVSDK_NGX_Result_Success;
  if (g_parameters == nullptr) result = NVSDK_NGX_D3D11_AllocateParameters(&g_parameters);
  if (NVSDK_NGX_FAILED(result)) {
    LogError("parameters", result);
    return false;
  }
  NVSDK_NGX_Parameter_SetUI(g_parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, static_cast<unsigned>(preset));
  NVSDK_NGX_DLSS_Create_Params create{};
  create.Feature.InWidth = size.width;
  create.Feature.InHeight = size.height;
  create.Feature.InTargetWidth = size.width;
  create.Feature.InTargetHeight = size.height;
  create.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
  // The TAA runs before tonemapping, with no exposure of its own to hand over; depth comes reversed, motion at render
  // size.
  create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                                NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
  result = NGX_D3D11_CREATE_DLSS_EXT(context, &g_feature, g_parameters, &create);
  if (NVSDK_NGX_FAILED(result)) {
    g_feature = nullptr;
    LogError("create", result);
    return false;
  }
  g_featureSize = size;
  g_featurePreset = preset;
  spdlog::info("dlss feature: DLAA {}x{}, preset {}", size.width, size.height, preset);
  return true;
}

// Lets go of everything NGX holds for g_device, so that Init can start over on another device.
void Shutdown() {
  ReleaseFeature();
  if (g_parameters != nullptr) {
    NVSDK_NGX_D3D11_DestroyParameters(g_parameters);
    g_parameters = nullptr;
  }
  // Capability parameters are the app's to destroy, like allocated ones.
  if (g_caps != nullptr) {
    NVSDK_NGX_D3D11_DestroyParameters(g_caps);
    g_caps = nullptr;
  }
  if (g_status.initialized) NVSDK_NGX_D3D11_Shutdown1(g_device.Get());
  g_device.Reset();
  g_status = Status{};
  g_featureSize = {};
  g_featurePreset = 0;
  g_lastError = NVSDK_NGX_Result_Success;
}

}  // namespace

void Init(ID3D11Device* device) {
  if (device == nullptr || device == g_device.Get()) return;
  Shutdown();
  g_device = device;
  g_status.adapter = AdapterName(device);
  g_status.dllVersion = FileVersion(ModuleDir() / L"nvngx_dlss.dll");
  spdlog::info("device: feature level 0x{:X}, adapter '{}', nvngx_dlss.dll {}", static_cast<unsigned>(device->GetFeatureLevel()),
               g_status.adapter, g_status.dllVersion);

  // nvngx_dlss.dll is looked up in the game's exe folder first, then next to this DLL.
  const std::wstring moduleDir = ModuleDir().wstring();
  const std::wstring dataDir = DataDir().wstring();
  const wchar_t* searchPaths[] = {moduleDir.c_str()};

  NVSDK_NGX_FeatureCommonInfo info{};
  info.PathListInfo.Path = searchPaths;
  info.PathListInfo.Length = 1;
  info.LoggingInfo.LoggingCallback = &OnNgxLog;
  info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
  // One copy, in ets2dlss.log: no nvngx.log / nvsdk_ngx.log beside it and no console output.
  info.LoggingInfo.DisableOtherLoggingSinks = true;

  NVSDK_NGX_Result result = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion,
                                                                dataDir.c_str(), device, &info);
  if (NVSDK_NGX_FAILED(result)) {
    g_status.detail = std::format("NGX 初始化失败 {}", ResultText(result));
    spdlog::warn("{}: failed {}", contract::kNgxInit, ResultText(result));
    return;
  }
  g_status.initialized = true;

  NVSDK_NGX_Parameter* caps = nullptr;
  result = NVSDK_NGX_D3D11_GetCapabilityParameters(&caps);
  if (NVSDK_NGX_FAILED(result) || caps == nullptr) {
    g_status.detail = std::format("能力查询失败 {}", ResultText(result));
    spdlog::warn("{}: ok, capability query failed {}", contract::kNgxInit, ResultText(result));
    return;
  }
  const int available = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_Available);
  const int needsDriver = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver);
  const int minMajor = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor);
  const int minMinor = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor);
  const auto featureInit = static_cast<NVSDK_NGX_Result>(GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult));
  g_caps = caps;
  g_status.available = available != 0;
  if (!g_status.available) {
    g_status.detail = needsDriver != 0 ? std::format("需要更新驱动（至少 {}.{}）", minMajor, minMinor)
                                       : std::format("不可用 {}", ResultText(featureInit));
  }
  spdlog::info("{}: ok, DLSS-SR available={} needsUpdatedDriver={} (min {}.{}) featureInitResult={}", contract::kNgxInit,
               available, needsDriver, minMajor, minMinor, ResultText(featureInit));
}

const Status& GetStatus() { return g_status; }

Size OptimalRenderSize(Size output, DlssMode mode) {
  if (!g_status.available || g_caps == nullptr || output.width == 0 || output.height == 0) return {};
  // The menu asks every frame it is open; NGX only needs asking when the inputs change.
  static const NVSDK_NGX_Parameter* lastCaps = nullptr;  // a new device brings new capability parameters
  static Size lastOutput;
  static DlssMode lastMode = DlssMode::Count;
  static Size lastRender;
  if (g_caps == lastCaps && output == lastOutput && mode == lastMode) return lastRender;
  unsigned width = 0, height = 0, maxWidth = 0, maxHeight = 0, minWidth = 0, minHeight = 0;
  float sharpness = 0.0f;
  const NVSDK_NGX_Result result = NGX_DLSS_GET_OPTIMAL_SETTINGS(g_caps, output.width, output.height, ToPerfQuality(mode), &width,
                                                                &height, &maxWidth, &maxHeight, &minWidth, &minHeight, &sharpness);
  lastCaps = g_caps;
  lastOutput = output;
  lastMode = mode;
  lastRender = NVSDK_NGX_FAILED(result) ? Size{} : Size{width, height};
  return lastRender;
}

bool Evaluate(ID3D11DeviceContext* context, const Frame& frame) {
  if (!g_status.available || !CreateFeature(context, frame.size, frame.preset)) return false;
  NVSDK_NGX_D3D11_DLSS_Eval_Params eval{};
  eval.Feature.pInColor = frame.color;
  eval.Feature.pInOutput = frame.output;
  eval.pInDepth = frame.depth;
  eval.pInMotionVectors = frame.motion;
  eval.InJitterOffsetX = frame.jitterX;
  eval.InJitterOffsetY = frame.jitterY;
  eval.InRenderSubrectDimensions = {frame.size.width, frame.size.height};
  eval.InReset = frame.reset ? 1 : 0;
  // Motion comes in UV; DLSS measures it in render pixels.
  eval.InMVScaleX = static_cast<float>(frame.size.width);
  eval.InMVScaleY = static_cast<float>(frame.size.height);
  const NVSDK_NGX_Result result = NGX_D3D11_EVALUATE_DLSS_EXT(context, g_feature, g_parameters, &eval);
  if (NVSDK_NGX_FAILED(result)) {
    LogError("evaluate", result);
    return false;
  }
  return true;
}

void ReleaseFeature() {
  if (g_feature == nullptr) return;
  NVSDK_NGX_D3D11_ReleaseFeature(g_feature);
  g_feature = nullptr;
}

}  // namespace ets2dlss::ngx
