# ETS2-dlss

给 Euro Truck Simulator 2 / American Truck Simulator（DX11）注入 NVIDIA DLSS 超分辨率（DLSS-SR / DLAA）。
只用 NVIDIA 官方 [DLSS SDK](https://github.com/NVIDIA/DLSS)，不含任何其他 mod 的代码或着色器。

> **状态：P0 骨架。** 已能挂进游戏进程，拿到 D3D11 设备和交换链，初始化 NGX 并探测 DLSS 是否可用。还没有替换任何渲染。

## 工作原理

```
eurotrucks2.exe / amtrucks.exe
 │ 启动时按导入表加载 dinput8.dll（游戏目录里的这个是本项目）
 ▼
dinput8.dll（本项目）
 ├─ 导出：6 个全部转发到 System32\dinput8.dll（perfect-dll-proxy 生成，无桩代码）
 ├─ DllMain：MinHook 挂 d3d11!D3D11CreateDevice / D3D11CreateDeviceAndSwapChain
 ├─ 设备创建后：挂 IDXGIFactory::CreateSwapChain / IDXGIFactory2::CreateSwapChainForHwnd
 ├─ 交换链创建后：挂 IDXGISwapChain::Present / Present1 / ResizeBuffers
 └─ 首次 Present：NGX 初始化（ProjectID + CUSTOM 引擎）→ 日志记录 DLSS-SR 是否可用
```

## 设计决定

1. **抖动和运动矢量先用游戏自己的。** 游戏从 1.50 起自带 TAA，引擎已经在做抖动和重投影。
   DLSS 只接替 TAA resolve 那一个 pass，不另造一套抖动。
2. **运动矢量的缺口靠 DXBC 双求值补（P4）。** 驾驶室、拖车和车流的运动跟相机不同，
   做法是给场景 VS 打补丁，用上一帧常量再算一次位置，得到逐顶点的精确运动。
3. **插帧不做。** RTX 40/50 用驱动级的 NVIDIA Smooth Motion，它支持 DX11。
4. **不造轮子，依赖一律用最新：**

   | 用途 | 组件 | 版本 |
   |---|---|---|
   | 钩子 | MinHook | xrepo 最新版 |
   | 日志 | spdlog | xrepo 最新版 |
   | NGX | DLSS SDK | xrepo 最新版 |
   | 构建 | xmake + `windows-latest` 上的 MSVC | 最新 |

   所有依赖都不锁版本，每次构建都用最新的。实际版本见 CI 日志中 xmake 安装包的那几行。

## 构建

只在 GitHub Actions 上编译（[build.yml](.github/workflows/build.yml)），产物在每次运行的 Artifacts 里。打 `v*` tag 会自动发 Release。

构建系统是 [xmake](https://xmake.io)。minhook、spdlog、dlss 都通过 xrepo 获取，不需要手动准备任何 SDK。
CI 会缓存 xmake 本体、已安装的包和编译产物；缓存命中时整个 job 的目标耗时在 1 分钟以内。

本地如果装了 xmake，可以生成 IDE 工程或 compile_commands 来做补全（不用于正式构建）：

```
xmake f -m releasedbg -y
xmake project -k compile_commands
```

## 安装与自检

1. 把 Artifacts 里的 `dinput8.dll` 放进 `<游戏>\bin\win_x64\`。
2. 在同一目录放一份 `nvngx_dlss.dll`，从 DLSS SDK 的 `lib/Windows_x86_64/rel/` 取最新版。本项目不分发这个文件。
3. 用 DX11 启动游戏，不要加 `-rdevice dx12` 或 `-rdevice vk`。
4. 日志在 `bin\win_x64\ets2dlss\ets2dlss.log`。
5. 不要同时装别的 `dinput8.dll` 或 `dxgi.dll` 类 mod，比如 Snowy Moon、JRDevo DLAA。

不开游戏也能自检：把 `fake_game.exe`、`dinput8.dll`、`nvngx_dlss.dll` 放在同一目录，运行 `fake_game.exe --hw`。
日志里出现 `DLSS-SR available=1` 就说明 NGX 在这台机器上能用。

## 路线图

- [x] **P0** 骨架：代理 + 钩子 + NGX 探测，CI 里用 WARP 假游戏跑集成测试
- [ ] **P1** 用 RenderDoc 抓一帧：定位原生 TAA resolve pass，弄清 color、depth、MV 的绑定槽位，以及 jitter 在哪个常量缓冲（需要装好游戏）
- [ ] **P2** 用 DLSS 替换 TAA resolve，先做 DLAA（100% 渲染分辨率）
- [ ] **P3** DLSS 超分：游戏渲染缩放设到 100% 以下，DLSS 输出全分辨率；采样器加 mip bias
- [ ] **P4** DXBC 双求值运动矢量，补齐运动物体
- [ ] **P5** 游戏内菜单和 ini 配置

## 提交规范

所有提交都遵循 [Conventional Commits 1.0.0](https://www.conventionalcommits.org/zh-hans/v1.0.0/)，例如 `feat: ...`、`fix: ...`、`ci: ...`、`build: ...`。
CI 里的 commitlint job 会按 config-conventional 规则检查每个提交。

## 第三方组件

- [MinHook](https://github.com/TsudaKageyu/minhook)：BSD-2-Clause，静态链接
- [spdlog](https://github.com/gabime/spdlog)：MIT，静态链接
- [perfect-dll-proxy](https://github.com/mrexodia/perfect-dll-proxy)：BSL-1.0，生成了 `src/proxy_dinput8.cpp`
- [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS)：NVIDIA RTX SDK License。静态链接 `nvsdk_ngx_s.lib`；`nvngx_dlss.dll` 不随本项目分发

非官方粉丝项目，与 SCS Software、NVIDIA 无关。
