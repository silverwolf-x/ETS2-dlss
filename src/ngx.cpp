#include "ngx.h"

#include <d3d11.h>

#include <nvsdk_ngx.h>
#include <spdlog/spdlog.h>

#include <format>
#include <string>
#include <string_view>

#include "contract.h"
#include "runtime.h"

namespace ets2dlss::ngx {
namespace {

// With NVSDK_NGX_ENGINE_TYPE_CUSTOM, NGX wants a GUID-shaped project id.
constexpr char kProjectId[] = "610038a0-78ab-413c-ab4b-d9dbf186ced3";
constexpr char kEngineVersion[] = "0.1";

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

}  // namespace

bool Init(ID3D11Device* device) {
  // nvngx_dlss.dll is looked up in the game's exe folder first, then next to this DLL.
  const std::wstring moduleDir = ModuleDir().wstring();
  const std::wstring dataDir = DataDir().wstring();
  const wchar_t* searchPaths[] = {moduleDir.c_str()};

  NVSDK_NGX_FeatureCommonInfo info{};
  info.PathListInfo.Path = searchPaths;
  info.PathListInfo.Length = 1;
  info.LoggingInfo.LoggingCallback = &OnNgxLog;
  info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;

  NVSDK_NGX_Result result = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion,
                                                                dataDir.c_str(), device, &info);
  if (NVSDK_NGX_FAILED(result)) {
    spdlog::warn("{}: failed {}", contract::kNgxInit, ResultText(result));
    return false;
  }

  NVSDK_NGX_Parameter* caps = nullptr;
  result = NVSDK_NGX_D3D11_GetCapabilityParameters(&caps);
  if (NVSDK_NGX_FAILED(result) || caps == nullptr) {
    spdlog::warn("{}: ok, capability query failed {}", contract::kNgxInit, ResultText(result));
    return false;
  }
  const int available = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_Available);
  const int needsDriver = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver);
  const int minMajor = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor);
  const int minMinor = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor);
  const int featureInit = GetInt(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult);
  NVSDK_NGX_D3D11_DestroyParameters(caps);

  spdlog::info("{}: ok, DLSS-SR available={} needsUpdatedDriver={} (min {}.{}) featureInitResult={}", contract::kNgxInit,
               available, needsDriver, minMajor, minMinor, ResultText(static_cast<NVSDK_NGX_Result>(featureInit)));
  return available != 0;
}

}  // namespace ets2dlss::ngx
