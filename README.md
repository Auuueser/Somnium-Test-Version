# Somnium

为《致命公司》（Lethal Company）引入 **AMD FidelityFX FSR 3.1.x 超分辨率**、**FSR 3 帧生成（支持 HUD-Less 防重影）** 以及 **AMD Radeon Anti-Lag 2 低延迟技术** 的 BepInEx 5 + 原生 D3D11On12/DX12 渲染模组。

## 核心特性

- **零反射架构**：采用 `BepInEx.AssemblyPublicizer.MSBuild` 对游戏及 HDRP 程序集（`Assembly-CSharp`、`Unity.RenderPipelines.HighDefinition.Runtime`、`Unity.RenderPipelines.Core.Runtime`）进行编译期公开化，无运行时反射开销。
- **D3D11On12 + DX12 SwapChain 透明桥接**：
  - 《致命公司》成品包仅包含 Direct3D 11 着色器变体（强制 `-force-d3d12` 会缺少 HDRP 计算着色器）。
  - Somnium 通过极薄的 profile 隔离 `d3d11.dll` 引导垫片，在不修改游戏参数的前提下将 Unity 的 D3D11 设备桥接到真实 D3D12 设备与命令队列，同时接管 DXGI SwapChain 接入官方 FSR 3 Frame Generation SwapChain。
  - 启动原版或未安装 Somnium 的 r2modman profile 时，垫片 100% 透明转发至 `System32\d3d11.dll`。
- **FSR 3.1.x 超分辨率（Super Resolution）**：
  - 独立接管局内与终端渲染分辨率（无需依赖 `FixCameraResolution` / `HDLethalCompany`，同时提供 `ExternalModCompatible` 兼容模式向下兼容两者）。
  - 支持 `Off` / `NativeAA (1.0x)` / `Quality (1.5x)` / `Balanced (1.7x)` / `Performance (2.0x)` / `UltraPerformance (3.0x)` / `Custom`。
  - 注入 Halton 亚像素投影抖动、AMD 推荐纹理 Mip Bias、基于 `BeforePreRefraction` 不透明帧的 Auto-Reactive Mask（减少雾气/粒子鬼影）、RCAS 锐化与 HDRP 私有 `UberPost` 色调映射。
- **FSR 3 帧生成（Frame Generation）**：
  - 支持 **HUD-Less 模式**（传入无 HUD 纯世界画布，保护准星、物品栏、扫描标签清晰无重影）。
  - 支持异步计算（Async Compute）、主菜单/加载画面自动旁路、以及 AMD 官方 FG 调试视图。
- **AMD Anti-Lag 2 低延迟**：
  - 集成官方 `AntiLag2-SDK` (`ffx_antilag2_dx12.h`)：在输入采样前执行 `Update(enabled, maxFps)`、Present 前标记 `MarkEndOfFrameRendering()`、FSR 3 FG `presentCallback` 中精确标注 `SetFrameGenFrameType(isInterpolated)`。
  - 非 AMD 显卡自动静默降级，不影响 FSR 3 超分与帧生成。
- **实时热调节与浮窗**：
  - 软依赖 `LethalConfig`，支持中英文自动适配与局内实时开关/调参。
  - 默认按 `F10` 开关左上角实时状态与帧率浮窗。

## 快速构建与部署

```powershell
# 1. 拉取官方 AMD FidelityFX SDK v2.4.0 与 Anti-Lag 2 SDK v2.0.0a（落入 gitignored 的 vendor/）
.\scripts\Fetch-VendorSdks.ps1

# 2. 编译 C++ 原生引擎、d3d11 代理垫片与独立冒烟测试程序
.\scripts\Build-Native.ps1 -Configuration Release

# 3. 编译 C# 核心库、BepInEx 插件并运行单元测试
dotnet build Somnium.sln -c Release
dotnet test tests\Somnium.Core.Tests\Somnium.Core.Tests.csproj -c Release

# 4. 运行独立原生冒烟测试（验证本机 GPU 上的 D3D11On12 + FSR3 SR + FSR3 FG + Anti-Lag 2）
.\artifacts\native\Release\Somnium.NativeSmoke.exe

# 5. 部署到 r2modman test5 测试环境（含 profile 隔离的 d3d11.dll 垫片）
.\scripts\Deploy-Somnium.ps1 -Configuration Release -InstallProxy

# 如需回滚移除游戏目录里的 d3d11.dll 垫片：
.\scripts\Deploy-Somnium.ps1 -UninstallProxy
```
