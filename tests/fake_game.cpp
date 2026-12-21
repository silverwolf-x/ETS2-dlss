// Stand-in for eurotrucks2.exe, in the game's order: the renderer comes up and presents first, and only later is
// dinput8.dll (the proxy, found in the exe folder) loaded at runtime for keyboard and mouse. The proxy must still hook
// the swapchain that already exists, draw its menu (opened through the debug environment variable, as CI has no key to
// press), and leave ResizeBuffers working while the menu is up.
//   fake_game.exe        WARP device (CI)
//   fake_game.exe --hw   high-performance GPU; with nvngx_dlss.dll next to it, the log should show DLSS-SR available=1
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <d3d11.h>
#include <dinput.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "contract.h"

using Microsoft::WRL::ComPtr;
namespace contract = ets2dlss::contract;

namespace {

constexpr float kClear[4] = {0.1f, 0.2f, 0.3f, 1.0f};
constexpr int kClearBytes[3] = {26, 51, 77};  // kClear as UNORM8, give or take rounding

int Fail(const char* what, HRESULT hr = S_OK) {
  std::fprintf(stderr, "FAIL: %s (hr=0x%08lX)\n", what, static_cast<unsigned long>(hr));
  return 1;
}

std::filesystem::path ExeDir() {
  std::wstring buffer(32768, L'\0');
  buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
  return std::filesystem::path(buffer).parent_path();
}

std::string ReadLog() {
  std::ifstream file(ExeDir() / contract::kDataDirName / contract::kLogFileName, std::ios::binary);
  std::stringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

ComPtr<IDXGIAdapter1> HighPerformanceAdapter() {
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
  }
  return adapter;
}

struct Game {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> swapChain;

  HRESULT Frame() {
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> view;
    HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &view);
    if (FAILED(hr)) return hr;
    context->ClearRenderTargetView(view.Get(), kClear);
    return swapChain->Present(0, 0);
  }

  // One pixel of the current back buffer. FLIP_SEQUENTIAL keeps what was presented two frames ago, menu included,
  // until the next Frame() clears it.
  std::array<std::uint8_t, 4> Pixel(UINT x, UINT y) {
    std::array<std::uint8_t, 4> rgba{};
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return rgba;
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    desc.Width = 1;
    desc.Height = 1;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return rgba;
    const D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, backBuffer.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      std::memcpy(rgba.data(), mapped.pData, rgba.size());
      context->Unmap(staging.Get(), 0);
    }
    return rgba;
  }
};

bool DiffersFromClear(const std::array<std::uint8_t, 4>& rgba, int tolerance) {
  for (int c = 0; c < 3; ++c) {
    if (std::abs(static_cast<int>(rgba[c]) - kClearBytes[c]) > tolerance) return true;
  }
  return false;
}

// The menu sits at (24, 24) at these sizes: (28, 60) is inside its body, the far corner is outside it.
bool MenuVisible(Game& game, UINT width, UINT height) {
  for (int i = 0; i < 3; ++i) {
    if (FAILED(game.Frame())) return false;
  }
  const auto inside = game.Pixel(28, 60);
  const auto corner = game.Pixel(width - 4, height - 4);
  std::printf("%ux%u: menu pixel %d,%d,%d; corner %d,%d,%d\n", width, height, inside[0], inside[1], inside[2], corner[0],
              corner[1], corner[2]);
  return DiffersFromClear(inside, 10) && !DiffersFromClear(corner, 1);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const bool hardware = argc > 1 && std::wstring_view(argv[1]) == L"--hw";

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
  Game game;
  HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr,
                                 0, D3D11_SDK_VERSION, &game.device, nullptr, &game.context);
  if (FAILED(hr)) return Fail("D3D11CreateDevice", hr);

  ComPtr<IDXGIDevice> dxgiDevice;
  ComPtr<IDXGIAdapter> deviceAdapter;
  ComPtr<IDXGIFactory> factory;
  if (FAILED(hr = game.device.As(&dxgiDevice)) || FAILED(hr = dxgiDevice->GetAdapter(&deviceAdapter)) ||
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
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  if (FAILED(hr = factory->CreateSwapChain(game.device.Get(), &desc, &game.swapChain))) return Fail("CreateSwapChain", hr);

  // The renderer runs before input exists.
  for (int frame = 0; frame < 3; ++frame) {
    if (FAILED(hr = game.Frame())) return Fail("Present before the proxy loads", hr);
  }

  SetEnvironmentVariableW(contract::kOpenMenuEnv, L"1");
  HMODULE proxy = LoadLibraryW(L"dinput8.dll");
  if (proxy == nullptr) return Fail("LoadLibraryW(dinput8.dll)", HRESULT_FROM_WIN32(GetLastError()));
  wchar_t proxyPath[MAX_PATH]{};
  GetModuleFileNameW(proxy, proxyPath, MAX_PATH);
  std::error_code ignored;
  if (!std::filesystem::equivalent(proxyPath, ExeDir() / L"dinput8.dll", ignored)) {
    return Fail("dinput8.dll did not come from the exe folder");
  }

  using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
  const auto create = reinterpret_cast<CreateFn>(GetProcAddress(proxy, "DirectInput8Create"));
  ComPtr<IDirectInput8W> input;
  ComPtr<IDirectInputDevice8W> keyboard;
  if (create == nullptr) return Fail("the proxy does not export DirectInput8Create");
  if (FAILED(hr = create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &input, nullptr)) ||
      FAILED(hr = input->CreateDevice(GUID_SysKeyboard, &keyboard, nullptr))) {
    return Fail("DirectInput keyboard through the proxy", hr);
  }

  // The proxy hooks from its own thread: keep presenting until every milestone is in its log.
  const std::string expected[] = {
      std::string(contract::kHooked) + " IDXGISwapChain::Present ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceState ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceData ",
      contract::kFirstPresent,
      contract::kNgxInit,
      contract::kOverlayDrawn,
      // The default key, named as the footer shows it ("Num 0" once, from a scan code without its extended bit).
      std::string(contract::kMenuKey) + " Insert (45)",
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  for (;;) {
    if (FAILED(hr = game.Frame())) return Fail("Present after the proxy loaded", hr);
    const std::string log = ReadLog();
    int missing = 0;
    for (const std::string& marker : expected) {
      if (log.find(marker) == std::string::npos) ++missing;
    }
    if (missing == 0) break;
    if (std::chrono::steady_clock::now() > deadline) {
      for (const std::string& marker : expected) {
        if (log.find(marker) == std::string::npos) std::fprintf(stderr, "FAIL: log lacks '%s'\n", marker.c_str());
      }
      std::printf("--- log ---\n%s\n", log.c_str());
      return 1;
    }
    Sleep(10);
  }

  int failures = 0;
  if (!MenuVisible(game, 640, 360)) failures += Fail("menu not on the back buffer");
  // Like the game on a mode change: the proxy must hold no reference to the back buffer.
  game.context->ClearState();
  if (FAILED(hr = game.swapChain->ResizeBuffers(0, 800, 450, DXGI_FORMAT_UNKNOWN, 0))) {
    failures += Fail("ResizeBuffers with the menu open", hr);
  } else if (!MenuVisible(game, 800, 450)) {
    failures += Fail("menu not on the back buffer after ResizeBuffers");
  }

  std::printf("--- log ---\n%s\n", ReadLog().c_str());
  return failures == 0 ? 0 : 1;
}
