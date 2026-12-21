#include "runtime.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <system_error>

#include "contract.h"

namespace ets2dlss {
namespace {

HMODULE g_self = nullptr;
std::filesystem::path g_moduleDir;
std::filesystem::path g_dataDir;

}  // namespace

std::filesystem::path ModulePath(HMODULE module) {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) return {};
    if (length < buffer.size()) {
      buffer.resize(length);
      return buffer;
    }
    buffer.resize(buffer.size() * 2);
  }
}

HMODULE Self() { return g_self; }
const std::filesystem::path& ModuleDir() { return g_moduleDir; }
const std::filesystem::path& DataDir() { return g_dataDir; }

void InitRuntime(HMODULE self) {
  g_self = self;
  g_moduleDir = ModulePath(self).parent_path();
  g_dataDir = g_moduleDir / contract::kDataDirName;
  std::error_code ignored;
  std::filesystem::create_directories(g_dataDir, ignored);

  std::shared_ptr<spdlog::logger> logger;
  try {
    logger = spdlog::basic_logger_mt("ets2dlss", (g_dataDir / contract::kLogFileName).wstring(), /*truncate=*/true);
  } catch (const spdlog::spdlog_ex&) {
    // Read-only game folder: fall back to OutputDebugString.
    logger = std::make_shared<spdlog::logger>("ets2dlss", std::make_shared<spdlog::sinks::msvc_sink_mt>());
  }
  logger->set_pattern("%Y-%m-%d %H:%M:%S.%e [%l] [t%t] %v");
  logger->flush_on(spdlog::level::info);
  spdlog::set_default_logger(std::move(logger));
}

std::string Utf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
  return out;
}

}  // namespace ets2dlss
