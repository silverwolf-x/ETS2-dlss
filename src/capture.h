#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct IDXGISwapChain;

// What RenderDoc would show for one frame, written by the DLL itself as text: every draw, dispatch and copy with its
// shaders, targets, inputs and viewport, and the constants of full-screen passes and dispatches. Shaders are named by
// the checksum in their DXBC header; with DumpShaders=1 their bytecode is saved as the game creates it, and a capture
// disassembles the ones the frame used.
namespace ets2dlss::capture {

enum class Stage { Vertex, Pixel, Compute };

enum class Kind { Draw, Dispatch, Copy, Execute };

struct Call {
  std::string_view name;
  Kind kind;
  long long args[5]{};
  int argc = 0;
  bool fullscreen = false;        // a draw of a handful of vertices, i.e. a full-screen pass: its constants are dumped
  ID3D11Resource* dst = nullptr;  // Kind::Copy
  ID3D11Resource* src = nullptr;
};

namespace detail {
inline std::atomic<bool> active{false};
}  // namespace detail

// A shader's name: the first 64 bits of the checksum in its DXBC header (a hash of the bytes for anything else).
std::uint64_t Fingerprint(const void* bytecode, std::size_t length);

// Before any shader is created (the hook thread): whether to save bytecode.
void SetDumpShaders(bool dump);
// From the shader-creation hooks, any thread.
void OnShaderCreated(Stage stage, const void* bytecode, std::size_t length, const void* shader);

// From the draw hooks, any thread. Draw's hook is always in and asks Active() first; the others are in only while a
// capture runs (hooks.cpp).
inline bool Active() { return detail::active.load(std::memory_order_relaxed); }
void Record(ID3D11DeviceContext* context, const Call& call);

// Any thread: capture the next frame.
void Request();
// Render thread, from the Present hook. BeforePresent ends a capture before the menu draws; AfterPresent starts a
// requested one once the frame has gone out, so a capture holds exactly one frame of the game's own work.
void BeforePresent();
void AfterPresent(IDXGISwapChain* swapChain);
// Render thread: file name of the last capture, empty before the first.
const std::string& LastFile();

}  // namespace ets2dlss::capture
