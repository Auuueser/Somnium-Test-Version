# Somnium · 构建与部署 / Build and deploy

Windows x64 · Visual Studio 2022 (C++ x64, CMake) · .NET 9 SDK · BepInEx 5

设置游戏目录和已安装 BepInEx 的配置目录。路径可参考 [Directory.Build.props](../Directory.Build.props)。

Set the game and BepInEx profile paths before building. See [Directory.Build.props](../Directory.Build.props) for defaults.

```powershell
$env:LC_GAME_DIR = 'D:\Steam\steamapps\common\Lethal Company'
$env:SOMNIUM_PROFILE_DIR = 'D:\1New R2modman\LethalCompany\profiles\test5'

.\scripts\Fetch-VendorSdks.ps1
.\scripts\Build-Native.ps1 -Configuration Release
dotnet build Somnium.sln -c Release
dotnet test tests\Somnium.Core.Tests\Somnium.Core.Tests.csproj -c Release
.\tests\Deployment.Tests.ps1
.\tests\FrameGeneration.Startup.Tests.ps1
.\artifacts\native\Release\Somnium.NativeSmoke.exe --protection
.\artifacts\native\Release\Somnium.NativeSmoke.exe --sidecar
.\artifacts\native\Release\Somnium.NativeSmoke.exe
.\scripts\Pack-Thunderstore.ps1
.\tests\ProxyIsolation.Tests.ps1
.\tests\AutoCleanup.Tests.ps1
```

## 手动安装 / Manual install

把压缩包内 `plugins` 下的全部内容解压到当前配置的 `BepInEx/plugins/Somnium/`。支持自定义目录、嵌套目录和直接放入 `plugins`，保留 `native` 和 `proxy` 的内部结构。每个配置只留一份启用的 `Somnium.dll`。若帧生成组件加载失败，在当前配置的 `BepInEx/LogOutput.log` 搜索 `[Somnium.FG.Setup]`。

Extract the contents of the ZIP's `plugins` directory to `BepInEx/plugins/Somnium/` in the active profile. Custom folders, nested folders and the plugins root also work. Keep the `native` and `proxy` subfolders intact and only one active copy of `Somnium.dll` per profile. For component setup failures, search the profile's `BepInEx/LogOutput.log` for `[Somnium.FG.Setup]`.

<a id="cleanup"></a>
## 更新与卸载 / Update or uninstall

安装、升级、修复或卸载遇到问题时，搜索 `[Somnium.FG.Setup]`。先看当前配置的 `BepInEx/LogOutput.log`。插件无法启动或退出后的清理出错时，再看 `%LOCALAPPDATA%\Somnium\Setup.log`。自动修复会注明具体文件和结果。正常安装和升级不新增警告。

Search for `[Somnium.FG.Setup]` in the profile's `BepInEx/LogOutput.log` for setup issues and repairs. For early startup and post-exit cleanup failures, also check `%LOCALAPPDATA%\Somnium\Setup.log`. Successful repairs identify the missing files. Normal installs and upgrades add no warnings.

更新模组后启用帧生成，按提示重启游戏一次。Somnium 只升级能核对来源的已知旧版。组件或清理脚本缺失时会按安装记录修复。如果只有安装记录丢失，需要组件和脚本均与已知版本一致才能重建。其他配置在下次启动时重新登记。手动复制的单独 DLL 或来源不明的文件会保留。

After updating the mod, enable Frame Generation and restart once when prompted. Somnium upgrades verified previous builds and repairs missing components or cleanup scripts using the receipt. A lost receipt can be rebuilt from a matching known component and script pair. Other profiles register again on their next launch. Standalone manual installations and unknown files are left untouched.

卸载所有已登记配置中的 Somnium 后，启动并退出游戏一次。自动安装的组件会在退出约 5 秒后清理。仍有 Somnium 主文件、核心库或原生库（含临时禁用的副本）时会保留组件。无需常驻程序。

After uninstalling Somnium from all registered profiles, launch and exit the game once. Cleanup runs about five seconds after exit and stops if a Somnium plugin, core or native DLL remains, including disabled copies. No persistent background process is required.

自动安装时会在游戏目录写入 `Somnium.Uninstall.ps1` 和安装记录。确认卸载后，Windows PowerShell 会等游戏退出，复查文件，再一并移除组件、脚本和记录。若系统禁止运行脚本、需要立即清理或更换旧组件，先关闭游戏并卸载各配置中的模组。可在允许执行脚本时将 [Remove-SomniumProxy.ps1](../scripts/Remove-SomniumProxy.ps1) 保存到游戏目录并运行下方命令。

Automatic installation adds `Somnium.Uninstall.ps1` and a receipt to the game directory. Windows PowerShell waits for the game to exit, checks the files again, then removes the component, script and receipt. If scripts are blocked, cleanup may be skipped. For immediate cleanup or component replacement, close the game, uninstall the mod from every profile and run [Remove-SomniumProxy.ps1](../scripts/Remove-SomniumProxy.ps1) from the game directory where script execution is allowed.

```powershell
.\Remove-SomniumProxy.ps1
```

工具核对自动安装记录、文件内容和已登记配置。若检测到文件被替换、其他配置仍在使用或缺少记录，会停止清理。旧版无记录的文件仅在确认来源后手动处理。

Cleanup checks the installation record, file contents and registered profiles. It stops if the file changed, another registered profile uses it, or the record is missing. For older installations without records, verify ownership before manual removal.

## 本地测试 / Local testing

先构建原生组件，再构建托管插件。打包时会核对内嵌的 `d3d11.dll`。省略 `-InstallProxy` 即可测试首次启动自动安装，脚本卸载命令仅适用于脚本安装的文件。

Build native components before the managed plugin. Packaging checks the embedded `d3d11.dll`. Omit `-InstallProxy` to test automatic installation on first launch. The uninstall command applies only to files installed by the script.

退出游戏。脚本将插件复制到指定配置，并把帧生成所需的 `d3d11.dll` 放在游戏根目录。

Close the game. The script copies the plugin to the selected profile and installs the frame generation proxy beside the game executable.

```powershell
.\scripts\Deploy-Somnium.ps1 -GameDir $env:LC_GAME_DIR -ProfileDir $env:SOMNIUM_PROFILE_DIR -InstallProxy
```

遇到其他来源的同名文件时，安装会停止。仅在确认暂时替换原文件时使用 `-BackupExistingProxy`。保留 `backups/`，不要手动删除其他模组的文件。

Installation stops if another proxy exists. Use `-BackupExistingProxy` only to back it up and temporarily replace it. Keep `backups/` for recovery.

以下命令只撤销脚本安装的代理。另在配置中停用 Somnium。

This removes only the script-installed proxy. Disable Somnium separately in the profile.

```powershell
.\scripts\Deploy-Somnium.ps1 -GameDir $env:LC_GAME_DIR -UninstallProxy
```

### Radeon 帧生成对照测试 / Radeon Frame Generation comparison

在同一存档、视角和画质下分别重启测试。默认启用优化，设置进程环境变量 `SOMNIUM_DISABLE_RADEON_DX11_CHAIN=1` 可临时关闭。对比游戏渲染帧率和 PresentMon 记录的游戏输出帧率。优化只在 Radeon 的原生 DX11 渲染与 DX12 帧生成同时使用时生效。

Restart with the same save, view and graphics settings for each run. Set the process variable `SOMNIUM_DISABLE_RADEON_DX11_CHAIN=1` for the control run. Compare game render FPS and PresentMon submissions separately. With native DX11 rendering and DX12 Frame Generation on Radeon, Somnium keeps a small DX11 composition swap chain alive. It has no window and never presents a frame.

## Thunderstore

```powershell
.\scripts\Pack-Thunderstore.ps1
```

输出 / Output · `artifacts/thunderstore/Somnium-1.0.0.zip`

发布前请确认仓库中的演示图可公开访问。商店版 README 引用 GitHub 上的图片。请保留 [AMD 许可声明](../THIRD_PARTY_NOTICES.md)。

Verify that the GitHub-hosted demos are public before uploading. Keep the [AMD notices](../THIRD_PARTY_NOTICES.md) in the package.
