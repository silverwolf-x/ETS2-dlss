#include <windows.h>

#include <spdlog/spdlog.h>

#include "hooks.h"
#include "runtime.h"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    ets2dlss::InitRuntime(instance);
    spdlog::info("ets2dlss {} loaded into {}", ETS2DLSS_VERSION, ets2dlss::Utf8(ets2dlss::ModulePath(nullptr).wstring()));
    ets2dlss::hooks::Install();
  }
  return TRUE;
}
