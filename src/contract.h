#pragma once

// Names shared by the proxy and tests/fake_game.cpp. The test asserts on these log markers,
// so both sides read them from here.
namespace ets2dlss::contract {

inline constexpr wchar_t kDataDirName[] = L"ets2dlss";  // created next to dinput8.dll
inline constexpr wchar_t kLogFileName[] = L"ets2dlss.log";
inline constexpr wchar_t kSettingsFileName[] = L"ets2dlss.ini";
inline constexpr wchar_t kSettingsSection[] = L"ets2dlss";
inline constexpr wchar_t kDumpShadersKey[] = L"DumpShaders";
inline constexpr wchar_t kCapturesDirName[] = L"captures";  // in the data directory
inline constexpr wchar_t kShadersDirName[] = L"shaders";
// Debug switches for CI, which has no key to press: set to 1, the menu opens on the first frame and the second frame
// is captured.
inline constexpr wchar_t kOpenMenuEnv[] = L"ETS2DLSS_OPEN_MENU";
inline constexpr wchar_t kCaptureEnv[] = L"ETS2DLSS_CAPTURE";

inline constexpr char kHooked[] = "hooked";
inline constexpr char kFirstPresent[] = "first present";
inline constexpr char kNgxInit[] = "ngx init";
inline constexpr char kOverlayDrawn[] = "overlay drawn";
inline constexpr char kMenuKey[] = "menu key";  // followed by the key's name and virtual-key code
inline constexpr char kCaptureWritten[] = "capture written";
// A vtable slot that pointed into another module (an overlay's code) when hooked; the hook went on the original.
inline constexpr char kSlotRedirected[] = "vtable slot redirected";
// A DirectInput device the game made through the proxy: "game device: keyboard (W), methods in dinput8.dll".
inline constexpr char kGameDevice[] = "game device";
// While the menu has input: a kind of game read it holds back, once each ("keyboard via GetDeviceState").
inline constexpr char kInputRead[] = "input read";

}  // namespace ets2dlss::contract
