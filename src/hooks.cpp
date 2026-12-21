#include "hooks.h"

#define DIRECTINPUT_VERSION 0x0800
#include <d3d11.h>
#include <dinput.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <MinHook.h>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstring>
#include <mutex>
#include <type_traits>

#include "contract.h"
#include "ngx.h"
#include "overlay.h"
#include "runtime.h"
#include "vtbl_slots.h"

namespace ets2dlss::hooks {
namespace {

using Microsoft::WRL::ComPtr;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
// The A and W device interfaces share these two signatures: neither method takes a string.
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, void*);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);

// One hooked function: where it lives, and the trampoline that runs the original.
template <class Fn>
struct Hooked {
  void* target = nullptr;
  Fn original = nullptr;
};

Hooked<PresentFn> g_present;
Hooked<Present1Fn> g_present1;
Hooked<GetDeviceStateFn> g_getDeviceStateW;
Hooked<GetDeviceStateFn> g_getDeviceStateA;
Hooked<GetDeviceDataFn> g_getDeviceDataW;
Hooked<GetDeviceDataFn> g_getDeviceDataA;

std::mutex g_hookMutex;
std::once_flag g_firstPresent;
thread_local int t_presentDepth = 0;

void* VtableEntry(void* object, unsigned slot) { return (*static_cast<void***>(object))[slot]; }

// Hooks target once. A second, different implementation of the same method is refused: it would
// need its own trampoline, and sharing slot.original would call the wrong function.
template <class Fn>
bool Hook(Hooked<Fn>& slot, void* target, std::type_identity_t<Fn> detour, const char* name) {
  std::scoped_lock lock(g_hookMutex);
  if (slot.target == target) return true;
  if (slot.target != nullptr) {
    spdlog::warn("{} has a second implementation at {} (hooked one at {}); left alone", name, target, slot.target);
    return false;
  }
  MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&slot.original));
  if (status == MH_OK) status = MH_EnableHook(target);
  if (status != MH_OK) {
    spdlog::error("hooking {} at {} failed: {}", name, target, MH_StatusToString(status));
    return false;
  }
  slot.target = target;
  spdlog::info("{} {} at {}", contract::kHooked, name, target);
  return true;
}

// Present may call Present1 internally (or the reverse); only the outermost call is a frame.
class PresentScope {
 public:
  PresentScope() : outermost_(t_presentDepth++ == 0) {}
  ~PresentScope() { --t_presentDepth; }
  PresentScope(const PresentScope&) = delete;
  PresentScope& operator=(const PresentScope&) = delete;
  bool outermost() const { return outermost_; }

 private:
  bool outermost_;
};

void FirstPresent(IDXGISwapChain* swapChain) {
  DXGI_SWAP_CHAIN_DESC desc{};
  swapChain->GetDesc(&desc);
  spdlog::info("{}: {}x{} format {} buffers {} swap effect {} windowed {} flags 0x{:X}", contract::kFirstPresent,
               desc.BufferDesc.Width, desc.BufferDesc.Height, static_cast<int>(desc.BufferDesc.Format), desc.BufferCount,
               static_cast<int>(desc.SwapEffect), desc.Windowed, desc.Flags);
  ComPtr<ID3D11Device> device;
  if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device)))) {
    spdlog::warn("{}: skipped, the swapchain is not on a D3D11 device", contract::kNgxInit);
    return;
  }
  ngx::Init(device.Get());
}

void OnPresent(IDXGISwapChain* swapChain, UINT flags) {
  if (flags & DXGI_PRESENT_TEST) return;
  std::call_once(g_firstPresent, FirstPresent, swapChain);
  overlay::OnPresent(swapChain);
}

HRESULT STDMETHODCALLTYPE PresentDetour(IDXGISwapChain* self, UINT syncInterval, UINT flags) {
  const PresentScope scope;
  if (scope.outermost()) OnPresent(self, flags);
  return g_present.original(self, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE Present1Detour(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
                                         const DXGI_PRESENT_PARAMETERS* parameters) {
  const PresentScope scope;
  if (scope.outermost()) OnPresent(self, flags);
  return g_present1.original(self, syncInterval, flags, parameters);
}

// While the menu has input, keyboard and mouse read as idle to the game. Joysticks and wheels pass untouched: a zeroed
// joystick state reads as every axis pinned to one end. Returns the device type when captured, 0 otherwise.
BYTE CapturedType(IDirectInputDevice8W* device) {
  if (!overlay::CapturingInput()) return 0;
  DIDEVCAPS caps{};
  caps.dwSize = sizeof(caps);
  if (FAILED(device->GetCapabilities(&caps))) return 0;
  const BYTE type = GET_DIDEVICE_TYPE(caps.dwDevType);
  return type == DI8DEVTYPE_KEYBOARD || type == DI8DEVTYPE_MOUSE ? type : 0;
}

template <Hooked<GetDeviceStateFn>& slot>
HRESULT STDMETHODCALLTYPE GetDeviceStateDetour(IDirectInputDevice8W* self, DWORD size, void* data) {
  const HRESULT hr = slot.original(self, size, data);
  if (SUCCEEDED(hr) && data != nullptr && CapturedType(self) != 0) std::memset(data, 0, size);
  return hr;
}

// Buffered input: presses and motion are dropped, releases kept, so a key held when the menu opened is not left down.
template <Hooked<GetDeviceDataFn>& slot>
HRESULT STDMETHODCALLTYPE GetDeviceDataDetour(IDirectInputDevice8W* self, DWORD eventSize, DIDEVICEOBJECTDATA* events,
                                              DWORD* count, DWORD flags) {
  const HRESULT hr = slot.original(self, eventSize, events, count, flags);
  if (FAILED(hr) || events == nullptr || count == nullptr) return hr;
  const BYTE type = CapturedType(self);
  if (type == 0) return hr;
  auto* bytes = reinterpret_cast<std::byte*>(events);
  DWORD kept = 0;
  for (DWORD i = 0; i < *count; ++i) {
    const auto* event = reinterpret_cast<const DIDEVICEOBJECTDATA*>(bytes + std::size_t{i} * eventSize);
    const bool release = (event->dwData & 0x80) == 0 && (type == DI8DEVTYPE_KEYBOARD || event->dwOfs >= DIMOFS_BUTTON0);
    if (!release) continue;
    if (kept != i) std::memmove(bytes + std::size_t{kept} * eventSize, event, eventSize);
    ++kept;
  }
  *count = kept;
  return hr;
}

// Every DXGI swapchain shares one implementation of Present. Hooking it through a throwaway swapchain covers the game's
// whether it already exists (the game loads dinput8.dll after bringing up its renderer) or comes later.
void HookPresent() {
  WNDCLASSEXW windowClass{};
  windowClass.cbSize = sizeof(windowClass);
  windowClass.lpfnWndProc = DefWindowProcW;
  windowClass.hInstance = Self();
  windowClass.lpszClassName = L"ets2dlss_probe";
  RegisterClassExW(&windowClass);
  const HWND window =
      CreateWindowExW(0, windowClass.lpszClassName, L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, windowClass.hInstance, nullptr);

  DXGI_SWAP_CHAIN_DESC desc{};
  desc.BufferDesc.Width = 8;
  desc.BufferDesc.Height = 8;
  desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.OutputWindow = window;
  desc.Windowed = TRUE;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain> swapChain;
  ComPtr<ID3D11Device> device;
  // WARP: no second device on the game's GPU, and the swapchain is the same DXGI class.
  const HRESULT hr = window == nullptr ? HRESULT_FROM_WIN32(GetLastError())
                                       : D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                                                       D3D11_SDK_VERSION, &desc, &swapChain, &device, nullptr,
                                                                       nullptr);
  if (SUCCEEDED(hr)) {
    Hook(g_present, VtableEntry(swapChain.Get(), kSlotSwapChainPresent), &PresentDetour, "IDXGISwapChain::Present");
    ComPtr<IDXGISwapChain1> swapChain1;
    if (SUCCEEDED(swapChain.As(&swapChain1))) {
      Hook(g_present1, VtableEntry(swapChain1.Get(), kSlotSwapChain1Present1), &Present1Detour, "IDXGISwapChain1::Present1");
    }
  } else {
    spdlog::error("probe swapchain failed: hr 0x{:08X}; no menu and no DLSS", static_cast<unsigned>(hr));
  }
  swapChain.Reset();
  device.Reset();
  if (window != nullptr) DestroyWindow(window);
  UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
}

void HookDirectInput() {
  using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
  // This DLL's own export forwards to System32's DirectInput8Create, so this reaches the module the game gets.
  const auto create = reinterpret_cast<CreateFn>(GetProcAddress(Self(), "DirectInput8Create"));
  if (create == nullptr) {
    spdlog::error("DirectInput8Create not found; the game keeps keyboard and mouse while the menu is open");
    return;
  }
  ComPtr<IDirectInput8W> inputW;
  ComPtr<IDirectInputDevice8W> keyboardW;
  if (SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &inputW, nullptr)) &&
      SUCCEEDED(inputW->CreateDevice(GUID_SysKeyboard, &keyboardW, nullptr))) {
    Hook(g_getDeviceStateW, VtableEntry(keyboardW.Get(), kSlotDeviceGetDeviceState), &GetDeviceStateDetour<g_getDeviceStateW>,
         "IDirectInputDevice8W::GetDeviceState");
    Hook(g_getDeviceDataW, VtableEntry(keyboardW.Get(), kSlotDeviceGetDeviceData), &GetDeviceDataDetour<g_getDeviceDataW>,
         "IDirectInputDevice8W::GetDeviceData");
  } else {
    spdlog::error("DirectInput (W) keyboard probe failed; the game keeps keyboard and mouse while the menu is open");
  }
  // The ANSI interface has its own vtable; hook its methods unless they are the very functions hooked above.
  ComPtr<IDirectInput8A> inputA;
  ComPtr<IDirectInputDevice8A> keyboardA;
  if (SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A, &inputA, nullptr)) &&
      SUCCEEDED(inputA->CreateDevice(GUID_SysKeyboard, &keyboardA, nullptr))) {
    void* state = VtableEntry(keyboardA.Get(), kSlotDeviceGetDeviceState);
    void* data = VtableEntry(keyboardA.Get(), kSlotDeviceGetDeviceData);
    if (state != g_getDeviceStateW.target) {
      Hook(g_getDeviceStateA, state, &GetDeviceStateDetour<g_getDeviceStateA>, "IDirectInputDevice8A::GetDeviceState");
    }
    if (data != g_getDeviceDataW.target) {
      Hook(g_getDeviceDataA, data, &GetDeviceDataDetour<g_getDeviceDataA>, "IDirectInputDevice8A::GetDeviceData");
    }
  }
}

DWORD WINAPI InstallThread(void*) {
  HookPresent();
  HookDirectInput();
  return 0;
}

}  // namespace

void Install() {
  const MH_STATUS status = MH_Initialize();
  if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
    spdlog::error("MinHook init failed: {}", MH_StatusToString(status));
    return;
  }
  // The thread starts running once DllMain returns and the loader lock is free.
  const HANDLE thread = CreateThread(nullptr, 0, &InstallThread, nullptr, 0, nullptr);
  if (thread == nullptr) {
    spdlog::error("hook thread: CreateThread failed, error {}", GetLastError());
    return;
  }
  CloseHandle(thread);
}

}  // namespace ets2dlss::hooks
