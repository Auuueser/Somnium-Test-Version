## 1.0.0

**首次发布**

- 支持 FSR 3/4 超分辨率、原生抗锯齿、FSR 3 帧生成和 AMD Anti-Lag 2。
- 按 `Esc`，点击右上角显示器图标即可调整画质和帧生成。
- 启动时若模组或帧生成已关闭，游戏使用原生输出，避免补帧组件占用性能。
- 减少 Radeon 显卡开启帧生成时的帧率损失。
- 根据游戏实际渲染速度调整 Radeon 补帧间隔，减少卡顿。
- 在 `Esc` 菜单新增「异步计算」，默认关闭。
- 默认解除游戏限帧，可在 `Esc` 菜单恢复。
- 默认优先接管游戏分辨率，兼容 FixCameraResolution 和 HDLethalCompany。
- FSR 4 不可用时自动尝试 FSR 3。按 `F10` 查看帧率和实际版本。

**Initial release**

- FSR 3/4 upscaling, Native AA, FSR 3 Frame Generation and AMD Anti-Lag 2.
- Press `Esc` and select the monitor icon in the top right to adjust quality and Frame Generation.
- Somnium uses native output when the mod or Frame Generation is off at startup.
- Reduced rendering overhead with Frame Generation on Radeon GPUs.
- Adjusted Radeon frame pacing to follow game rendering speed.
- Added Async compute to the `Esc` menu. Off by default.
- Unlocked gameplay FPS by default. Restore the game limit from the `Esc` menu.
- Somnium takes priority over FixCameraResolution and HDLethalCompany for gameplay resolution by default.
- Somnium tries FSR 3 when FSR 4 is unavailable. Press `F10` to check FPS and the active version.
