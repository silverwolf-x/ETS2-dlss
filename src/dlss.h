#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "ngx.h"

struct ID3D11DeviceContext;
struct ID3D11PixelShader;
struct ID3D11Resource;

namespace ets2dlss {
struct Settings;
}

// DLAA in place of the game's TAA resolve. The game keeps its own jitter; DLSS gets the TAA's colour input, depth from
// the G-buffer and camera motion computed the way the TAA reprojects, and writes both of the TAA's outputs. A frame
// whose inputs do not check out is left to the game's TAA.
namespace ets2dlss::dlss {

using DrawFn = void(__stdcall*)(ID3D11DeviceContext*, unsigned, unsigned);

// Any thread, from CreatePixelShader: notes the TAA's shader and the depth packer's by DXBC fingerprint.
void OnPixelShader(const void* bytecode, std::size_t length, ID3D11PixelShader* shader);
// Any thread, from Map: where a constant buffer the TAA reads was last mapped. Returns at once while none is watched.
void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, void* data);
// From Draw. True when this was the TAA pass and DLSS drew it; false leaves the draw to the game.
bool Draw(ID3D11DeviceContext* context, unsigned vertices, unsigned start, DrawFn draw);
// Render thread: the settings as loaded, and after every change in the menu.
void Apply(const Settings& settings);
// Render thread: one line for the menu.
std::string StatusText();
// Any thread: the render size the game's TAA last ran at, once its constants checked out; nothing until then.
std::optional<ngx::Size> RenderSize();

}  // namespace ets2dlss::dlss
