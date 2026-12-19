## 1.0.0

**首次发布**

- 支持 FSR 3/4 超分辨率、原生抗锯齿、FSR 3 帧生成和 AMD Anti-Lag 2。
- 首次启用帧生成时自动安装组件，按提示重启游戏即可。
- 支持手动解压和自定义安装目录。帧生成组件安装或加载异常时记录原因。
- 自动修复缺失文件并升级已验证的旧组件。保留临时禁用的模组，跳过无法读取的无关目录。
- 记录安装、升级和卸载异常，以及自动修复结果。
- 所有配置卸载后，下次启动并退出游戏时自动清理帧生成组件。
- 改进切屏超时恢复和画面同步。F10 根据实际补帧计数显示状态。
- 按 `Esc`，点击右上角显示器图标即可调整画质和帧生成。
- 启动时若模组或帧生成已关闭，游戏使用原生输出，避免补帧组件占用性能。
- 减少 Radeon 显卡开启帧生成时的帧率损失。
- 减少逐帧内存分配，优化 Radeon 补帧在负载变化后的恢复速度。
- 修复额外的画面输出请求可能导致帧生成停止的问题。
- 修复失去焦点时误报补帧暂停的问题。
- Radeon 默认补帧模式遇到短暂卡顿后，最快可在 8 个游戏原帧内恢复正常节奏。
- 修复独占全屏绕过帧生成的问题，切窗或截图返回后可继续补帧。
- 在 `Esc` 菜单新增「异步计算」，默认关闭。
- 默认解除游戏限帧，可在 `Esc` 菜单恢复。
- 默认优先接管游戏分辨率，兼容 FixCameraResolution 和 HDLethalCompany。
- FSR 4 不可用时自动尝试 FSR 3。按 `F10` 查看帧率和实际版本。

**Initial release**

- FSR 3/4 upscaling, Native AA, FSR 3 Frame Generation and AMD Anti-Lag 2.
- Frame Generation installs its component automatically on first use. Restart the game when prompted.
- Support manual and nested installs. Log Frame Generation setup and loading failures.
- Repair missing files and upgrade verified components. Preserve disabled installs and skip unreadable folders during startup.
- Log setup, update and cleanup failures and automatic repairs.
- After removal from all profiles, the Frame Generation component cleans up on the next game exit.
- Improved display change recovery and frame synchronization. F10 checks actual generated frames.
- Press `Esc` and select the monitor icon in the top right to adjust quality and Frame Generation.
- Somnium uses native output when the mod or Frame Generation is off at startup.
- Reduced rendering overhead with Frame Generation on Radeon GPUs.
- Reduced per-frame allocations and improved Radeon frame pacing recovery after load changes.
- Fixed Frame Generation stopping when a secondary swap chain was requested.
- Fixed false pause reports on focus loss.
- Radeon serial Frame Generation can resume normal pacing after as few as 8 stable game frames following a hitch.
- Fixed Frame Generation in exclusive fullscreen and after returning from screenshots or switching windows.
- Added Async compute to the `Esc` menu. Off by default.
- Unlocked gameplay FPS by default. Restore the game limit from the `Esc` menu.
- Somnium takes priority over FixCameraResolution and HDLethalCompany for gameplay resolution by default.
- Somnium tries FSR 3 when FSR 4 is unavailable. Press `F10` to check FPS and the active version.
