#pragma once

#include <windows.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace ets2dlss {

std::filesystem::path ModulePath(HMODULE module);

// This DLL.
HMODULE Self();

// Directory of this DLL: the game's bin\win_x64.
const std::filesystem::path& ModuleDir();

// ModuleDir()/ets2dlss: our log, settings and NGX's own logs.
const std::filesystem::path& DataDir();

// Called once from DllMain: fixes the directories above and opens the log.
void InitRuntime(HMODULE self);

std::string Utf8(std::wstring_view text);

}  // namespace ets2dlss
