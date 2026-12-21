#pragma once

// Names shared by the proxy and tests/fake_game.cpp. The test asserts on these log markers,
// so both sides read them from here.
namespace ets2dlss::contract {

inline constexpr wchar_t kDataDirName[] = L"ets2dlss";  // created next to dinput8.dll
inline constexpr wchar_t kLogFileName[] = L"ets2dlss.log";

inline constexpr char kHooked[] = "hooked";
inline constexpr char kDeviceCreated[] = "device created";
inline constexpr char kSwapChainCreated[] = "swapchain created";
inline constexpr char kFirstPresent[] = "first present";
inline constexpr char kNgxInit[] = "ngx init";

}  // namespace ets2dlss::contract
