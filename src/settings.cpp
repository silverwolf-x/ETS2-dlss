#include "settings.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <iterator>
#include <string_view>

#include "contract.h"
#include "runtime.h"

namespace ets2dlss {
namespace {

// The Win32 profile API: no parser to ship, and the file stays hand-editable.
constexpr const wchar_t* kSection = contract::kSettingsSection;

std::wstring SettingsPath() { return (DataDir() / contract::kSettingsFileName).wstring(); }

int ReadInt(const std::wstring& path, const wchar_t* key, int fallback) {
  return static_cast<int>(GetPrivateProfileIntW(kSection, key, fallback, path.c_str()));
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
  settings.enabled = ReadInt(path, L"Enabled", defaults.enabled ? 1 : 0) != 0;
  const int mode = ReadInt(path, L"Mode", static_cast<int>(defaults.mode));
  settings.mode = mode >= 0 && mode < static_cast<int>(DlssMode::Count) ? static_cast<DlssMode>(mode) : defaults.mode;
  const int preset = ReadInt(path, L"Preset", defaults.preset);
  settings.preset =
      std::ranges::any_of(kPresets, [preset](const Preset& known) { return known.value == preset; }) ? preset : defaults.preset;
  const int key = ReadInt(path, L"MenuKey", defaults.menuKey);
  settings.menuKey = key > 0 && key < 256 ? key : defaults.menuKey;
  settings.dumpShaders = ReadInt(path, contract::kDumpShadersKey, defaults.dumpShaders ? 1 : 0) != 0;
  settings.invertJitter = ReadInt(path, L"InvertJitter", defaults.invertJitter ? 1 : 0) != 0;
  wchar_t skip[64]{};
  GetPrivateProfileStringW(kSection, L"DlssSkip", L"", skip, static_cast<DWORD>(std::size(skip)), path.c_str());
  const std::wstring_view skipText(skip);
  settings.dlssSkip = {skipText.contains(L"inputs"), skipText.contains(L"ngx"), skipText.contains(L"resolve")};
  return settings;
}

void SaveSettings(const Settings& settings) {
  const std::wstring path = SettingsPath();
  WriteInt(path, L"Enabled", settings.enabled ? 1 : 0);
  WriteInt(path, L"Mode", static_cast<int>(settings.mode));
  WriteInt(path, L"Preset", settings.preset);
  WriteInt(path, L"MenuKey", settings.menuKey);
  WriteInt(path, contract::kDumpShadersKey, settings.dumpShaders ? 1 : 0);
  WriteInt(path, L"InvertJitter", settings.invertJitter ? 1 : 0);
}

}  // namespace ets2dlss
