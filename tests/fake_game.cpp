// Stand-in for eurotrucks2.exe. Like the game, it imports dinput8.dll (the proxy, found in the exe
// folder) and d3d11.dll at load time, makes its swapchain through the DXGI factory, and presents.
// Then it checks the proxy log for every hook milestone.
//   fake_game.exe        WARP device (CI)
//   fake_game.exe --hw   high-performance GPU; with nvngx_dlss.dll next to it, NGX should report DLSS-SR
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <d3d11.h>
#include <dinput.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include "contract.h"

using Microsoft::WRL::ComPtr;
namespace contract = ets2dlss::contract;

namespace {

int Fail(const char* what, HRESULT hr = S_OK) {
  std::fprintf(stderr, "FAIL: %s (hr=0x%08lX)\n", what, static_cast<unsigned long>(hr));
  return 1;
}

std::filesystem::path ExeDir() {
  std::wstring buffer(32768, L'\0');
  buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
  return std::filesystem::path(buffer).parent_path();
}

ComPtr<IDXGIAdapter1> HighPerformanceAdapter() {
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
  }
  return adapter;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const bool hardware = argc > 1 && std::wstring_view(argv[1]) == L"--hw";

  ComPtr<IDirectInput8W> input;
  HRESULT hr = DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W,
                                  reinterpret_cast<void**>(input.GetAddressOf()), nullptr);
  if (FAILED(hr)) return Fail("DirectInput8Create through the proxy", hr);

  WNDCLASSW windowClass{};
  windowClass.lpfnWndProc = DefWindowProcW;
  windowClass.hInstance = GetModuleHandleW(nullptr);
  windowClass.lpszClassName = L"ets2dlss_fake_game";
  RegisterClassW(&windowClass);
  HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"fake game", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                nullptr, windowClass.hInstance, nullptr);
  if (window == nullptr) return Fail("CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));

  ComPtr<IDXGIAdapter1> adapter;
  if (hardware) {
    adapter = HighPerformanceAdapter();
    if (!adapter) return Fail("no hardware adapter");
  }
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                         D3D11_SDK_VERSION, &device, nullptr, &context);
  if (FAILED(hr)) return Fail("D3D11CreateDevice", hr);

  ComPtr<IDXGIDevice> dxgiDevice;
  ComPtr<IDXGIAdapter> deviceAdapter;
  ComPtr<IDXGIFactory> factory;
  if (FAILED(hr = device.As(&dxgiDevice)) || FAILED(hr = dxgiDevice->GetAdapter(&deviceAdapter)) ||
      FAILED(hr = deviceAdapter->GetParent(IID_PPV_ARGS(&factory)))) {
    return Fail("reach the DXGI factory", hr);
  }
  DXGI_SWAP_CHAIN_DESC desc{};
  desc.BufferDesc.Width = 640;
  desc.BufferDesc.Height = 360;
  desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.OutputWindow = window;
  desc.Windowed = TRUE;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain> swapChain;
  if (FAILED(hr = factory->CreateSwapChain(device.Get(), &desc, &swapChain))) return Fail("CreateSwapChain", hr);

  for (int frame = 0; frame < 5; ++frame) {
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) ||
        FAILED(hr = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &view))) {
      return Fail("back buffer view", hr);
    }
    const float color[4] = {0.1f, 0.2f, 0.3f, 1.0f};
    context->ClearRenderTargetView(view.Get(), color);
    if (FAILED(hr = swapChain->Present(0, 0))) return Fail("Present", hr);
  }

  const std::filesystem::path logPath = ExeDir() / contract::kDataDirName / contract::kLogFileName;
  std::ifstream file(logPath, std::ios::binary);
  if (!file) return Fail("open the proxy log");
  std::stringstream contents;
  contents << file.rdbuf();
  const std::string log = contents.str();

  const std::string expected[] = {
      std::string(contract::kHooked) + " D3D11CreateDevice ",
      std::string(contract::kHooked) + " IDXGIFactory::CreateSwapChain ",
      std::string(contract::kHooked) + " IDXGISwapChain::Present ",
      contract::kDeviceCreated,
      contract::kSwapChainCreated,
      contract::kFirstPresent,
      contract::kNgxInit,
  };
  int missing = 0;
  for (const std::string& marker : expected) {
    if (log.find(marker) == std::string::npos) {
      std::fprintf(stderr, "FAIL: log lacks '%s'\n", marker.c_str());
      ++missing;
    }
  }
  std::printf("--- %s ---\n%s\n", logPath.string().c_str(), log.c_str());
  return missing == 0 ? 0 : 1;
}
