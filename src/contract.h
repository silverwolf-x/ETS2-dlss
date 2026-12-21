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
// The stand-in game's TAA and depth packer shaders, as "taa,depth" fingerprints in hex: the game's are built in.
inline constexpr wchar_t kTaaShadersEnv[] = L"ETS2DLSS_TAA_SHADERS";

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
// DLSS in the TAA's place: "taa shader: taa <fingerprint> at <address>" (and "depth"), the first constants read
// ("taa constants: render 2560x2000, jitter (0.2646, 0.2905) px"), "dlss pipeline: ready", each distinct reason the
// game's TAA ran instead ("dlss fallback: <reason>"), and "dlss active" when DLSS takes over.
inline constexpr char kTaaShader[] = "taa shader";
inline constexpr char kTaaConstants[] = "taa constants";
inline constexpr char kDlssPipeline[] = "dlss pipeline";
inline constexpr char kDlssFallback[] = "dlss fallback";
inline constexpr char kDlssActive[] = "dlss active";
// The DLSS frames finished on the GPU so far, at 1, 10, 100...: "dlss gpu: 1 frames finished".
inline constexpr char kDlssGpu[] = "dlss gpu";
// The TAA's render size against the swapchain's, once per pair: "render scale: TAA 2560x1600 matches output", or
// "render scale: TAA 2560x2000, output 2560x1600 — ..." when the game scales its scene (its Scaling setting not 100%).
inline constexpr char kRenderScale[] = "render scale";
// Once, when Present reports the device gone: "device removed: Present 0x887A0005, reason 0x887A0006, dlss: <status>".
inline constexpr char kDeviceRemoved[] = "device removed";

}  // namespace ets2dlss::contract
