#pragma once

#include <string>

#include "settings.h"

struct ID3D11Device;

namespace ets2dlss::ngx {

// Written once by Init on the render thread, read there by the menu.
struct Status {
  bool initialized = false;  // NVSDK_NGX_D3D11_Init succeeded
  bool available = false;    // DLSS Super Resolution can run on this GPU and driver
  std::string detail;        // for the menu: why it cannot, when it cannot
  std::string adapter;       // the game's GPU
  std::string dllVersion;    // nvngx_dlss.dll next to dinput8.dll
};

// Initialises NGX on the game's device and records whether DLSS Super Resolution can run.
void Init(ID3D11Device* device);
const Status& GetStatus();

struct Size {
  unsigned width = 0;
  unsigned height = 0;
  friend bool operator==(const Size&, const Size&) = default;
};
// NGX's render size for this output size and mode; {0, 0} while DLSS is unavailable.
Size OptimalRenderSize(Size output, DlssMode mode);

}  // namespace ets2dlss::ngx
