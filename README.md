# ETS2-dlss

[![License: MITNC-1.0](https://img.shields.io/badge/License-MITNC--1.0-red.svg)](https://github.com/the-shop/mitnc/blob/main/LICENSE)

给 Euro Truck Simulator 2 / American Truck Simulator（DX11）注入 NVIDIA DLSS 超分辨率（DLSS-SR / DLAA）。
只用 NVIDIA 官方 [DLSS SDK](https://github.com/NVIDIA/DLSS)，不含任何其他 mod 的代码或着色器。

> **状态：v0.3.0，P2 进行中。** 能挂进游戏进程，初始化 NGX，游戏内按 Insert 打开设置菜单、抓帧分析。
> 用 DLAA 接管游戏 TAA 的代码已经接上，游戏内效果还在实测。

## 工作原理

```
eurotrucks2.exe / amtrucks.exe
 │ 实测：进程启动 0.4 s 后 dinput8.dll 就被加载，早于 D3D 设备（game.log：7.2 s）
 │ （game.log 里 19 s 的 [di8] 只是 DirectInput 初始化，不是 DLL 加载）
 ▼
dinput8.dll（本项目，放在游戏目录）
 ├─ 导出：5 个转发到 System32\dinput8.dll（perfect-dll-proxy 生成）；DirectInput8Create 是我们自己的，
 │         调 System32 的同名函数后，在游戏拿到的对象上挂 IDirectInput8{W,A}::CreateDevice
 │         → 游戏每建一个设备，就在它自己的虚表上挂 IDirectInputDevice8{W,A}::GetDeviceState / GetDeviceData
 ├─ DllMain：只开一个线程（加载器锁下不能建 D3D / DirectInput 对象）
 ├─ 线程：建一个 8×8 的 WARP 探针设备和交换链 → 取虚表 → MinHook 挂：
 │         IDXGISwapChain::Present / Present1
 │         ID3D11Device::Create{Vertex,Pixel,Compute}Shader（记下每个着色器的 DXBC 指纹）
 │         ID3D11DeviceContext::Draw（认 TAA pass）
 │         其余 Draw* / Dispatch* / Copy* / ExecuteCommandList（只在抓帧那一帧启用）
 │         ID3D11DeviceContext::Map（只记 TAA 常量缓冲最后映射到的地址）
 │         所有 D3D11 设备、立即上下文、DXGI 交换链各自共用一份实现，
 │         所以游戏的对象不管早于还是晚于我们创建都能接管
 ├─ 线程：挂 user32 的 GetMessage/PeekMessage{W,A}
 ├─ 首次 Present：NGX 初始化（ProjectID + CUSTOM 引擎），记录 DLSS-SR 是否可用；同一设备只初始化一次
├─ 每次 Present：轮询菜单热键；菜单打开时用 Dear ImGui 画在后台缓冲上
└─ TAA 那个 draw：DLSS（DLAA）替游戏画，输入对不上就照常交给游戏的 TAA，见下文
```

## 设计决定

1. **抖动和运动矢量先用游戏自己的。** 游戏从 1.50 起自带 TAA，引擎已经在做抖动和重投影。
   DLSS 只接替 TAA resolve 那一个 pass，不另造一套抖动。
2. **运动矢量的缺口靠 DXBC 双求值补（P4）。** 驾驶室、拖车和车流的运动跟相机不同，
   做法是给场景 VS 打补丁，用上一帧常量再算一次位置，得到逐顶点的精确运动。
3. **插帧不自己做，用驱动级 Smooth Motion。** 理由：
   - DLSS 帧生成只能通过 Streamline 接入，NVIDIA 官方要求 DX12；ETS2 1.62 的正式渲染器仍是 DX11，DX12 只有非官方的 `-rdevice dx12`。
   - 在 DX11 上做就得自己搭 D3D11→D3D12 桥：共享纹理、D3D12 呈现器、Reflex、无 HUD 的颜色输入，还要全屏准确的运动矢量。
     依赖和风险都翻几倍，而且运动矢量（P4）没做完之前，插出来的帧在驾驶室、后视镜、HUD 上必然撕裂。
   - RTX 40/50 的 NVIDIA Smooth Motion 是驱动级插帧，支持 DX11，零注入：在 NVIDIA App 里给 `eurotrucks2.exe` 打开即可。
   - 等 ETS2 正式上 DX12，Streamline 可以直接挂在游戏自己的 D3D12 设备上，那时再接 DLSS-G（P6）。
4. **菜单按最小占用写：**
   - 菜单关着时，每帧只多一次 `GetAsyncKeyState`；ImGui 上下文、字体、DX11 后端等第一次打开才创建。
   - `d3dcompiler_47.dll` 延迟加载，没开过菜单就不会载入。
   - 中文字体直接内存映射系统的微软雅黑，不复制进进程；ImGui 1.92 的动态图集只烘焙实际画到的字形。
   - 每帧临时创建后台缓冲的 RTV，Present 返回前释放，不会挡住游戏的 ResizeBuffers。
   - 菜单自己的输入用轮询，不子类化窗口。菜单打开时游戏收不到键鼠（ETS2 两条路都读）：
     DirectInput 读到的键盘、鼠标是空闲状态；窗口消息里的按下、字符、鼠标移动换成 WM_NULL。
     松开照常放行，Alt+F4 照常可用；方向盘和手柄不拦。
   - DirectInput 只在游戏自己的对象上挂钩，不自建探针设备：ETS2 用 `LoadLibrary("dinput8.dll")` + `GetProcAddress`
     取 DirectInput8Create，必经我们的导出。实测 Steam 覆盖层给别人建的设备是它自己的包装对象，
     在探针上挂的钩子游戏根本不走。虚表项指到别的模块时，从虚表所属模块的文件里读出原值再挂。
   - 设置用 Win32 自带的 ini API 读写，不引入解析库。
6. **分析渲染流程不靠 RenderDoc，抓帧做进 DLL 里。** 接管 TAA 时，DLL 每次启动都得自己认出 TAA 着色器，
   这一步本来就要在运行时完成，RenderDoc 只是开发时的捷径。所以识别和分析用的是同一套钩子：
   - 着色器的指纹直接取 DXBC 头里自带的 128 位校验和（前 64 位），不额外计算哈希；
   - 常驻的 draw 钩子只有 `Draw`。其余 10 个只在抓帧那一帧启用，平时不在游戏的调用路径上
     （抓到的一帧里有 5,971 次 `DrawIndexed` / `DrawIndexedInstanced`）；
   - 反汇编用系统自带的 `d3dcompiler_47.dll`（菜单本来就延迟加载它），不新增依赖。
5. **不造轮子，依赖一律用最新：**

   | 用途 | 组件 | 版本 |
   |---|---|---|
   | 钩子 | MinHook | xrepo 最新版 |
   | 日志 | spdlog | xrepo 最新版 |
   | 菜单 | Dear ImGui（DX11 后端） | xrepo 最新版 |
   | NGX | DLSS SDK | xrepo 最新版 |
   | 语言 | C++26（MSVC 不认 `-std:c++26` 时 xmake 退到 `-std:c++latest`）、C23 | — |
   | 构建 | xmake + `windows-latest` 上的 MSVC | 最新 |

   所有依赖都不锁版本，每次构建都用最新的。实际版本见 CI 日志中 xmake 安装包的那几行。

## 接管 TAA（P2）

抓帧得出的 ETS2 1.62 抗锯齿链：SMAA → 深度打包（从 G-buffer 的 t12.w 读视图空间 z）→ **TAA resolve** → 后处理 →
缩放到后台缓冲。DLSS 只替换 TAA resolve 这一个 draw：

1. **认出 pass。** 游戏创建像素着色器时比对 DXBC 指纹（TAA `b5bb6baa6b3e199e`，深度打包 `bc2b24341f2a4a6c`）。
   draw 钩子只在 3 个顶点、绑的正好是这两个着色器时才动手。
2. **拿常量。** TAA 的 cb0 是游戏每帧 Map 写入的动态环形缓冲。挂 `Map` 记下最后映射的地址，
   TAA draw 时按绑定偏移读第 8–13 行：抖动（UV）、UV 缩放、渲染尺寸、视图射线。尺寸对不上、抖动超过 1 像素、
   UV 缩放（c10.xy、c11.zw）不是 1，就不接管。记地址的槽位有 8 个，新缓冲按轮转顶掉最早的，槽位不会被占满后卡住。
3. **备输入。** 一个 8×8 计算着色器从视图空间 z 算反向深度，并按 TAA 自己的重投影公式算相机运动矢量
   （不做膨胀，DLSS 自己会做）。视图空间 z 必须是 Texture2D 的 `R16G16B16A16_FLOAT` SRV，否则不接管。
4. **跑 DLSS。** 不切换 `ID3DDeviceContextState`，直接在游戏的立即上下文上做，每一步都只保存、恢复自己动过的东西：
   - 算输入：`ComputeBindingGuard` 只存 CS 着色器、CS 的 t0、u0/u1 和带偏移的 cb0，绑上自己的跑一次，原样放回；
   - 调 NGX：NGX 会绑什么不可知，所以只在这一步用 `StateGuard` 存下完整状态（六个阶段的着色器；各阶段的 SRV、采样器、
     带偏移的常量缓冲；CS 与 PS 的 UAV，11_1 及以上的设备 64 个槽、以下 8 个；RT、DSV、混合、深度模板、光栅、视口、裁剪、
     IA 拓扑与顶点/索引缓冲），调完立刻恢复一次，析构时不再重复；
   - 写回：`PixelBindingGuard` 只存 PS 着色器和 t2，换上写回着色器画完放回。
   游戏拿回的状态与进来时完全一致。ETS2 在渲染线程画、在主线程 Present，所以设备开了多线程保护时，整段工作持有设备锁
   （`ID3D11Multithread`，每个上下文只查询一次接口，每帧只调 `GetMultithreadProtected`），菜单绘制也一样，另一个线程的调用
   插不进来；没开时游戏自己把两个线程隔开，不加锁。帧序号按深度打包 pass 计，不跟 Present 走。

   每帧的固定开销尽量压到常数：同一个上下文直接复用管线，不再每帧 `GetDevice`；颜色输入、目标、常量缓冲、视图深度这几个
   视图/缓冲的描述按指针缓存（持有引用，地址不会被复用），绑定没变就不再 `GetResource`/`QueryInterface`/`GetDesc`；
   常量的六行每帧照读，尺寸和抖动每帧照验。渲染尺寸只在变化时才加锁写给菜单。`Map` 钩子在 TAA 出现前一个槽位都不看，
   之后最多看 8 个；查常量缓冲先看上次命中的槽位。
5. **写回。** TAA 的输出纹理没有 UAV，所以换上一个小像素着色器，沿用游戏这次 draw 的目标、顶点和常量：
   RT0 写 DLSS 的结果，RT1 写同一颜色加 TAA 的历史标志位。关掉 DLSS 时，游戏的 TAA 能直接接着用这份历史。
   DLSS 输出纹理的格式取 TAA 颜色输入 SRV 的格式（纹理是 typeless 时也对得上），尺寸或格式一变就重建；尺寸变了的第一帧让 DLSS 重置历史。

任何一步对不上（尺寸、常量、UV 缩放、视图深度格式、DLSS 不可用），这一帧照常交给游戏自己的 TAA。原因写进日志
（`dlss fallback: …`，每种只写一次），也显示在菜单「接管游戏 TAA」那一行。

游戏重建 D3D 设备时，管线、常量缓冲槽位一并清空，NGX 也在新设备上重新初始化（先释放旧设备上的 feature 和参数，再 Shutdown）。

**游戏的「缩放」设置。** 抓帧核对过（输出 2560×1600，`config.cfg` 里 `r_scale_y "1.25"`、`r_scale_x "1"`，即游戏里的 125%）：
SMAA、深度打包、TAA、后处理都在 2560×2000 的目标上跑，最后一个全屏 pass 把 2560×2000 的结果缩到 2560×1600 的后台缓冲。
投影仍按输出的 16:10（cb0 第 13 行视图射线 0.8404 / 0.5253 = 1.6），只是场景像素不是正方形；抖动、运动矢量、深度都按
渲染目标的像素和 UV 算，所以 DLSS 的输入照样成立。DLAA 跟着场景尺寸走（输入 = 输出 = 2560×2000，就在游戏自己 TAA 的位置），
之后再由游戏缩放。

mod 每帧在 Present 里记下后台缓冲尺寸，和 TAA 的渲染尺寸比对（同一组尺寸连续 3 帧才算数，跳过改分辨率时的过渡帧），
每组尺寸只写一次日志：一致时 `render scale: TAA 2560x1600 matches output`，不一致时
`render scale: TAA 2560x2000, output 2560x1600 — game scaling is not 100%; …`，菜单里也会出现一行黄色提示。
游戏运行中改缩放也会重新比对。想要原生 1:1 的 DLAA，把游戏图形设置里的缩放设为 100%（`r_scale_y "1"`）。
模式里的超分档位要等 P3。

## 游戏内菜单

- **Insert** 开关菜单（ETS2 默认键位里 Insert 没有绑定；Home、End 已被占用）。
- 方向键移动，空格确认，Tab 切换；也可以用鼠标。
  驾驶时 ETS2 每帧把系统光标拉回窗口中央，所以菜单的光标跟随 DirectInput 鼠标的位移，而不是系统光标；
  点到菜单外面，菜单会自己收回焦点，方向键照样能用。
- 显示内容：显卡、DLSS 是否可用（不可用时给出原因，例如需要更新驱动）、`nvngx_dlss.dll` 版本、输出分辨率和渲染分辨率、帧时间。
  渲染分辨率在接管过 TAA 后显示游戏 TAA 的实际分辨率，之前显示 NGX 给当前模式建议的分辨率。两者不一致（游戏缩放不是 100%）
  时下面多一行提示。
- 可以设置：启用 DLSS、模式（DLAA / 质量 / 平衡 / 性能 / 超级性能）、预设（默认 / J / K / L / M）。改动立即写入 ini。
  目前只有 DLAA 生效，超分档位要等 P3。
- 开发者：导出着色器字节码（下次启动生效）、抓取下一帧、反转抖动方向（画面发糊或细线闪烁时用来对比）。
- 设置文件是 `bin\win_x64\ets2dlss\ets2dlss.ini`：

  ```ini
  [ets2dlss]
  Enabled=1
  Mode=0         ; 0 DLAA, 1 质量, 2 平衡, 3 性能, 4 超级性能
  Preset=0       ; 0 默认, 10 J, 11 K, 12 L, 13 M
  MenuKey=45     ; 虚拟键码，十进制。45 = Insert
  DumpShaders=0  ; 1 = 游戏创建着色器时把字节码存到 ets2dlss\shaders，供抓帧反汇编
  InvertJitter=0 ; 1 = 把抖动取反后交给 DLSS，用来核对方向
  ; DlssSkip=resolve  开发用，只能手写：跳过 inputs / ngx / resolve 中的若干步，用来二分定位问题
  ```

## 抓帧

1. 菜单里勾上「导出着色器字节码」，重启游戏（着色器在加载阶段创建，DLL 要从一开始就看到）。
2. 进入驾驶画面，打开菜单，点「抓取下一帧」。
3. 结果在 `bin\win_x64\ets2dlss\`：

   | 文件 | 内容 |
   |---|---|
   | `captures\frame_*.txt` | 一帧内按顺序的每个 Draw / Dispatch / Copy：着色器指纹、视口、RT / DS / SRV / UAV（资源编号和视图格式）、常量缓冲；全屏 pass 和 Dispatch 还会转储常量缓冲里的数值。开头是资源表（尺寸、格式、绑定标志） |
   | `shaders\<指纹>.<vs\|ps\|cs>.dxbc` | 游戏创建的着色器字节码 |
   | `shaders\<指纹>.<vs\|ps\|cs>.asm` | 这一帧用到的着色器的反汇编 |

抓帧只记录游戏自己的工作：从一次 Present 结束到下一次 Present 开始，不包括菜单的绘制。

## 构建

只在 GitHub Actions 上编译（[build.yml](.github/workflows/build.yml)），产物在每次运行的 Artifacts 里。打 `v*` tag 会自动发 Release。

构建系统是 [xmake](https://xmake.io)，语言标准 C++26（`set_languages("clatest", "cxx26")`），`/W4` 无警告。minhook、spdlog、imgui、dlss 都通过 xrepo 获取，不需要手动准备任何 SDK。
CI 会缓存 xmake 本体、已安装的包和编译产物。

本地如果装了 xmake，可以生成 IDE 工程或 compile_commands 来做补全（不用于正式构建）：

```
xmake f -m releasedbg -y
xmake project -k compile_commands
```

## 安装与自检

1. 先移除别的 `dinput8.dll` 或 `dxgi.dll` 类 mod（比如 Snowy Moon、JRDevo DLAA）。
2. 把 Artifacts 里的 `dinput8.dll` 放进 `<游戏>\bin\win_x64\`。
3. 在同一目录放一份 `nvngx_dlss.dll`，从 DLSS SDK 的 `lib/Windows_x86_64/rel/` 取最新版。本项目不分发这个文件。
4. 用 DX11 启动游戏，不要加 `-rdevice dx12` 或 `-rdevice vk`。
5. 日志在 `bin\win_x64\ets2dlss\ets2dlss.log`。

不开游戏也能自检：把 `fake_game.exe`、`dinput8.dll`、`nvngx_dlss.dll` 放在同一目录，运行 `fake_game.exe --hw`。

`fake_game` 按游戏的真实顺序运行：先建设备和交换链并 Present，再在运行时加载 dinput8。然后它检查：

- 钩子是否装上，包括设备早于 DLL 存在时，之后创建的着色器能否被认出；
- 抓帧文件里有没有它的全屏 draw、像素着色器指纹、常量缓冲里的数值，以及该着色器的反汇编；
- 菜单像素是否画在了后台缓冲上；
- 菜单开着时 ResizeBuffers 能否成功；
- 每帧还跑一份 TAA 替身（深度打包 + resolve，常量按偏移绑定在动态缓冲里）：DLL 要认出这两个 pass，
  读出 640×360 和 (0.25, −0.125) 像素的抖动，建好 DLSS 管线。WARP 上 DLSS 不可用，帧留给替身 TAA；
  `--hw` 且旁边有 `nvngx_dlss.dll` 时，日志里要出现 `dlss active`。
- TAA 替身的 draw 之后立刻核对游戏状态是否原样：PS 着色器、t1、带偏移的 cb0、两个 RT 且无 DSV、视口、拓扑。
  任何一项不对都写 `FAIL: state after the TAA draw: …`，测试失败。

日志里出现 `DLSS-SR available=1` 说明 NGX 在这台机器上能用。

## 路线图

- [x] **P0** 骨架：代理 + 钩子 + NGX 探测，CI 里用 WARP 假游戏跑集成测试
- [x] **P5（提前）** 游戏内菜单和 ini 配置；菜单打开时屏蔽 DirectInput 键鼠
- [x] **P1** 抓一帧：TAA resolve 是一个全屏 draw，color 在 t1；视图空间 z 在深度打包 pass 的 t12.w；
  没有运动矢量纹理；抖动在动态常量缓冲 cb0 的第 8 行
- [ ] **P2** 用 DLSS 替换 TAA resolve，先做 DLAA（100% 渲染分辨率）：已接上，CI 替身验证检测、回退和 draw 后的状态复原，游戏内效果实测中
- [ ] **P3** DLSS 超分：游戏渲染缩放设到 100% 以下，DLSS 输出全分辨率；采样器加 mip bias
- [ ] **P4** DXBC 双求值运动矢量，补齐运动物体
- [ ] **P6** 游戏正式支持 DX12 后，经 Streamline 接 DLSS 帧生成

## 提交规范

所有提交都遵循 [Conventional Commits 1.0.0](https://www.conventionalcommits.org/zh-hans/v1.0.0/)，例如 `feat: ...`、`fix: ...`、`ci: ...`、`build: ...`。
CI 里的 commitlint job 会按 config-conventional 规则检查每个提交。

## 第三方组件

- [MinHook](https://github.com/TsudaKageyu/minhook)：BSD-2-Clause，静态链接
- [spdlog](https://github.com/gabime/spdlog)：MIT，静态链接
- [Dear ImGui](https://github.com/ocornut/imgui)：MIT，静态链接
- [perfect-dll-proxy](https://github.com/mrexodia/perfect-dll-proxy)：BSL-1.0，生成了 `src/proxy_dinput8.cpp`
- [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS)：NVIDIA RTX SDK License。静态链接 `nvsdk_ngx_s.lib`；`nvngx_dlss.dll` 不随本项目分发

非官方粉丝项目，与 SCS Software、NVIDIA 无关。

## 许可

[![License: MITNC-1.0](https://img.shields.io/badge/License-MITNC--1.0-red.svg)](https://github.com/the-shop/mitnc/blob/main/LICENSE)

[MIT + NO CLAUDE License (MITNC-1.0)](https://github.com/the-shop/mitnc)，全文见 [LICENSE](LICENSE)。
