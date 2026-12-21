#pragma once

namespace ets2dlss::hooks {

// Called from DllMain. Starts a thread that hooks DXGI Present and window messages: creating the D3D11 objects that lead
// to Present is not allowed under the loader lock. DirectInput is hooked as the game makes its devices, through this
// DLL's DirectInput8Create (hooks.cpp).
void Install();

}  // namespace ets2dlss::hooks
