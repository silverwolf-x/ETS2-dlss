#pragma once

struct ID3D11Device;

namespace ets2dlss::ngx {

// Initialises NGX on the game's device and logs whether DLSS Super Resolution can run.
// Returns true when it can.
bool Init(ID3D11Device* device);

}  // namespace ets2dlss::ngx
