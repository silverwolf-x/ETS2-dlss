#include "hooks.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <MinHook.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <type_traits>

#include "contract.h"
#include "ngx.h"
#include "runtime.h"
#include "vtbl_slots.h"

// d3d11.lib's import slots. Naming them makes d3d11.dll a load-time import of this DLL, so the loader
// has mapped it and filled these slots before DllMain runs: no LoadLibrary under the loader lock.
extern "C" void* __imp_D3D11CreateDevice;
extern "C" void* __imp_D3D11CreateDeviceAndSwapChain;

namespace ets2dlss::hooks {
namespace {

using Microsoft::WRL::ComPtr;

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

// One hooked function: where it lives, and the trampoline that runs the original.
template <class Fn>
struct Hooked {
  void* target = nullptr;
  Fn original = nullptr;
};

Hooked<PFN_D3D11_CREATE_DEVICE> g_createDevice;
Hooked<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN> g_createDeviceAndSwapChain;
Hooked<CreateSwapChainFn> g_createSwapChain;
Hooked<CreateSwapChainForHwndFn> g_createSwapChainForHwnd;
Hooked<PresentFn> g_present;
Hooked<Present1Fn> g_present1;
Hooked<ResizeBuffersFn> g_resizeBuffers;

std::mutex g_hookMutex;
std::atomic<std::uint64_t> g_frames{0};
std::once_flag g_ngxOnce;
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

void OnPresent(IDXGISwapChain* swapChain, UINT flags) {
  if (flags & DXGI_PRESENT_TEST) return;
  if (g_frames.fetch_add(1, std::memory_order_relaxed) == 0) spdlog::info("{}", contract::kFirstPresent);
  std::call_once(g_ngxOnce, [swapChain] {
    ComPtr<ID3D11Device> device;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&device)))) {
      ngx::Init(device.Get());
    } else {
      spdlog::warn("{}: skipped, the swapchain is not on a D3D11 device", contract::kNgxInit);
    }
  });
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

HRESULT STDMETHODCALLTYPE ResizeBuffersDetour(IDXGISwapChain* self, UINT count, UINT width, UINT height, DXGI_FORMAT format,
                                              UINT flags) {
  const HRESULT hr = g_resizeBuffers.original(self, count, width, height, format, flags);
  spdlog::info("swapchain resized to {}x{} format {}: hr 0x{:08X}", width, height, static_cast<int>(format),
               static_cast<unsigned>(hr));
  return hr;
}

void OnSwapChain(IDXGISwapChain* swapChain) {
  DXGI_SWAP_CHAIN_DESC desc{};
  swapChain->GetDesc(&desc);
  spdlog::info("{}: {}x{} format {} buffers {} swap effect {} windowed {}", contract::kSwapChainCreated, desc.BufferDesc.Width,
               desc.BufferDesc.Height, static_cast<int>(desc.BufferDesc.Format), desc.BufferCount,
               static_cast<int>(desc.SwapEffect), desc.Windowed);
  Hook(g_present, VtableEntry(swapChain, kSlotSwapChainPresent), &PresentDetour, "IDXGISwapChain::Present");
  Hook(g_resizeBuffers, VtableEntry(swapChain, kSlotSwapChainResizeBuffers), &ResizeBuffersDetour,
       "IDXGISwapChain::ResizeBuffers");
  ComPtr<IDXGISwapChain1> swapChain1;
  if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain1)))) {
    Hook(g_present1, VtableEntry(swapChain1.Get(), kSlotSwapChain1Present1), &Present1Detour, "IDXGISwapChain1::Present1");
  }
}

HRESULT STDMETHODCALLTYPE CreateSwapChainDetour(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                                IDXGISwapChain** swapChain) {
  const HRESULT hr = g_createSwapChain.original(self, device, desc, swapChain);
  if (SUCCEEDED(hr) && swapChain != nullptr && *swapChain != nullptr) OnSwapChain(*swapChain);
  return hr;
}

HRESULT STDMETHODCALLTYPE CreateSwapChainForHwndDetour(IDXGIFactory2* self, IUnknown* device, HWND window,
                                                       const DXGI_SWAP_CHAIN_DESC1* desc,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
                                                       IDXGIOutput* output, IDXGISwapChain1** swapChain) {
  const HRESULT hr = g_createSwapChainForHwnd.original(self, device, window, desc, fullscreenDesc, output, swapChain);
  if (SUCCEEDED(hr) && swapChain != nullptr && *swapChain != nullptr) OnSwapChain(*swapChain);
  return hr;
}

// Every DXGI factory instance shares one implementation, so hooking the factory behind this
// device also covers the factory the game made earlier with CreateDXGIFactory1.
void OnDevice(ID3D11Device* device) {
  ComPtr<IDXGIDevice> dxgiDevice;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory> factory;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
      FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
    spdlog::warn("{}: cannot reach its DXGI factory", contract::kDeviceCreated);
    return;
  }
  DXGI_ADAPTER_DESC desc{};
  adapter->GetDesc(&desc);
  spdlog::info("{}: feature level 0x{:X}, adapter '{}' vendor 0x{:04X}", contract::kDeviceCreated,
               static_cast<unsigned>(device->GetFeatureLevel()), Utf8(desc.Description), desc.VendorId);
  Hook(g_createSwapChain, VtableEntry(factory.Get(), kSlotFactoryCreateSwapChain), &CreateSwapChainDetour,
       "IDXGIFactory::CreateSwapChain");
  ComPtr<IDXGIFactory2> factory2;
  if (SUCCEEDED(factory.As(&factory2))) {
    Hook(g_createSwapChainForHwnd, VtableEntry(factory2.Get(), kSlotFactory2CreateSwapChainForHwnd),
         &CreateSwapChainForHwndDetour, "IDXGIFactory2::CreateSwapChainForHwnd");
  }
}

HRESULT WINAPI CreateDeviceDetour(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
                                  const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount, UINT sdkVersion,
                                  ID3D11Device** device, D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** context) {
  const HRESULT hr = g_createDevice.original(adapter, driverType, software, flags, featureLevels, featureLevelCount, sdkVersion,
                                             device, featureLevel, context);
  if (SUCCEEDED(hr) && device != nullptr && *device != nullptr) OnDevice(*device);
  return hr;
}

HRESULT WINAPI CreateDeviceAndSwapChainDetour(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
                                              const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount, UINT sdkVersion,
                                              const DXGI_SWAP_CHAIN_DESC* swapChainDesc, IDXGISwapChain** swapChain,
                                              ID3D11Device** device, D3D_FEATURE_LEVEL* featureLevel,
                                              ID3D11DeviceContext** context) {
  const HRESULT hr = g_createDeviceAndSwapChain.original(adapter, driverType, software, flags, featureLevels, featureLevelCount,
                                                         sdkVersion, swapChainDesc, swapChain, device, featureLevel, context);
  if (SUCCEEDED(hr)) {
    if (device != nullptr && *device != nullptr) OnDevice(*device);
    if (swapChain != nullptr && *swapChain != nullptr) OnSwapChain(*swapChain);
  }
  return hr;
}

}  // namespace

void Install() {
  const MH_STATUS status = MH_Initialize();
  if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
    spdlog::error("MinHook init failed: {}", MH_StatusToString(status));
    return;
  }
  Hook(g_createDevice, __imp_D3D11CreateDevice, &CreateDeviceDetour, "D3D11CreateDevice");
  Hook(g_createDeviceAndSwapChain, __imp_D3D11CreateDeviceAndSwapChain, &CreateDeviceAndSwapChainDetour,
       "D3D11CreateDeviceAndSwapChain");
}

}  // namespace ets2dlss::hooks
