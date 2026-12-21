#pragma once

struct IDXGISwapChain;

namespace ets2dlss::overlay {

// From the Present hook, before the frame goes out: polls the menu key and, while the menu is open, draws it onto the
// back buffer.
void OnPresent(IDXGISwapChain* swapChain);

// True while the menu, or the key press that just closed it, owns keyboard and mouse. Safe from any thread.
bool CapturingInput();

}  // namespace ets2dlss::overlay
