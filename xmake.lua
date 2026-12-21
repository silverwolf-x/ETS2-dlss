set_project("ets2dlss")
local project_version = "0.3.0"
set_version(project_version)

set_allowedplats("windows")
set_allowedarchs("x64")
add_rules("mode.releasedbg", "mode.release", "mode.debug")
set_defaultmode("releasedbg")

-- Static CRT: the DLL drops into the game folder without a VC++ redistributable, and it has to
-- match nvsdk_ngx_s.lib (/MT). Root-level runtimes are passed on to every package too.
set_runtimes(is_mode("debug") and "MTd" or "MT")
-- C++26: xmake passes -std:c++26 to cl where it exists and falls back to -std:c++latest; C stays at the newest (C23).
set_languages("clatest", "cxx26")
set_encodings("utf-8")
set_warnings("allextra")
add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX", "UNICODE", "_UNICODE")

-- Unpinned: always the newest version xmake-repo has.
add_requires("minhook", "dlss")
-- Compiled spdlog: built once into the package cache instead of in every translation unit.
add_requires("spdlog", {configs = {header_only = false, wchar_filenames = true}})
-- The menu: DX11 renderer only (input is polled, so no Win32 backend) and no demo window in the DLL.
add_requires("imgui", {configs = {dx11 = true, no_demo_windows = true}})

-- The proxy: dinput8.dll, loaded by the game from bin\win_x64.
target("ets2dlss")
    set_kind("shared")
    set_basename("dinput8")
    add_files("src/*.cpp", "src/*.c")
    add_defines(format('ETS2DLSS_VERSION="%s"', project_version))
    add_packages("minhook", "spdlog", "imgui")
    -- The package installs ten NGX .lib variants and xmake would link them all; take the static /MT one.
    add_packages("dlss", {links = is_mode("debug") and "nvsdk_ngx_s_dbg" or "nvsdk_ngx_s"})
    add_syslinks("d3d11", "dxgi", "dxguid", "d3dcompiler", "user32", "advapi32", "ole32", "version", "delayimp")
    -- d3dcompiler_47.dll compiles the menu's shaders and disassembles captured ones: load it on first use, not with the game.
    add_shflags("/DELAYLOAD:d3dcompiler_47.dll", {force = true})

-- Integration test: a stand-in game that loads the proxy the way eurotrucks2.exe does.
target("fake_game")
    set_kind("binary")
    add_files("tests/fake_game.cpp", "src/vtbl_slots.c")
    add_includedirs("src")
    add_deps("ets2dlss")
    add_syslinks("d3d11", "dxgi", "dxguid", "d3dcompiler", "user32")
    add_tests("late_load_warp", {run_timeout = 120000})
