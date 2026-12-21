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

// Developer bisection, from DlssSkip= in the ini (any of inputs, ngx, resolve): the DLSS stages to leave out. Without
// the resolve, the game's TAA draws the frame after DLSS has run.
struct DlssSkip {
  bool inputs = false;
  bool ngx = false;
  bool resolve = false;
};

struct Settings {
  bool enabled = true;
  DlssMode mode = DlssMode::Dlaa;
  int preset = 0;
  int menuKey = 0x2D;  // VK_INSERT: unbound in ETS2's default controls, unlike Home and End
  bool dumpShaders = false;  // save the game's shader bytecode for frame captures; read once, at load
  bool invertJitter = false;  // hand DLSS the jitter negated: a check that the sign is right
  DlssSkip dlssSkip;  // hand-edited only, never written back
};

// DataDir()/ets2dlss.ini, section [ets2dlss]. Missing file: written with the defaults. Out-of-range values: defaults.
Settings LoadSettings();
void SaveSettings(const Settings& settings);

}  // namespace ets2dlss
