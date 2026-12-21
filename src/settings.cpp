#include "settings.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "contract.h"
#include "runtime.h"

namespace ets2dlss {
namespace {

// The Win32 profile API: no parser to ship, and the file stays hand-editable.
constexpr const wchar_t* kSection = contract::kSettingsSection;
constexpr const wchar_t* kEnabledKey = L"Enabled";
constexpr const wchar_t* kModeKey = L"Mode";
constexpr const wchar_t* kPresetKey = L"Preset";
constexpr const wchar_t* kMenuKeyKey = L"MenuKey";
constexpr const wchar_t* kInvertJitterKey = L"InvertJitter";
constexpr const wchar_t* kDlssSkipKey = L"DlssSkip";

std::wstring SettingsPath() { return (DataDir() / contract::kSettingsFileName).wstring(); }

int ReadInt(const std::wstring& path, const wchar_t* key, int fallback) {
  return static_cast<int>(GetPrivateProfileIntW(kSection, key, fallback, path.c_str()));
}

bool ReadBool(const std::wstring& path, const wchar_t* key, bool fallback) {
  return ReadInt(path, key, fallback ? 1 : 0) != 0;
}

void WriteInt(const std::wstring& path, const wchar_t* key, int value) {
  WritePrivateProfileStringW(kSection, key, std::to_wstring(value).c_str(), path.c_str());
}

}  // namespace

Settings LoadSettings() {
  const std::wstring path = SettingsPath();
  const Settings defaults;
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    SaveSettings(defaults);
    return defaults;
  }
  Settings settings;
  settings.enabled = ReadBool(path, kEnabledKey, defaults.enabled);
  const int mode = ReadInt(path, kModeKey, std::to_underlying(defaults.mode));
  settings.mode = mode >= 0 && mode < std::to_underlying(DlssMode::Count) ? static_cast<DlssMode>(mode) : defaults.mode;
  const int preset = ReadInt(path, kPresetKey, defaults.preset);
  settings.preset = std::ranges::contains(kPresets, preset, &Preset::value) ? preset : defaults.preset;
  const int key = ReadInt(path, kMenuKeyKey, defaults.menuKey);
  settings.menuKey = key > 0 && key < 256 ? key : defaults.menuKey;
  settings.dumpShaders = ReadBool(path, contract::kDumpShadersKey, defaults.dumpShaders);
  settings.invertJitter = ReadBool(path, kInvertJitterKey, defaults.invertJitter);
  std::array<wchar_t, 64> skip{};
  GetPrivateProfileStringW(kSection, kDlssSkipKey, L"", skip.data(), static_cast<DWORD>(skip.size()), path.c_str());
  const std::wstring_view skipText(skip.data());
  settings.dlssSkip = {.inputs = skipText.contains(L"inputs"),
                       .ngx = skipText.contains(L"ngx"),
                       .resolve = skipText.contains(L"resolve")};
  return settings;
}

void SaveSettings(const Settings& settings) {
  const std::wstring path = SettingsPath();
  WriteInt(path, kEnabledKey, settings.enabled ? 1 : 0);
  WriteInt(path, kModeKey, std::to_underlying(settings.mode));
  WriteInt(path, kPresetKey, settings.preset);
  WriteInt(path, kMenuKeyKey, settings.menuKey);
  WriteInt(path, contract::kDumpShadersKey, settings.dumpShaders ? 1 : 0);
  WriteInt(path, kInvertJitterKey, settings.invertJitter ? 1 : 0);
}

}  // namespace ets2dlss
