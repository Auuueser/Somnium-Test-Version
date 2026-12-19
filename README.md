<p align="center"><img src="thunderstore/icon.png" alt="Somnium" width="160" height="160"></p>

<h1 align="center">Somnium</h1>

<p align="center"><strong>为《致命公司》提供 FSR 3/4 超分辨率、原生抗锯齿、帧生成和 AMD Anti-Lag 2 低延迟。</strong></p>

<p align="center">
  <a href="https://github.com/Auuueser/Somnium/releases/tag/v1.0.0"><img alt="版本 1.0.0" src="https://img.shields.io/badge/版本-1.0.0-E35B18?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <a href="https://store.steampowered.com/app/1966720/Lethal_Company/"><img alt="Lethal Company V81" src="https://img.shields.io/badge/游戏-V81-E35B18?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <a href="https://github.com/BepInEx/BepInEx"><img alt="BepInEx 5" src="https://img.shields.io/badge/BepInEx-5-526D82?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <img alt="Windows x64" src="https://img.shields.io/badge/Windows-x64-526D82?style=flat-square&amp;labelColor=24282C" height="22">
  <a href="LICENSE"><img alt="License GPL-3.0" src="https://img.shields.io/badge/License-GPL--3.0-526D82?style=flat-square&amp;labelColor=24282C" height="22"></a>
</p>

<p align="center">
  <a href="https://github.com/Auuueser/Somnium"><img alt="源码 Source" src="https://img.shields.io/badge/源码-Source-E35B18?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <a href="CHANGELOG.md"><img alt="更新日志 Changelog" src="https://img.shields.io/badge/更新日志-Changelog-E35B18?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <a href="docs/BUILD.md"><img alt="构建 Build" src="https://img.shields.io/badge/构建-Build-526D82?style=flat-square&amp;labelColor=24282C" height="22"></a>
  <a href="https://github.com/Auuueser/Somnium/issues"><img alt="反馈 Issues" src="https://img.shields.io/badge/反馈-Issues-C84C2F?style=flat-square&amp;labelColor=24282C" height="22"></a>
</p>

<p align="center"><strong>Lethal Company with FSR 3/4 upscaling, frame generation and AMD Anti-Lag 2 for lower latency.</strong></p>

<details>
<summary><strong>中文</strong></summary>

### 帧生成

<img width="100%" src="assets/readme/v1.0.0/zh/frame-generation.webp" alt="环绕飞船时开启帧生成，右上角显示渲染帧率与含生成帧的输出帧率">

### 超分辨率

<img width="100%" src="assets/readme/v1.0.0/zh/super-resolution.webp" alt="远景电线放大 3 倍，原版与 FSR 4 质量模式对比">

### 原生抗锯齿

<img width="100%" src="assets/readme/v1.0.0/zh/native-aa.webp" alt="同为 1080p，放大 3.5 倍对比飞船终端按键边缘">

### 显卡支持

| 功能 | AMD Radeon | NVIDIA GeForce |
|:--|:--|:--|
| [FSR 3 超分](https://gpuopen.com/news/fsr3-announce/) | RX 590 及以上 | GTX 10 系列及以上 |
| [FSR 4.1 超分](https://gpuopen.com/amd-fsr-sdk/) | RX 6000 / 7000 / 9000 系列及部分锐龙核显 | 不支持 |
| [FSR 3 帧生成](https://gpuopen.com/learn/amd_fsr_3_1_release/) | RX 5000 系列及以上 | RTX 20 系列及以上 |
| [Anti-Lag 2](https://gpuopen.com/anti-lag-2/) | RX 5000 系列及以上、部分核显 | 不支持 |

以上为 AMD 官方范围。实测显卡 **RX 7900 XTX**。需支持 DX12，默认使用 FSR 3。

### 安装

1. 用 r2modman 或 Thunderstore Mod Manager 安装 Somnium 并启动游戏。
2. 首次启用帧生成时自动安装组件。看到安装成功提示后，**重启游戏一次**。

自动修复缺失文件并更新已验证的旧组件，保留其他模组的 `d3d11.dll`。所有配置卸载后，下次启动并退出游戏时自动清理。[更新与卸载](https://github.com/Auuueser/Somnium/blob/main/docs/BUILD.md#cleanup)

`Esc` → 右上角显示器图标，快速切换画质、帧生成和 Anti-Lag 2。按 `F10` 查看帧率和实际版本。更多设置可用 [LethalConfig](https://thunderstore.io/c/lethal-company/p/AinaVT/LethalConfig/)。

「异步计算」默认关闭。开启后可让补帧和下一帧的渲染同时进行，效果因显卡和场景而异。

「游戏帧率限制」默认关闭。开启后恢复游戏设定的帧率上限或垂直同步。Anti-Lag 2 限帧独立生效。

关闭帧生成后立即停止补帧，重启游戏恢复原生输出。从原生输出开启帧生成需重启游戏。

Somnium 采用 <a href="LICENSE">GPL-3.0-only</a> 许可。<a href="THIRD_PARTY_NOTICES.md">第三方组件许可</a>

</details>

<details>
<summary><strong>English</strong></summary>

### Frame Generation

<img width="100%" src="assets/readme/v1.0.0/en/frame-generation.webp" alt="Frame generation switched on during a camera orbit, with render FPS and total output FPS">

### Super Resolution

<img width="100%" src="assets/readme/v1.0.0/en/super-resolution.webp" alt="Distant power lines at 3× zoom with stock rendering and FSR 4 Quality">

### Native AA

<img width="100%" src="assets/readme/v1.0.0/en/native-aa.webp" alt="Terminal key edges at 3.5× zoom with Native AA off and on at 1080p">

### GPU support

| Feature | AMD Radeon | NVIDIA GeForce |
|:--|:--|:--|
| [FSR 3 upscaling](https://gpuopen.com/news/fsr3-announce/) | RX 590 or newer | GTX 10 series or newer |
| [FSR 4.1 upscaling](https://gpuopen.com/amd-fsr-sdk/) | RX 6000 / 7000 / 9000 series and select Ryzen iGPUs | Unsupported |
| [FSR 3 frame generation](https://gpuopen.com/learn/amd_fsr_3_1_release/) | RX 5000 series or newer | RTX 20 series or newer |
| [Anti-Lag 2](https://gpuopen.com/anti-lag-2/) | RX 5000 series or newer and select iGPUs | Unsupported |

AMD hardware guidelines. Tested on **RX 7900 XTX**. Requires DX12 support. FSR 3 is the default.

### Installation

1. Install Somnium with r2modman or Thunderstore Mod Manager and launch the game.
2. Frame Generation installs its component automatically on first use. **Restart the game once** when prompted.

Somnium repairs missing files and updates verified older components. Other mods’ `d3d11.dll` files are preserved. After removing Somnium from all profiles, launch and exit the game once for cleanup. [Update or uninstall](https://github.com/Auuueser/Somnium/blob/main/docs/BUILD.md#cleanup)

Press `Esc` and select the monitor icon in the top right to change quality, Frame Generation and Anti-Lag 2. Press `F10` for FPS and the active FSR version. [LethalConfig](https://thunderstore.io/c/lethal-company/p/AinaVT/LethalConfig/) offers more settings.

**Async compute** is off by default. It can overlap Frame Generation with rendering the next frame. Results vary by GPU and scene.

**Game FPS cap** is off by default. Turn it on to use the game's FPS limit or VSync. The Anti-Lag 2 cap applies independently.

Turning off Frame Generation stops interpolation immediately. Restart the game to restore native output or to enable Frame Generation from native output.

Somnium is licensed under <a href="LICENSE">GPL-3.0-only</a>. <a href="THIRD_PARTY_NOTICES.md">Third-party licenses</a>

</details>
