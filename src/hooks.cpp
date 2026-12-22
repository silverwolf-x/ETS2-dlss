#include "hooks.h"

#define DIRECTINPUT_VERSION 0x0800
#include <d3d11.h>
#include <dinput.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <MinHook.h>
#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "capture.h"
#include "contract.h"
#include "dlss.h"
#include "ngx.h"
#include "overlay.h"
#include "runtime.h"
#include "settings.h"
#include "vtbl_slots.h"

namespace ets2dlss::hooks {
namespace {

using Microsoft::WRL::ComPtr;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
// The A and W device interfaces share these two signatures: neither method takes a string.
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, void*);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
// IDirectInput8A and W::CreateDevice, with the interface pointers as IUnknown: same ABI, one detour for both.
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFGUID, IUnknown**, IUnknown*);
template <class Shader>
using CreateShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, Shader**);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                          D3D11_MAPPED_SUBRESOURCE*);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using IndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using CopySubresourceRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                         ID3D11Resource*, UINT, const D3D11_BOX*);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

// One hooked function: where it lives, and the trampoline that runs the original.
template <class Fn>
struct Hooked {
  void* target = nullptr;
  Fn original = nullptr;
};

Hooked<PresentFn> g_present;
Hooked<Present1Fn> g_present1;
Hooked<CreateDeviceFn> g_createDeviceW;
Hooked<CreateDeviceFn> g_createDeviceA;
Hooked<GetDeviceStateFn> g_getDeviceStateW;
Hooked<GetDeviceStateFn> g_getDeviceStateA;
Hooked<GetDeviceDataFn> g_getDeviceDataW;
Hooked<GetDeviceDataFn> g_getDeviceDataA;
using GetMessageFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
using PeekMessageFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
Hooked<GetMessageFn> g_getMessageW;
Hooked<GetMessageFn> g_getMessageA;
Hooked<PeekMessageFn> g_peekMessageW;
Hooked<PeekMessageFn> g_peekMessageA;
Hooked<CreateShaderFn<ID3D11VertexShader>> g_createVertexShader;
Hooked<CreateShaderFn<ID3D11PixelShader>> g_createPixelShader;
Hooked<CreateShaderFn<ID3D11ComputeShader>> g_createComputeShader;
Hooked<DrawFn> g_draw;
Hooked<MapFn> g_map;
Hooked<DrawIndexedFn> g_drawIndexed;
Hooked<DrawInstancedFn> g_drawInstanced;
Hooked<DrawIndexedInstancedFn> g_drawIndexedInstanced;
Hooked<IndirectFn> g_drawInstancedIndirect;
Hooked<IndirectFn> g_drawIndexedInstancedIndirect;
Hooked<DispatchFn> g_dispatch;
Hooked<IndirectFn> g_dispatchIndirect;
Hooked<CopyResourceFn> g_copyResource;
Hooked<CopySubresourceRegionFn> g_copySubresourceRegion;
Hooked<ExecuteCommandListFn> g_executeCommandList;

std::mutex g_hookMutex;
std::vector<void*> g_captureTargets;  // filled before Present is hooked, only read after
std::once_flag g_firstPresent;
thread_local int t_presentDepth = 0;

const IMAGE_NT_HEADERS* NtHeaders(std::uintptr_t base) {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  return reinterpret_cast<const IMAGE_NT_HEADERS*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
}

HMODULE ModuleOf(const void* address) {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     static_cast<LPCWSTR>(address), &module);
  return module;
}

std::string ModuleName(const void* address) {
  const HMODULE module = ModuleOf(address);
  return module != nullptr ? Utf8(ModulePath(module).filename().wstring()) : "no module";
}

// The pointer a module's file stores at an RVA, relocated to where the module is loaded; 0 if it cannot be read.
std::uintptr_t StoredPointer(HMODULE module, std::uintptr_t rva) {
  const auto base = reinterpret_cast<std::uintptr_t>(module);
  const IMAGE_NT_HEADERS* nt = NtHeaders(base);
  const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
  const IMAGE_SECTION_HEADER* const end = section + nt->FileHeader.NumberOfSections;
  while (section != end &&
         (rva < section->VirtualAddress || rva - section->VirtualAddress + sizeof(std::uintptr_t) > section->SizeOfRawData)) {
    ++section;
  }
  if (section == end) return 0;
  const HANDLE file = CreateFileW(ModulePath(module).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return 0;
  const auto readAt = [file](std::uint64_t offset, void* out, DWORD size) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD read = 0;
    return ReadFile(file, out, size, &read, &at) && read == size;
  };
  decltype(nt->OptionalHeader.ImageBase) preferred = 0;
  std::uintptr_t stored = 0;
  const std::uint64_t headerOffset = reinterpret_cast<std::uintptr_t>(nt) - base;
  const bool read = readAt(headerOffset + offsetof(IMAGE_NT_HEADERS, OptionalHeader) +
                               offsetof(IMAGE_OPTIONAL_HEADER, ImageBase),
                           &preferred, sizeof(preferred)) &&
                    readAt(rva - section->VirtualAddress + section->PointerToRawData, &stored, sizeof(stored));
  CloseHandle(file);
  return read ? stored - static_cast<std::uintptr_t>(preferred) + base : 0;
}

// A vtable slot, resolved to the function the vtable's own module put there. Another overlay can point the slot at its
// own code for a while and put it back later, and a hook placed on that code then never runs. A slot pointing outside
// the vtable's module is read again from the module's file.
void* VtableEntry(void* object, unsigned slot) {
  void* const* const vtable = *static_cast<void* const* const*>(object);
  void* const current = vtable[slot];
  const HMODULE module = ModuleOf(vtable);
  if (module == nullptr) return current;
  const auto base = reinterpret_cast<std::uintptr_t>(module);
  const std::uintptr_t size = NtHeaders(base)->OptionalHeader.SizeOfImage;
  if (reinterpret_cast<std::uintptr_t>(current) - base < size) return current;
  const std::uintptr_t original = StoredPointer(module, reinterpret_cast<std::uintptr_t>(&vtable[slot]) - base);
  if (original - base >= size) {
    spdlog::warn("vtable slot {} of {} points into {} and the file gives nothing better; hooking it there", slot,
                 ModuleName(vtable), ModuleName(current));
    return current;
  }
  spdlog::info("{} {} of {} pointed into {}; hooking the original at {}", contract::kSlotRedirected, slot,
               ModuleName(vtable), ModuleName(current), reinterpret_cast<void*>(original));
  return reinterpret_cast<void*>(original);
}

// Hooks target once. A second, different implementation of the same method is refused: it would
// need its own trampoline, and sharing slot.original would call the wrong function. With enable false the hook is made
// but left out of the target's code (SetCaptureHooks).
template <class Fn>
bool Hook(Hooked<Fn>& slot, void* target, std::type_identity_t<Fn> detour, std::string_view name,
          bool enable = true) {
  const std::scoped_lock lock(g_hookMutex);
  if (slot.target == target) return true;
  if (slot.target != nullptr) {
    spdlog::warn("{} has a second implementation at {} (hooked one at {}); left alone", name, target, slot.target);
    return false;
  }
  MH_STATUS status = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&slot.original));
  if (status == MH_OK && enable) status = MH_EnableHook(target);
  if (status != MH_OK) {
    spdlog::error("hooking {} at {} failed: {}", name, target, MH_StatusToString(status));
    return false;
  }
  slot.target = target;
  spdlog::info("{} {} at {}{}", contract::kHooked, name, target, enable ? "" : ", on while capturing");
  return true;
}

// The hooks only a capture needs are in the game's code just while one records, so its thousands of draws a frame do not
// pass through us otherwise. Queued: the threads are suspended once for all of them.
void SetCaptureHooks(bool on) {
  for (void* const target : g_captureTargets) (on ? MH_QueueEnableHook : MH_QueueDisableHook)(target);
  if (const MH_STATUS status = MH_ApplyQueued(); status != MH_OK) {
    spdlog::error("capture hooks: {}", MH_StatusToString(status));
  }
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

bool EnvFlag(const wchar_t* name) {
  wchar_t value[2]{};
  return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
}

void FirstPresent(IDXGISwapChain* swapChain) {
  if (EnvFlag(contract::kCaptureEnv)) capture::Request();
  DXGI_SWAP_CHAIN_DESC desc{};
  swapChain->GetDesc(&desc);
  spdlog::info("{}: {}x{} format {} buffers {} swap effect {} windowed {} flags 0x{:X}", contract::kFirstPresent,
               desc.BufferDesc.Width, desc.BufferDesc.Height, std::to_underlying(desc.BufferDesc.Format), desc.BufferCount,
               std::to_underlying(desc.SwapEffect), desc.Windowed, desc.Flags);
  ComPtr<ID3D11Device> device;
  if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device)))) {
    spdlog::warn("{}: skipped, the swapchain is not on a D3D11 device", contract::kNgxInit);
    return;
  }
  ngx::Init(device.Get());
}

// A frame: the outermost Present that shows something (DXGI_PRESENT_TEST only asks whether it could).
bool IsFrame(const PresentScope& scope, UINT flags) { return scope.outermost() && (flags & DXGI_PRESENT_TEST) == 0; }

void BeforeFrame(IDXGISwapChain* swapChain) {
  if (capture::Active()) {
    capture::BeforePresent();
    SetCaptureHooks(false);
  }
  std::call_once(g_firstPresent, FirstPresent, swapChain);
  // The output the game scales its scene to; GetDesc only copies the swapchain's description.
  if (DXGI_SWAP_CHAIN_DESC desc{}; SUCCEEDED(swapChain->GetDesc(&desc))) {
    dlss::OnOutputSize(desc.BufferDesc.Width, desc.BufferDesc.Height);
  }
  overlay::OnPresent(swapChain);
}

// After the frame: the capture, and once, why the device went away (DXGI_ERROR_DEVICE_HUNG is a GPU timeout).
void AfterFrame(IDXGISwapChain* swapChain, HRESULT hr) {
  capture::AfterPresent(swapChain);
  if (capture::Active()) SetCaptureHooks(true);
  if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET) return;
  static std::atomic<bool> logged{false};
  if (logged.exchange(true)) return;
  ComPtr<ID3D11Device> device;
  const HRESULT reason = SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device))) ? device->GetDeviceRemovedReason() : hr;
  spdlog::error("{}: Present 0x{:08X}, reason 0x{:08X}, dlss: {}", contract::kDeviceRemoved, static_cast<unsigned>(hr),
                static_cast<unsigned>(reason), dlss::StatusText());
}

HRESULT STDMETHODCALLTYPE PresentDetour(IDXGISwapChain* self, UINT syncInterval, UINT flags) {
  const PresentScope scope;
  if (!IsFrame(scope, flags)) return g_present.original(self, syncInterval, flags);
  BeforeFrame(self);
  const HRESULT hr = g_present.original(self, syncInterval, flags);
  AfterFrame(self, hr);
  return hr;
}

HRESULT STDMETHODCALLTYPE Present1Detour(IDXGISwapChain1* self, UINT syncInterval, UINT flags,
                                         const DXGI_PRESENT_PARAMETERS* parameters) {
  const PresentScope scope;
  if (!IsFrame(scope, flags)) return g_present1.original(self, syncInterval, flags, parameters);
  BeforeFrame(self);
  const HRESULT hr = g_present1.original(self, syncInterval, flags, parameters);
  AfterFrame(self, hr);
  return hr;
}

template <class Shader, Hooked<CreateShaderFn<Shader>>& slot, capture::Stage stage>
HRESULT STDMETHODCALLTYPE CreateShaderDetour(ID3D11Device* self, const void* bytecode, SIZE_T length,
                                             ID3D11ClassLinkage* linkage, Shader** shader) {
  const HRESULT hr = slot.original(self, bytecode, length, linkage, shader);
  if (SUCCEEDED(hr) && bytecode != nullptr && shader != nullptr && *shader != nullptr) {
    capture::OnShaderCreated(stage, bytecode, length, *shader);
    if constexpr (stage == capture::Stage::Pixel) dlss::OnPixelShader(bytecode, length, *shader);
  }
  return hr;
}

// Draw lets DLSS take the TAA pass, so its hook stays in; the other detours only record, and Record ignores a call that
// arrives after the capture ended.
constexpr UINT kFullscreenVertices = 6;  // a full-screen triangle, or a quad as a strip or a list
constexpr char kDrawInstancedIndirect[] = "DrawInstancedIndirect";
constexpr char kDrawIndexedInstancedIndirect[] = "DrawIndexedInstancedIndirect";
constexpr char kDispatchIndirect[] = "DispatchIndirect";

void STDMETHODCALLTYPE DrawDetour(ID3D11DeviceContext* self, UINT vertices, UINT start) {
  if (capture::Active()) {
    capture::Record(self, {.name = "Draw", .kind = capture::Kind::Draw, .args = {vertices, start}, .argc = 2,
                           .fullscreen = vertices <= kFullscreenVertices});
  }
  if (dlss::Draw(self, vertices, start, g_draw.original)) return;
  g_draw.original(self, vertices, start);
}

HRESULT STDMETHODCALLTYPE MapDetour(ID3D11DeviceContext* self, ID3D11Resource* resource, UINT subresource, D3D11_MAP type,
                                    UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped) {
  const HRESULT hr = g_map.original(self, resource, subresource, type, flags, mapped);
  if (SUCCEEDED(hr) && mapped != nullptr) dlss::OnMap(self, resource, mapped->pData);
  return hr;
}

void STDMETHODCALLTYPE DrawIndexedDetour(ID3D11DeviceContext* self, UINT indices, UINT start, INT base) {
  capture::Record(self, {.name = "DrawIndexed", .kind = capture::Kind::Draw, .args = {indices, start, base}, .argc = 3});
  g_drawIndexed.original(self, indices, start, base);
}

void STDMETHODCALLTYPE DrawInstancedDetour(ID3D11DeviceContext* self, UINT vertices, UINT instances, UINT start,
                                           UINT startInstance) {
  capture::Record(self, {.name = "DrawInstanced", .kind = capture::Kind::Draw,
                         .args = {vertices, instances, start, startInstance}, .argc = 4,
                         .fullscreen = vertices <= kFullscreenVertices && instances == 1});
  g_drawInstanced.original(self, vertices, instances, start, startInstance);
}

void STDMETHODCALLTYPE DrawIndexedInstancedDetour(ID3D11DeviceContext* self, UINT indices, UINT instances, UINT start,
                                                  INT base, UINT startInstance) {
  capture::Record(self, {.name = "DrawIndexedInstanced", .kind = capture::Kind::Draw,
                         .args = {indices, instances, start, base, startInstance}, .argc = 5});
  g_drawIndexedInstanced.original(self, indices, instances, start, base, startInstance);
}

template <Hooked<IndirectFn>& slot, const char* name, capture::Kind kind>
void STDMETHODCALLTYPE IndirectDetour(ID3D11DeviceContext* self, ID3D11Buffer* arguments, UINT offset) {
  capture::Record(self, {.name = name, .kind = kind, .args = {offset}, .argc = 1});
  slot.original(self, arguments, offset);
}

void STDMETHODCALLTYPE DispatchDetour(ID3D11DeviceContext* self, UINT x, UINT y, UINT z) {
  capture::Record(self, {.name = "Dispatch", .kind = capture::Kind::Dispatch, .args = {x, y, z}, .argc = 3});
  g_dispatch.original(self, x, y, z);
}

void STDMETHODCALLTYPE CopyResourceDetour(ID3D11DeviceContext* self, ID3D11Resource* dst, ID3D11Resource* src) {
  capture::Record(self, {.name = "CopyResource", .kind = capture::Kind::Copy, .dst = dst, .src = src});
  g_copyResource.original(self, dst, src);
}

void STDMETHODCALLTYPE CopySubresourceRegionDetour(ID3D11DeviceContext* self, ID3D11Resource* dst, UINT dstSubresource,
                                                   UINT x, UINT y, UINT z, ID3D11Resource* src, UINT srcSubresource,
                                                   const D3D11_BOX* box) {
  capture::Record(self, {.name = "CopySubresourceRegion", .kind = capture::Kind::Copy,
                         .args = {dstSubresource, x, y, z, srcSubresource}, .argc = 5, .dst = dst, .src = src});
  g_copySubresourceRegion.original(self, dst, dstSubresource, x, y, z, src, srcSubresource, box);
}

void STDMETHODCALLTYPE ExecuteCommandListDetour(ID3D11DeviceContext* self, ID3D11CommandList* list, BOOL restore) {
  capture::Record(self, {.name = "ExecuteCommandList", .kind = capture::Kind::Execute});
  g_executeCommandList.original(self, list, restore);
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

// The menu's cursor moves with the game's mouse: the system cursor is pinned (see overlay.h).
void ForwardMouse(const DIDEVICEOBJECTDATA& event) {
  if (event.dwOfs == DIMOFS_X) {
    overlay::AddMouseMotion(static_cast<LONG>(event.dwData), 0);
  } else if (event.dwOfs == DIMOFS_Y) {
    overlay::AddMouseMotion(0, static_cast<LONG>(event.dwData));
  } else if (event.dwOfs == DIMOFS_BUTTON0 || event.dwOfs == DIMOFS_BUTTON1) {
    overlay::SetMouseButton(event.dwOfs - DIMOFS_BUTTON0, (event.dwData & 0x80) != 0);
  }
}

std::atomic<unsigned> g_readsNoted{0};

// Logs once per method and device type which of the game's reads the menu holds back.
void NoteRead(unsigned method, BYTE type) {
  constexpr std::array<std::string_view, 2> kMethods{"GetDeviceState", "GetDeviceData"};
  const bool mouse = type == DI8DEVTYPE_MOUSE;
  const unsigned bit = 1u << (method * 2 + (mouse ? 1u : 0u));
  if ((g_readsNoted.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
    spdlog::info("{}: {} via {}", contract::kInputRead, mouse ? "mouse" : "keyboard", kMethods[method]);
  }
}

template <Hooked<GetDeviceStateFn>& slot>
HRESULT STDMETHODCALLTYPE GetDeviceStateDetour(IDirectInputDevice8W* self, DWORD size, void* data) {
  const HRESULT hr = slot.original(self, size, data);
  const BYTE type = CapturedType(self);
  if (type == 0) return hr;
  NoteRead(0, type);
  if (FAILED(hr) || data == nullptr) return hr;
  if (type == DI8DEVTYPE_MOUSE && size >= sizeof(DIMOUSESTATE)) {
    const auto* mouse = static_cast<const DIMOUSESTATE*>(data);
    overlay::AddMouseMotion(mouse->lX, mouse->lY);
    overlay::SetMouseButton(0, (mouse->rgbButtons[0] & 0x80) != 0);
    overlay::SetMouseButton(1, (mouse->rgbButtons[1] & 0x80) != 0);
  }
  std::memset(data, 0, size);
  return hr;
}

// Buffered input: presses and motion are dropped, releases kept, so a key held when the menu opened is not left down.
template <Hooked<GetDeviceDataFn>& slot>
HRESULT STDMETHODCALLTYPE GetDeviceDataDetour(IDirectInputDevice8W* self, DWORD eventSize, DIDEVICEOBJECTDATA* events,
                                              DWORD* count, DWORD flags) {
  const HRESULT hr = slot.original(self, eventSize, events, count, flags);
  const BYTE type = CapturedType(self);
  if (type == 0) return hr;
  NoteRead(1, type);
  if (FAILED(hr) || events == nullptr || count == nullptr) return hr;
  auto* bytes = reinterpret_cast<std::byte*>(events);
  DWORD kept = 0;
  for (DWORD i = 0; i < *count; ++i) {
    const auto* event = reinterpret_cast<const DIDEVICEOBJECTDATA*>(bytes + std::size_t{i} * eventSize);
    if (type == DI8DEVTYPE_MOUSE && (flags & DIGDD_PEEK) == 0) ForwardMouse(*event);  // a peek comes back next call
    const bool release = (event->dwData & 0x80) == 0 && (type == DI8DEVTYPE_KEYBOARD || event->dwOfs >= DIMOFS_BUTTON0);
    if (!release) continue;
    if (kept != i) std::memmove(bytes + std::size_t{kept} * eventSize, event, eventSize);
    ++kept;
  }
  *count = kept;
  return hr;
}

// ETS2 reads keys from WM_KEYDOWN as well as from DirectInput. While the menu has input, presses, typing and mouse
// motion reach the game's windows as WM_NULL; releases pass, and so does Alt+F4.
bool HeldBack(const MSG& msg) {
  switch (msg.message) {
    case WM_SYSKEYDOWN:
      return msg.wParam != VK_F4;
    case WM_KEYDOWN: case WM_CHAR: case WM_DEADCHAR: case WM_SYSCHAR: case WM_SYSDEADCHAR: case WM_UNICHAR:
    case WM_MOUSEMOVE: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
      return true;
    default:
      return false;
  }
}

void FilterMessage(MSG* msg) {
  if (msg != nullptr && overlay::CapturingInput() && HeldBack(*msg)) msg->message = WM_NULL;
}

template <Hooked<GetMessageFn>& slot>
BOOL WINAPI GetMessageDetour(LPMSG msg, HWND window, UINT first, UINT last) {
  const BOOL result = slot.original(msg, window, first, last);
  if (result > 0) FilterMessage(msg);  // 0 is WM_QUIT, -1 an error
  return result;
}

template <Hooked<PeekMessageFn>& slot>
BOOL WINAPI PeekMessageDetour(LPMSG msg, HWND window, UINT first, UINT last, UINT remove) {
  const BOOL result = slot.original(msg, window, first, last, remove);
  if (result != FALSE) FilterMessage(msg);
  return result;
}

// Every D3D11 device and immediate context, like every DXGI swapchain, shares one implementation of each method:
// hooking them through throwaway objects covers the game's whether they already exist or come later.
void HookDevice(ID3D11Device* device) {
  Hook(g_createVertexShader, VtableEntry(device, kSlotD3DDeviceCreateVertexShader),
       &CreateShaderDetour<ID3D11VertexShader, g_createVertexShader, capture::Stage::Vertex>,
       "ID3D11Device::CreateVertexShader");
  Hook(g_createPixelShader, VtableEntry(device, kSlotD3DDeviceCreatePixelShader),
       &CreateShaderDetour<ID3D11PixelShader, g_createPixelShader, capture::Stage::Pixel>,
       "ID3D11Device::CreatePixelShader");
  Hook(g_createComputeShader, VtableEntry(device, kSlotD3DDeviceCreateComputeShader),
       &CreateShaderDetour<ID3D11ComputeShader, g_createComputeShader, capture::Stage::Compute>,
       "ID3D11Device::CreateComputeShader");
  ComPtr<ID3D11DeviceContext> context;
  device->GetImmediateContext(&context);
  void* const immediate = context.Get();
  Hook(g_draw, VtableEntry(immediate, kSlotD3DContextDraw), &DrawDetour, "ID3D11DeviceContext::Draw");
  Hook(g_map, VtableEntry(immediate, kSlotD3DContextMap), &MapDetour, "ID3D11DeviceContext::Map");
  const auto hookForCapture = [immediate](auto& slot, unsigned index, auto detour, std::string_view name) {
    if (Hook(slot, VtableEntry(immediate, index), detour, name, false)) g_captureTargets.push_back(slot.target);
  };
  hookForCapture(g_drawIndexed, kSlotD3DContextDrawIndexed, &DrawIndexedDetour, "ID3D11DeviceContext::DrawIndexed");
  hookForCapture(g_drawInstanced, kSlotD3DContextDrawInstanced, &DrawInstancedDetour, "ID3D11DeviceContext::DrawInstanced");
  hookForCapture(g_drawIndexedInstanced, kSlotD3DContextDrawIndexedInstanced, &DrawIndexedInstancedDetour,
                 "ID3D11DeviceContext::DrawIndexedInstanced");
  hookForCapture(g_drawInstancedIndirect, kSlotD3DContextDrawInstancedIndirect,
                 &IndirectDetour<g_drawInstancedIndirect, kDrawInstancedIndirect, capture::Kind::Draw>,
                 "ID3D11DeviceContext::DrawInstancedIndirect");
  hookForCapture(g_drawIndexedInstancedIndirect, kSlotD3DContextDrawIndexedInstancedIndirect,
                 &IndirectDetour<g_drawIndexedInstancedIndirect, kDrawIndexedInstancedIndirect, capture::Kind::Draw>,
                 "ID3D11DeviceContext::DrawIndexedInstancedIndirect");
  hookForCapture(g_dispatch, kSlotD3DContextDispatch, &DispatchDetour, "ID3D11DeviceContext::Dispatch");
  hookForCapture(g_dispatchIndirect, kSlotD3DContextDispatchIndirect,
                 &IndirectDetour<g_dispatchIndirect, kDispatchIndirect, capture::Kind::Dispatch>,
                 "ID3D11DeviceContext::DispatchIndirect");
  hookForCapture(g_copyResource, kSlotD3DContextCopyResource, &CopyResourceDetour, "ID3D11DeviceContext::CopyResource");
  hookForCapture(g_copySubresourceRegion, kSlotD3DContextCopySubresourceRegion, &CopySubresourceRegionDetour,
                 "ID3D11DeviceContext::CopySubresourceRegion");
  hookForCapture(g_executeCommandList, kSlotD3DContextExecuteCommandList, &ExecuteCommandListDetour,
                 "ID3D11DeviceContext::ExecuteCommandList");
}

void HookGraphics() {
  const WNDCLASSEXW windowClass{.cbSize = sizeof(WNDCLASSEXW),
                                .lpfnWndProc = DefWindowProcW,
                                .hInstance = Self(),
                                .lpszClassName = L"ets2dlss_probe"};
  RegisterClassExW(&windowClass);
  const HWND window =
      CreateWindowExW(0, windowClass.lpszClassName, L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, windowClass.hInstance, nullptr);

  const DXGI_SWAP_CHAIN_DESC desc{.BufferDesc = {.Width = 8, .Height = 8, .Format = DXGI_FORMAT_R8G8B8A8_UNORM},
                                  .SampleDesc = {.Count = 1, .Quality = 0},
                                  .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
                                  .BufferCount = 2,
                                  .OutputWindow = window,
                                  .Windowed = TRUE,
                                  .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
  ComPtr<IDXGISwapChain> swapChain;
  ComPtr<ID3D11Device> device;
  // WARP: no second device on the game's GPU, and the swapchain is the same DXGI class.
  const HRESULT hr = window == nullptr ? HRESULT_FROM_WIN32(GetLastError())
                                       : D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                                                       D3D11_SDK_VERSION, &desc, &swapChain, &device, nullptr,
                                                                       nullptr);
  if (SUCCEEDED(hr)) {
    HookDevice(device.Get());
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

// DirectInput is hooked on the objects the game itself gets. A device made here for the purpose can be another
// overlay's wrapper (Steam's hands one out), whose methods the game's own devices never call.

// Hooks a device's reads where its methods are, unless the other character set already hooked those very functions.
template <Hooked<GetDeviceStateFn>& state, Hooked<GetDeviceDataFn>& data, Hooked<GetDeviceStateFn>& otherState,
          Hooked<GetDeviceDataFn>& otherData>
void HookReads(void* device, std::string_view stateName, std::string_view dataName) {
  void* const stateTarget = VtableEntry(device, kSlotDeviceGetDeviceState);
  void* const dataTarget = VtableEntry(device, kSlotDeviceGetDeviceData);
  if (stateTarget != otherState.target) Hook(state, stateTarget, &GetDeviceStateDetour<state>, stateName);
  if (dataTarget != otherData.target) Hook(data, dataTarget, &GetDeviceDataDetour<data>, dataName);
}

const char* DeviceKind(IDirectInputDevice8W* device) {
  DIDEVCAPS caps{};
  caps.dwSize = sizeof(caps);
  if (FAILED(device->GetCapabilities(&caps))) return "unknown";
  switch (GET_DIDEVICE_TYPE(caps.dwDevType)) {
    case DI8DEVTYPE_KEYBOARD: return "keyboard";
    case DI8DEVTYPE_MOUSE: return "mouse";
    default: return "other";
  }
}

template <Hooked<CreateDeviceFn>& slot, bool kWide>
HRESULT STDMETHODCALLTYPE CreateDeviceDetour(IUnknown* self, REFGUID guid, IUnknown** device, IUnknown* outer) {
  const HRESULT hr = slot.original(self, guid, device, outer);
  if (FAILED(hr) || device == nullptr || *device == nullptr) return hr;
  void* const created = *device;
  // GetCapabilities takes no string, so the W declaration serves an A device too.
  spdlog::info("{}: {} ({}), methods in {}", contract::kGameDevice, DeviceKind(static_cast<IDirectInputDevice8W*>(created)),
               kWide ? "W" : "A", ModuleName(*static_cast<void* const*>(created)));
  if constexpr (kWide) {
    HookReads<g_getDeviceStateW, g_getDeviceDataW, g_getDeviceStateA, g_getDeviceDataA>(
        created, "IDirectInputDevice8W::GetDeviceState", "IDirectInputDevice8W::GetDeviceData");
  } else {
    HookReads<g_getDeviceStateA, g_getDeviceDataA, g_getDeviceStateW, g_getDeviceDataW>(
        created, "IDirectInputDevice8A::GetDeviceState", "IDirectInputDevice8A::GetDeviceData");
  }
  return hr;
}

// The game's DirectInput8Create: System32's, with CreateDevice hooked on the object it returns.
HRESULT CreateDirectInput(HINSTANCE instance, DWORD version, REFIID iid, void** out, IUnknown* outer) {
  static const auto create = [] {
    // The path the other exports forward to (proxy_dinput8.cpp), so this is the same module.
    const HMODULE system = LoadLibraryW(L"\\\\.\\GLOBALROOT\\SystemRoot\\System32\\dinput8.dll");
    return reinterpret_cast<DirectInput8CreateFn>(system != nullptr ? GetProcAddress(system, "DirectInput8Create") : nullptr);
  }();
  if (create == nullptr) {
    spdlog::error("System32 dinput8.dll has no DirectInput8Create; the game gets no DirectInput");
    return E_FAIL;
  }
  const HRESULT hr = create(instance, version, iid, out, outer);
  if (FAILED(hr) || out == nullptr || *out == nullptr) return hr;
  void* const target = VtableEntry(*out, kSlotInputCreateDevice);
  if (iid == IID_IDirectInput8W && target != g_createDeviceA.target) {
    Hook(g_createDeviceW, target, &CreateDeviceDetour<g_createDeviceW, true>, "IDirectInput8W::CreateDevice");
  } else if (iid == IID_IDirectInput8A && target != g_createDeviceW.target) {
    Hook(g_createDeviceA, target, &CreateDeviceDetour<g_createDeviceA, false>, "IDirectInput8A::CreateDevice");
  }
  return hr;
}

void HookMessages() {
  const HMODULE user32 = GetModuleHandleW(L"user32.dll");
  const auto entry = [user32](const char* name) { return reinterpret_cast<void*>(GetProcAddress(user32, name)); };
  Hook(g_getMessageW, entry("GetMessageW"), &GetMessageDetour<g_getMessageW>, "GetMessageW");
  Hook(g_getMessageA, entry("GetMessageA"), &GetMessageDetour<g_getMessageA>, "GetMessageA");
  Hook(g_peekMessageW, entry("PeekMessageW"), &PeekMessageDetour<g_peekMessageW>, "PeekMessageW");
  Hook(g_peekMessageA, entry("PeekMessageA"), &PeekMessageDetour<g_peekMessageA>, "PeekMessageA");
}

DWORD WINAPI InstallThread(void*) {
  capture::SetDumpShaders(LoadSettings().dumpShaders);
  HookGraphics();
  HookMessages();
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

// Exported as DirectInput8Create (proxy_dinput8.cpp).
extern "C" HRESULT WINAPI ProxyDirectInput8Create(HINSTANCE instance, DWORD version, REFIID iid, void** out,
                                                  IUnknown* outer) {
  return ets2dlss::hooks::CreateDirectInput(instance, version, iid, out, outer);
}
