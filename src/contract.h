#pragma once

// Names shared by the proxy and tests/fake_game.cpp. The test asserts on these log markers,
// so both sides read them from here.
namespace ets2dlss::contract {

inline constexpr wchar_t kDataDirName[] = L"ets2dlss";  // created next to dinput8.dll
inline constexpr wchar_t kLogFileName[] = L"ets2dlss.log";
inline constexpr wchar_t kSettingsFileName[] = L"ets2dlss.ini";
// Debug switch: set to 1 and the menu opens on the first frame. CI has no key to press.
inline constexpr wchar_t kOpenMenuEnv[] = L"ETS2DLSS_OPEN_MENU";

inline constexpr char kHooked[] = "hooked";
inline constexpr char kFirstPresent[] = "first present";
inline constexpr char kNgxInit[] = "ngx init";
inline constexpr char kOverlayDrawn[] = "overlay drawn";
inline constexpr char kMenuKey[] = "menu key";  // followed by the key's name and virtual-key code

}  // namespace ets2dlss::contract
