#pragma once

namespace ets2dlss::hooks {

// Called from DllMain. Starts a thread that hooks DXGI Present and DirectInput's device reads: creating the D3D11 and
// DirectInput objects that lead to those methods is not allowed under the loader lock.
void Install();

}  // namespace ets2dlss::hooks
