#pragma once

struct IDXGISwapChain;

namespace ets2dlss::overlay {

// From the Present hook, before the frame goes out: polls the menu key and, while the menu is open, draws it onto the
// back buffer.
void OnPresent(IDXGISwapChain* swapChain);

// True while the menu, or the key press that just closed it, owns keyboard and mouse. Safe from any thread.
bool CapturingInput();

// The game's DirectInput mouse as the hooks read it while CapturingInput(): relative motion and buttons (0 left,
// 1 right). ETS2 puts the system cursor back in the middle of the window every frame, so the menu's cursor and clicks
// come from here. Safe from any thread.
void AddMouseMotion(long dx, long dy);
void SetMouseButton(unsigned button, bool down);

}  // namespace ets2dlss::overlay
