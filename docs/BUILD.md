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
```

## 本地测试 / Local testing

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

## Thunderstore

```powershell
.\scripts\Pack-Thunderstore.ps1
```

输出 / Output · `artifacts/thunderstore/Somnium-1.0.0.zip`

发布前请确认仓库中的演示图可公开访问。商店版 README 引用 GitHub 上的图片。请保留 [AMD 许可声明](../THIRD_PARTY_NOTICES.md)。

Verify that the GitHub-hosted demos are public before uploading. Keep the [AMD notices](../THIRD_PARTY_NOTICES.md) in the package.
