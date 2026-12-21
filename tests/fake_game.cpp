// Stand-in for eurotrucks2.exe. The renderer comes up and presents first; dinput8.dll (the proxy, found in the exe
// folder) is loaded at runtime. The proxy must still hook the swapchain that already exists, see the shaders created
// after it, capture a frame, draw its menu (CI has no key to press, so environment variables open the menu and ask for
// the capture) and leave ResizeBuffers working while the menu is up.
// Like ETS2, it takes DirectInput8Create from the proxy by name. Like an overlay, it points DirectInput's device methods
// elsewhere while the proxy hooks the game's keyboard, then puts them back: the proxy's hooks must still see the reads,
// and window messages must be held back too.
//   fake_game.exe        WARP device (CI)
//   fake_game.exe --hw   high-performance GPU; with nvngx_dlss.dll next to it, the log should show DLSS-SR available=1
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dinput.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "contract.h"
#include "vtbl_slots.h"

using Microsoft::WRL::ComPtr;
namespace contract = ets2dlss::contract;

namespace {

constexpr float kClear[4] = {0.1f, 0.2f, 0.3f, 1.0f};
constexpr int kClearBytes[3] = {26, 51, 77};  // kClear as UNORM8, give or take rounding
// In the pixel shader's slot 0: the capture must dump these for the full-screen draw.
constexpr float kConstants[4] = {1.5f, -0.25f, 42.0f, 7.0f};
constexpr char kConstantsText[] = "1.5 -0.25 42 7";

using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, void*);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
GetDeviceStateFn g_realGetDeviceState = nullptr;
GetDeviceDataFn g_realGetDeviceData = nullptr;

// Stand-ins for an overlay's DirectInput methods: they pass every call on.
HRESULT STDMETHODCALLTYPE OverlayGetDeviceState(IDirectInputDevice8W* self, DWORD size, void* data) {
  return g_realGetDeviceState(self, size, data);
}
HRESULT STDMETHODCALLTYPE OverlayGetDeviceData(IDirectInputDevice8W* self, DWORD size, DIDEVICEOBJECTDATA* events,
                                               DWORD* count, DWORD flags) {
  return g_realGetDeviceData(self, size, events, count, flags);
}

// Points a vtable slot at a function and returns what it held.
void* SwapSlot(void* object, unsigned slot, void* function) {
  void** entry = *static_cast<void***>(object) + slot;
  DWORD protect = 0;
  VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &protect);
  void* previous = *entry;
  *entry = function;
  VirtualProtect(entry, sizeof(void*), protect, &protect);
  return previous;
}

// A full-screen triangle in the clear colour: the frame has a draw to capture, and the menu checks still find the clear
// colour wherever the menu is not.
constexpr char kShaderSource[] = R"(
float4 vs_main(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps_main() : SV_Target { return float4(0.1, 0.2, 0.3, 1); }
)";

int Fail(const char* what, HRESULT hr = S_OK) {
  std::fprintf(stderr, "FAIL: %s (hr=0x%08lX)\n", what, static_cast<unsigned long>(hr));
  return 1;
}

std::filesystem::path ExeDir() {
  std::wstring buffer(32768, L'\0');
  buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
  return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path DataDir() { return ExeDir() / contract::kDataDirName; }

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::stringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

std::string ReadLog() { return ReadFile(DataDir() / contract::kLogFileName); }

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
  ComPtr<ID3D11VertexShader> vertexShader;
  ComPtr<ID3D11PixelShader> pixelShader;
  ComPtr<ID3D11Buffer> constants;

  HRESULT Frame() {
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> view;
    HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(backBuffer.Get(), nullptr, &view);
    if (FAILED(hr)) return hr;
    context->ClearRenderTargetView(view.Get(), kClear);
    if (pixelShader) {
      D3D11_TEXTURE2D_DESC desc{};
      backBuffer->GetDesc(&desc);
      const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.0f, 1.0f};
      context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
      context->RSSetViewports(1, &viewport);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(vertexShader.Get(), nullptr, 0);
      context->PSSetShader(pixelShader.Get(), nullptr, 0);
      context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
      context->Draw(3, 0);
      context->OMSetRenderTargets(0, nullptr, nullptr);
    }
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

HRESULT Compile(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
  ComPtr<ID3DBlob> errors;
  const HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "fake_game", nullptr, nullptr, entry, target, 0,
                                0, &blob, &errors);
  if (FAILED(hr) && errors) std::fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
  return hr;
}

// The name the proxy gives a shader: the first 8 bytes of the checksum that follows "DXBC".
std::string Fingerprint(ID3DBlob* blob) {
  std::uint64_t hash = 0;
  std::memcpy(&hash, static_cast<const std::byte*>(blob->GetBufferPointer()) + 4, sizeof(hash));
  return std::format("{:016x}", hash);
}

HRESULT CreatePipeline(Game& game, std::string& pixelShaderName) {
  ComPtr<ID3DBlob> vertexCode;
  ComPtr<ID3DBlob> pixelCode;
  HRESULT hr = Compile("vs_main", "vs_5_0", vertexCode);
  if (SUCCEEDED(hr)) hr = Compile("ps_main", "ps_5_0", pixelCode);
  if (SUCCEEDED(hr)) {
    hr = game.device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr,
                                         &game.vertexShader);
  }
  if (SUCCEEDED(hr)) {
    hr = game.device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr,
                                        &game.pixelShader);
  }
  if (FAILED(hr)) return hr;
  pixelShaderName = Fingerprint(pixelCode.Get());
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = sizeof(kConstants);
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  const D3D11_SUBRESOURCE_DATA data{kConstants, 0, 0};
  return game.device->CreateBuffer(&desc, &data, &game.constants);
}

// Polls the proxy's log until every marker is in it, presenting a frame each time round if given a game. On timeout,
// prints what is missing and the log.
bool WaitForLog(std::span<const std::string> markers, Game* game) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  for (;;) {
    if (game != nullptr) {
      if (const HRESULT hr = game->Frame(); FAILED(hr)) {
        Fail("Present after the proxy loaded", hr);
        return false;
      }
    }
    const std::string log = ReadLog();
    bool complete = true;
    for (const std::string& marker : markers) complete = complete && log.find(marker) != std::string::npos;
    if (complete) return true;
    if (std::chrono::steady_clock::now() > deadline) {
      for (const std::string& marker : markers) {
        if (log.find(marker) == std::string::npos) std::fprintf(stderr, "FAIL: log lacks '%s'\n", marker.c_str());
      }
      std::printf("--- log ---\n%s\n", log.c_str());
      return false;
    }
    Sleep(10);
  }
}

// With the menu open the game's input is held back: DirectInput reads, through the methods put back after the proxy
// hooked, and key presses in window messages; a key release still gets through.
int CheckInputHeldBack(HWND window, IDirectInputDevice8W* keyboard) {
  int failures = 0;
  std::array<BYTE, 256> keys{};
  keyboard->GetDeviceState(static_cast<DWORD>(keys.size()), keys.data());  // not acquired, so it fails, but is seen
  const std::string read = std::string(contract::kInputRead) + ": keyboard via GetDeviceState";
  if (!WaitForLog(std::span<const std::string>(&read, 1), nullptr)) failures += Fail("a DirectInput read bypassed the hook");
  MSG msg{};
  PostMessageW(window, WM_KEYDOWN, 'W', 0x00110001);
  if (!PeekMessageW(&msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) || msg.message != WM_NULL) {
    failures += Fail("WM_KEYDOWN reached the window with the menu open");
  }
  PostMessageW(window, WM_KEYUP, 'W', static_cast<LPARAM>(0xC0110001));
  if (!PeekMessageW(&msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE) || msg.message != WM_KEYUP) {
    failures += Fail("WM_KEYUP held back with the menu open");
  }
  return failures;
}

int CheckCapture(const std::string& pixelShader) {
  std::filesystem::path path;
  std::error_code ignored;
  for (const auto& entry : std::filesystem::directory_iterator(DataDir() / contract::kCapturesDirName, ignored)) {
    path = entry.path();
  }
  if (path.empty()) return Fail("no capture file");
  const std::string capture = ReadFile(path);
  std::printf("--- capture ---\n%s\n", capture.c_str());
  int failures = 0;
  const std::string expected[] = {"Draw(3,0) ", "ps=" + pixelShader, kConstantsText, pixelShader + ".ps asm"};
  for (const std::string& text : expected) {
    if (capture.find(text) == std::string::npos) {
      std::fprintf(stderr, "FAIL: capture lacks '%s'\n", text.c_str());
      ++failures;
    }
  }
  const std::string listing = ReadFile(DataDir() / contract::kShadersDirName / (pixelShader + ".ps.asm"));
  if (listing.find("ps_5_0") == std::string::npos) failures += Fail("no ps_5_0 disassembly of the captured shader");
  return failures;
}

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

  // A clean data directory, so nothing from an earlier run satisfies the checks, with shader dumping switched on.
  std::error_code ignored;
  std::filesystem::remove_all(DataDir(), ignored);
  std::filesystem::create_directories(DataDir(), ignored);
  WritePrivateProfileStringW(contract::kSettingsSection, contract::kDumpShadersKey, L"1",
                             (DataDir() / contract::kSettingsFileName).c_str());
  SetEnvironmentVariableW(contract::kOpenMenuEnv, L"1");
  SetEnvironmentVariableW(contract::kCaptureEnv, L"1");

  // DirectInput as the proxy forwards to it, loaded first, with its device methods pointed at an overlay's.
  const HMODULE system = LoadLibraryW(L"\\\\.\\GLOBALROOT\\SystemRoot\\System32\\dinput8.dll");
  const auto systemCreate = reinterpret_cast<CreateFn>(system != nullptr ? GetProcAddress(system, "DirectInput8Create") : nullptr);
  ComPtr<IDirectInput8W> earlyInput;
  ComPtr<IDirectInputDevice8W> earlyKeyboard;
  if (systemCreate == nullptr ||
      FAILED(hr = systemCreate(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &earlyInput, nullptr)) ||
      FAILED(hr = earlyInput->CreateDevice(GUID_SysKeyboard, &earlyKeyboard, nullptr))) {
    return Fail("DirectInput keyboard before the proxy", hr);
  }
  g_realGetDeviceState = reinterpret_cast<GetDeviceStateFn>(
      SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceState, reinterpret_cast<void*>(&OverlayGetDeviceState)));
  g_realGetDeviceData = reinterpret_cast<GetDeviceDataFn>(
      SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceData, reinterpret_cast<void*>(&OverlayGetDeviceData)));

  // By path: by name, the loader would hand back the DirectInput already loaded.
  HMODULE proxy = LoadLibraryW((ExeDir() / L"dinput8.dll").c_str());
  if (proxy == nullptr) return Fail("LoadLibraryW(dinput8.dll)", HRESULT_FROM_WIN32(GetLastError()));
  wchar_t proxyPath[MAX_PATH]{};
  GetModuleFileNameW(proxy, proxyPath, MAX_PATH);
  if (!std::filesystem::equivalent(proxyPath, ExeDir() / L"dinput8.dll", ignored)) {
    return Fail("dinput8.dll did not come from the exe folder");
  }

  const auto create = reinterpret_cast<CreateFn>(GetProcAddress(proxy, "DirectInput8Create"));
  ComPtr<IDirectInput8W> input;
  ComPtr<IDirectInputDevice8W> keyboard;
  if (create == nullptr) return Fail("the proxy does not export DirectInput8Create");
  if (FAILED(hr = create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, &input, nullptr)) ||
      FAILED(hr = input->CreateDevice(GUID_SysKeyboard, &keyboard, nullptr))) {
    return Fail("DirectInput keyboard through the proxy", hr);
  }
  HMODULE owner = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(create), &owner);
  if (owner != proxy) return Fail("DirectInput8Create is forwarded, so the proxy never sees the game's devices");

  // The proxy hooks from its own thread. Shaders made once its hooks are in must be seen, though the device is older.
  const std::string hooks[] = {
      std::string(contract::kHooked) + " IDXGISwapChain::Present ",
      std::string(contract::kHooked) + " ID3D11Device::CreatePixelShader ",
      std::string(contract::kHooked) + " ID3D11DeviceContext::Draw ",
      std::string(contract::kGameDevice) + ": keyboard (W)",
      std::string(contract::kHooked) + " IDirectInput8W::CreateDevice ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceState ",
      std::string(contract::kHooked) + " IDirectInputDevice8W::GetDeviceData ",
      std::string(contract::kHooked) + " GetMessageW ",
      std::string(contract::kHooked) + " PeekMessageW ",
      std::string(contract::kSlotRedirected) + " ",
  };
  if (!WaitForLog(hooks, nullptr)) return 1;
  // The overlay puts DirectInput's methods back: from here on reads go straight to DirectInput's own code.
  SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceState, reinterpret_cast<void*>(g_realGetDeviceState));
  SwapSlot(earlyKeyboard.Get(), kSlotDeviceGetDeviceData, reinterpret_cast<void*>(g_realGetDeviceData));
  std::string pixelShader;
  if (FAILED(hr = CreatePipeline(game, pixelShader))) return Fail("shaders and constants for the full-screen draw", hr);

  const std::string milestones[] = {
      contract::kFirstPresent,
      contract::kNgxInit,
      contract::kOverlayDrawn,
      // The default key, named as the footer shows it ("Num 0" once, from a scan code without its extended bit).
      std::string(contract::kMenuKey) + " Insert (45)",
      contract::kCaptureWritten,
  };
  if (!WaitForLog(milestones, &game)) return 1;

  int failures = CheckCapture(pixelShader);
  failures += CheckInputHeldBack(window, keyboard.Get());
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
