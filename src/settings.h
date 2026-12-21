#pragma once

namespace ets2dlss {

// Menu order. ngx.cpp maps each to an NVSDK_NGX_PerfQuality_Value.
enum class DlssMode : int { Dlaa, Quality, Balanced, Performance, UltraPerformance, Count };

struct Preset {
  int value;  // NVSDK_NGX_DLSS_Hint_Render_Preset
  const char* name;
};
// The presets SDK 310 still honours: A-D are removed, E-F deprecated, G-I and N-O reserved.
inline constexpr Preset kPresets[] = {{0, "默认（随模式）"}, {10, "J"}, {11, "K"}, {12, "L"}, {13, "M"}};

struct Settings {
  bool enabled = true;
  DlssMode mode = DlssMode::Dlaa;
  int preset = 0;
  int menuKey = 0x2D;  // VK_INSERT: unbound in ETS2's default controls, unlike Home and End
  bool dumpShaders = false;  // save the game's shader bytecode for frame captures; read once, at load
  bool invertJitter = false;  // hand DLSS the jitter negated: a check that the sign is right
};

// DataDir()/ets2dlss.ini, section [ets2dlss]. Missing file: written with the defaults. Out-of-range values: defaults.
Settings LoadSettings();
void SaveSettings(const Settings& settings);

}  // namespace ets2dlss
