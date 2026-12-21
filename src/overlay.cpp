#include "overlay.h"

#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <backends/imgui_impl_dx11.h>
#include <imgui.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <utility>

#include "capture.h"
#include "context_lock.h"
#include "contract.h"
#include "dlss.h"
#include "ngx.h"
#include "runtime.h"
#include "settings.h"

namespace ets2dlss::overlay {
namespace {

using Microsoft::WRL::ComPtr;

// Input is polled with GetAsyncKeyState once per frame: it works whatever API the game reads input with, and while the
// menu is closed the whole cost is one call for the menu key.
struct NavKey {
  int vk;
  ImGuiKey key;
};
constexpr std::array kNavKeys{
    NavKey{VK_UP, ImGuiKey_UpArrow},       NavKey{VK_DOWN, ImGuiKey_DownArrow}, NavKey{VK_LEFT, ImGuiKey_LeftArrow},
    NavKey{VK_RIGHT, ImGuiKey_RightArrow}, NavKey{VK_SPACE, ImGuiKey_Space},    NavKey{VK_RETURN, ImGuiKey_Enter},
    NavKey{VK_ESCAPE, ImGuiKey_Escape},    NavKey{VK_TAB, ImGuiKey_Tab},        NavKey{VK_SHIFT, ImGuiMod_Shift},
};
constexpr std::array kMouseButtons{VK_LBUTTON, VK_RBUTTON};

constexpr std::array<const char*, 5> kModeNames{"DLAA（原生分辨率）", "质量", "平衡", "性能", "超级性能"};
static_assert(kModeNames.size() == static_cast<std::size_t>(std::to_underlying(DlssMode::Count)));

// Render thread only. Leaked on purpose: no COM Release() from static destructors while the process exits.
struct State {
  IDXGISwapChain* swapChain = nullptr;  // the one last attached to; not owned
  HWND window = nullptr;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Multithread> multithread;  // the context's, queried once per device
  bool settingsLoaded = false;
  Settings settings;
  std::string menuKeyName;
  bool openRequested = false;  // kOpenMenuEnv
  bool backendReady = false;   // ImGui DX11 backend made on device
  float scale = 1.0f;
  bool menuKeyWasDown = false;
  bool focused = false;
  std::array<bool, kNavKeys.size()> navDown{};
  std::array<bool, kMouseButtons.size()> buttonsDown{};
  ImVec2 cursor{};               // in back buffer pixels
  bool cursorFromMouse = false;  // the DirectInput mouse has moved since the menu opened
  LONGLONG lastFrame = 0;
  double frameMs = 0.0;
  bool drawnLogged = false;
  bool targetWarned = false;
};
State& g = *new State();

std::atomic<bool> g_open{false};
// From closing the menu until its key is released: the game must not see that press either.
std::atomic<bool> g_holdInput{false};
// The DirectInput mouse, from whichever thread the game reads it on: motion summed until the next frame takes it, and per
// button bit whether it is down and whether it went down since the last frame, so a click shorter than a frame counts.
std::atomic<long> g_mouseDx{0};
std::atomic<long> g_mouseDy{0};
std::atomic<unsigned> g_mouseHeld{0};
std::atomic<unsigned> g_mousePressed{0};

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// MAPVK_VK_TO_VSC_EX hands the navigation keys their number-pad scan codes without the E0 prefix: Insert comes back as
// 0x52, which GetKeyNameText calls "Num 0". Those keys get the extended bit here.
bool IsExtended(int vk, UINT scan) {
  switch (vk) {
    case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
    case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
    case VK_INSERT: case VK_DELETE: case VK_NUMLOCK:
      return true;
    default:
      return (scan & 0xFF00) != 0;
  }
}

std::string KeyName(int vk) {
  const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC_EX);
  LONG lParam = static_cast<LONG>((scan & 0xFF) << 16);
  if (IsExtended(vk, scan)) lParam |= 1 << 24;
  std::array<wchar_t, 64> name{};
  const int length = GetKeyNameTextW(lParam, name.data(), static_cast<int>(name.size()));
  return length > 0 ? Utf8({name.data(), static_cast<std::size_t>(length)}) : std::format("VK {}", vk);
}

// Microsoft YaHei, mapped read-only rather than read into memory: ImGui 1.92 bakes only the glyphs the menu draws, and the
// file's pages stay shared with every other process that uses the font.
void AddMenuFont(ImGuiIO& io, float pixels) {
  wchar_t windows[MAX_PATH]{};
  const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
  const std::wstring path = std::wstring(windows, length) + L"\\Fonts\\msyh.ttc";
  const HANDLE file =
      CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER size{};
    const HANDLE mapping = GetFileSizeEx(file, &size) ? CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    CloseHandle(file);
    void* view = mapping != nullptr ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (mapping != nullptr) CloseHandle(mapping);  // the view keeps the section alive
    if (view != nullptr) {
      ImFontConfig config;
      config.FontDataOwnedByAtlas = false;  // the view lives as long as the process
      if (io.Fonts->AddFontFromMemoryTTF(view, static_cast<int>(size.QuadPart), pixels, &config) != nullptr) return;
      UnmapViewOfFile(view);
    }
  }
  spdlog::warn("menu: msyh.ttc unavailable, Chinese text will not render");
  ImFontConfig config;
  config.SizePixels = pixels;
  io.Fonts->AddFontDefault(&config);
}

// Binds to the swapchain being presented: the first one, or a new one after the game recreated it.
bool Attach(IDXGISwapChain* swapChain) {
  if (swapChain == g.swapChain) return g.device != nullptr;
  g.swapChain = swapChain;
  DXGI_SWAP_CHAIN_DESC desc{};
  ComPtr<ID3D11Device> device;
  if (FAILED(swapChain->GetDesc(&desc)) || FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device)))) {
    g.device.Reset();
    g.context.Reset();
    g.multithread.Reset();
    return false;
  }
  g.window = desc.OutputWindow;
  if (device != g.device) {
    if (g.backendReady) ImGui_ImplDX11_Shutdown();
    g.backendReady = false;
    g.device = std::move(device);
    g.context.Reset();
    g.device->GetImmediateContext(&g.context);
    g.multithread = MultithreadOf(g.context.Get());
  }
  if (!g.settingsLoaded) {
    g.settingsLoaded = true;
    g.settings = LoadSettings();
    dlss::Apply(g.settings);
    g.menuKeyName = KeyName(g.settings.menuKey);
    wchar_t flag[2]{};
    g.openRequested = GetEnvironmentVariableW(contract::kOpenMenuEnv, flag, 2) == 1 && flag[0] == L'1';
    spdlog::info("{} {} ({}); settings: enabled {} mode {} preset {}", contract::kMenuKey, g.menuKeyName,
                 g.settings.menuKey, g.settings.enabled, std::to_underlying(g.settings.mode), g.settings.preset);
  }
  return true;
}

// Context, font and backend wait for the first open: a menu nobody opens costs no memory and loads no d3dcompiler.
bool InitImGui(IDXGISwapChain* swapChain) {
  if (ImGui::GetCurrentContext() == nullptr) {
    DXGI_SWAP_CHAIN_DESC desc{};
    swapChain->GetDesc(&desc);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // settings live in ets2dlss.ini; the window has a fixed place
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    io.MouseDrawCursor = true;  // the game hides the system cursor while driving
    g.scale = std::max(1.0f, static_cast<float>(desc.BufferDesc.Height) / 1080.0f);
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(g.scale);
    AddMenuFont(io, std::round(18.0f * g.scale));
  }
  if (!g.backendReady) {
    g.backendReady = ImGui_ImplDX11_Init(g.device.Get(), g.context.Get());
    if (!g.backendReady) spdlog::error("menu: ImGui DX11 backend init failed");
  }
  return g.backendReady;
}

void SetOpen(bool open, IDXGISwapChain* swapChain) {
  if (open == g_open.load(std::memory_order_relaxed)) return;
  if (open) {
    if (!InitImGui(swapChain)) return;
    g.lastFrame = 0;
    g.cursorFromMouse = false;
    g_mouseDx = 0;
    g_mouseDy = 0;
    g_mouseHeld = 0;
    g_mousePressed = 0;
  } else {
    // ImGui gets a release for everything it saw pressed, so nothing is stuck down when the menu reopens.
    ImGuiIO& io = ImGui::GetIO();
    for (std::size_t i = 0; i < kNavKeys.size(); ++i) {
      if (g.navDown[i]) io.AddKeyEvent(kNavKeys[i].key, false);
    }
    for (std::size_t i = 0; i < kMouseButtons.size(); ++i) {
      if (g.buttonsDown[i]) io.AddMouseButtonEvent(static_cast<int>(i), false);
    }
    g.navDown = {};
    g.buttonsDown = {};
    g_holdInput = true;
  }
  g_open = open;
  spdlog::info("menu {}", open ? "opened" : "closed");
}

void FeedInput(ImGuiIO& io) {
  const bool focused = GetForegroundWindow() == g.window;
  if (focused != g.focused) {
    g.focused = focused;
    io.AddFocusEvent(focused);
  }
  if (!focused) return;
  // ETS2 reads the mouse through DirectInput and puts the system cursor back in the middle of the window every frame, so
  // once the DirectInput mouse moves, the menu's cursor follows it alone. Until then, or in a game that leaves the cursor
  // alone, it follows the system cursor.
  const long dx = g_mouseDx.exchange(0, std::memory_order_relaxed);
  const long dy = g_mouseDy.exchange(0, std::memory_order_relaxed);
  POINT system{};
  RECT client{};
  if (GetCursorPos(&system) && ScreenToClient(g.window, &system) && GetClientRect(g.window, &client) && client.right > 0 &&
      client.bottom > 0) {
    // The back buffer need not match the client area (DPI scaling, a fullscreen mode): map between the two.
    const float sx = io.DisplaySize.x / static_cast<float>(client.right);
    const float sy = io.DisplaySize.y / static_cast<float>(client.bottom);
    if (!g.cursorFromMouse) g.cursor = ImVec2(static_cast<float>(system.x) * sx, static_cast<float>(system.y) * sy);
    if (dx != 0 || dy != 0) {
      g.cursorFromMouse = true;
      g.cursor = ImVec2(std::clamp(g.cursor.x + static_cast<float>(dx) * sx, 0.0f, io.DisplaySize.x - 1.0f),
                        std::clamp(g.cursor.y + static_cast<float>(dy) * sy, 0.0f, io.DisplaySize.y - 1.0f));
    }
    io.AddMousePosEvent(g.cursor.x, g.cursor.y);
  }
  const unsigned mouse = g_mouseHeld.load(std::memory_order_relaxed) | g_mousePressed.exchange(0, std::memory_order_relaxed);
  for (std::size_t i = 0; i < kMouseButtons.size(); ++i) {
    const bool down = KeyDown(kMouseButtons[i]) || ((mouse >> i) & 1u) != 0;
    if (down != g.buttonsDown[i]) {
      g.buttonsDown[i] = down;
      io.AddMouseButtonEvent(static_cast<int>(i), down);
    }
  }
  for (std::size_t i = 0; i < kNavKeys.size(); ++i) {
    const bool down = KeyDown(kNavKeys[i].vk);
    if (down != g.navDown[i]) {
      g.navDown[i] = down;
      io.AddKeyEvent(kNavKeys[i].key, down);
    }
  }
}

const char* PresetName(int value) {
  const auto* const preset = std::ranges::find(kPresets, value, &Preset::value);
  return preset != std::ranges::end(kPresets) ? preset->name : kPresets[0].name;
}

void DrawMenu(const DXGI_SWAP_CHAIN_DESC& desc) {
  ImGui::SetNextWindowPos(ImVec2(24.0f * g.scale, 24.0f * g.scale));
  ImGui::SetNextWindowBgAlpha(0.92f);
  // A click outside every window leaves none focused, and keyboard navigation goes with it: the menu takes focus back.
  if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow)) ImGui::SetNextWindowFocus();
  constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_NoSavedSettings;
  if (ImGui::Begin("ETS2 DLSS " ETS2DLSS_VERSION, nullptr, kFlags)) {
    const ngx::Status& status = ngx::GetStatus();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);

    ImGui::SeparatorText("状态");
    ImGui::Text("显卡：%s", status.adapter.c_str());
    ImGui::Text("DLSS 超分辨率：%s", status.available ? "可用" : status.detail.c_str());
    ImGui::Text("nvngx_dlss.dll：%s", status.dllVersion.c_str());
    const ngx::Size output{desc.BufferDesc.Width, desc.BufferDesc.Height};
    if (const std::optional<ngx::Size> taa = dlss::RenderSize()) {
      ImGui::Text("输出 %u×%u → 渲染 %u×%u（游戏 TAA 分辨率）", output.width, output.height, taa->width, taa->height);
    } else if (const ngx::Size render = ngx::OptimalRenderSize(output, g.settings.mode); render.width != 0) {
      ImGui::Text("输出 %u×%u → 渲染 %u×%u", output.width, output.height, render.width, render.height);
    } else {
      ImGui::Text("输出 %u×%u", output.width, output.height);
    }
    if (const std::optional<dlss::RenderScale> scaling = dlss::GameScaling()) {
      ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                         "注意：游戏缩放不是 100%%（场景 %u×%u，输出 %u×%u）。DLAA 按场景尺寸运行后再由游戏缩放；要原生 1:1 "
                         "请把游戏图形设置里的缩放设为 100%%。",
                         scaling->render.width, scaling->render.height, scaling->output.width, scaling->output.height);
    }
    ImGui::Text("帧时间：%.2f ms（%.0f FPS）", g.frameMs, g.frameMs > 0.0 ? 1000.0 / g.frameMs : 0.0);
    ImGui::Text("接管游戏 TAA：%s", dlss::StatusText().c_str());

    ImGui::SeparatorText("设置");
    bool changed = ImGui::Checkbox("启用 DLSS", &g.settings.enabled);
    int mode = std::to_underlying(g.settings.mode);
    if (ImGui::Combo("模式", &mode, kModeNames.data(), static_cast<int>(kModeNames.size()))) {
      g.settings.mode = static_cast<DlssMode>(mode);
      changed = true;
    }
    ImGui::TextDisabled("超分模式还没接入：DLSS 目前按游戏 TAA 的分辨率做 DLAA，这里选的模式还不起作用。");
    if (ImGui::BeginCombo("预设", PresetName(g.settings.preset))) {
      for (const Preset& preset : kPresets) {
        if (ImGui::Selectable(preset.name, preset.value == g.settings.preset)) {
          g.settings.preset = preset.value;
          changed = true;
        }
      }
      ImGui::EndCombo();
    }

    ImGui::SeparatorText("插帧");
    ImGui::TextUnformatted(
        "DLSS 帧生成只支持 DX12，ETS2 目前是 DX11。需要插帧请在 NVIDIA App 里给 eurotrucks2.exe 打开 Smooth Motion"
        "（驱动级，RTX 40/50）。");

    ImGui::SeparatorText("开发者");
    if (ImGui::Checkbox("导出着色器字节码（下次启动生效）", &g.settings.dumpShaders)) changed = true;
    if (ImGui::Checkbox("反转抖动方向（画面发糊、细线闪烁时对比用）", &g.settings.invertJitter)) changed = true;
    if (ImGui::Button("抓取下一帧")) capture::Request();
    if (!capture::LastFile().empty()) {
      ImGui::SameLine();
      ImGui::TextDisabled("已写入 ets2dlss\\captures\\%s", capture::LastFile().c_str());
    }

    ImGui::Separator();
    ImGui::TextDisabled("%s 开关菜单 · 方向键移动 · 空格确认 · 改动立即保存", g.menuKeyName.c_str());
    ImGui::PopTextWrapPos();
    if (changed) {
      SaveSettings(g.settings);
      dlss::Apply(g.settings);
    }
  }
  ImGui::End();
}

DXGI_FORMAT ViewFormat(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return format;
  }
}

void Render(IDXGISwapChain* swapChain) {
  DXGI_SWAP_CHAIN_DESC desc{};
  if (FAILED(swapChain->GetDesc(&desc))) return;
  // Atomic against the game's render thread: the backend saves the pipeline, draws and puts it back.
  const ContextLock lock(g.multithread.Get());
  // A fresh view every frame, gone before Present returns: a view kept across frames would hold the back buffer and make
  // the game's ResizeBuffers fail.
  ComPtr<ID3D11Texture2D> backBuffer;
  ComPtr<ID3D11RenderTargetView> target;
  D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
  viewDesc.Format = ViewFormat(desc.BufferDesc.Format);
  viewDesc.ViewDimension = desc.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
  if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) ||
      FAILED(g.device->CreateRenderTargetView(backBuffer.Get(), &viewDesc, &target))) {
    if (!g.targetWarned) {
      g.targetWarned = true;
      spdlog::warn("menu: no render target view on the back buffer (format {})", static_cast<int>(desc.BufferDesc.Format));
    }
    return;
  }

  static const LONGLONG frequency = [] {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
  }();
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  const double ms = g.lastFrame != 0 ? 1000.0 * static_cast<double>(now.QuadPart - g.lastFrame) / static_cast<double>(frequency) : 0.0;
  g.lastFrame = now.QuadPart;
  g.frameMs = g.frameMs == 0.0 ? ms : g.frameMs * 0.95 + ms * 0.05;

  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(static_cast<float>(desc.BufferDesc.Width), static_cast<float>(desc.BufferDesc.Height));
  io.DeltaTime = ms > 0.0 ? static_cast<float>(ms / 1000.0) : 1.0f / 60.0f;
  FeedInput(io);
  ImGui_ImplDX11_NewFrame();
  ImGui::NewFrame();
  DrawMenu(desc);
  ImGui::Render();

  // The backend saves and restores the rest of the pipeline itself; the render targets are ours to put back.
  std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> gameTargets{};
  ComPtr<ID3D11DepthStencilView> gameDepth;
  g.context->OMGetRenderTargets(static_cast<UINT>(gameTargets.size()), gameTargets.data(), &gameDepth);
  g.context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
  g.context->OMSetRenderTargets(static_cast<UINT>(gameTargets.size()), gameTargets.data(), gameDepth.Get());
  for (ID3D11RenderTargetView* const view : gameTargets) {
    if (view != nullptr) view->Release();
  }

  if (!g.drawnLogged) {
    g.drawnLogged = true;
    spdlog::info("{}: {}x{} format {}", contract::kOverlayDrawn, desc.BufferDesc.Width, desc.BufferDesc.Height,
                 static_cast<int>(desc.BufferDesc.Format));
  }
}

}  // namespace

void OnPresent(IDXGISwapChain* swapChain) {
  if (!Attach(swapChain)) return;
  const bool menuKeyDown = KeyDown(g.settings.menuKey);
  if (menuKeyDown && !g.menuKeyWasDown && GetForegroundWindow() == g.window) {
    SetOpen(!g_open.load(std::memory_order_relaxed), swapChain);
  }
  g.menuKeyWasDown = menuKeyDown;
  if (g.openRequested) {
    g.openRequested = false;
    SetOpen(true, swapChain);
  }
  if (!menuKeyDown && g_holdInput.load(std::memory_order_relaxed)) g_holdInput = false;
  if (g_open.load(std::memory_order_relaxed)) Render(swapChain);
}

bool CapturingInput() { return g_open.load(std::memory_order_relaxed) || g_holdInput.load(std::memory_order_relaxed); }

void AddMouseMotion(long dx, long dy) {
  if (dx != 0) g_mouseDx.fetch_add(dx, std::memory_order_relaxed);
  if (dy != 0) g_mouseDy.fetch_add(dy, std::memory_order_relaxed);
}

void SetMouseButton(unsigned button, bool down) {
  if (button >= kMouseButtons.size()) return;
  const unsigned bit = 1u << button;
  if (down) {
    g_mouseHeld.fetch_or(bit, std::memory_order_relaxed);
    g_mousePressed.fetch_or(bit, std::memory_order_relaxed);
  } else {
    g_mouseHeld.fetch_and(~bit, std::memory_order_relaxed);
  }
}

}  // namespace ets2dlss::overlay
