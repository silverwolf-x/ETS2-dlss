#pragma once

#include <string>

#include "settings.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;

namespace ets2dlss::ngx {

// Written by Init, read by the menu.
struct Status {
  bool initialized = false;  // NVSDK_NGX_D3D11_Init succeeded
  bool available = false;    // DLSS Super Resolution can run on this GPU and driver
  std::string detail;        // for the menu: why it cannot, when it cannot
  std::string adapter;       // the game's GPU
  std::string dllVersion;    // nvngx_dlss.dll next to dinput8.dll
};

// Initialises NGX on the game's device and records whether DLSS Super Resolution can run. Again with the same device it
// does nothing; with another (the game rebuilt its device) it shuts NGX down on the old one first and starts over.
void Init(ID3D11Device* device);
const Status& GetStatus();

struct Size {
  unsigned width = 0;
  unsigned height = 0;
  friend bool operator==(const Size&, const Size&) = default;
};
// NGX's render size for this output size and mode; {0, 0} while DLSS is unavailable.
Size OptimalRenderSize(Size output, DlssMode mode);

struct Frame {
  ID3D11Resource* color = nullptr;   // HDR, jittered
  ID3D11Resource* depth = nullptr;   // reversed: 1 at the near plane
  ID3D11Resource* motion = nullptr;  // previous minus current un-jittered UV
  ID3D11Resource* output = nullptr;
  Size size;
  float jitterX = 0.0f;  // render pixels
  float jitterY = 0.0f;
  bool reset = false;
  int preset = 0;  // NVSDK_NGX_DLSS_Hint_Render_Preset
};
// Render thread, in whatever context state the caller has set up: DLAA at frame.size. The feature is created on first
// use and again when the size or the preset changes. False when DLSS could not run; each new error is logged once.
bool Evaluate(ID3D11DeviceContext* context, const Frame& frame);
// Render thread: frees the feature (DLSS switched off, or a new device).
void ReleaseFeature();

}  // namespace ets2dlss::ngx
