#pragma once

namespace ets2dlss::hooks {

// Called from DllMain. Hooks D3D11 device creation; the DXGI factory and swapchain hooks
// follow from the first device the game creates.
void Install();

}  // namespace ets2dlss::hooks
