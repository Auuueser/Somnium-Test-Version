using System;

namespace Somnium.Core;

[Flags]
public enum CompatibilityIssue
{
    None = 0,
    Device = 1,
    Upscaling = 2,
    Fsr4 = 4,
    Fsr3 = 8,
    FrameGeneration = 16,
    Installed = 32,
    ProxyConflict = 64,
    InstallFailed = 128,
    ProxyInactive = 256,
    Incomplete = 512,
    Outdated = 1024,
    Updated = 2048
}

public sealed class CompatibilityNotice
{
    private CompatibilityIssue _pending;
    private CompatibilityIssue _dismissed;

    public CompatibilityIssue Visible { get; private set; }

    public void Observe(bool enabled, bool gameplay, bool upscale, FsrProviderMode requested,
        bool frameGeneration, in SomniumRuntimeStatus status, ProxySetup setup = ProxySetup.None)
    {
        var flags = (SomniumStatusFlags)status.StatusFlags;
        var issues = CompatibilityIssue.None;
        if (enabled && frameGeneration && setup == ProxySetup.Outdated)
            issues = CompatibilityIssue.Outdated;
        else if (enabled && frameGeneration && setup != ProxySetup.None &&
            (ProxyInstaller.Requested(enabled, frameGeneration, flags) ||
             (flags & SomniumStatusFlags.ProxyActive) != 0))
        {
            issues = setup switch
            {
                ProxySetup.Installed => CompatibilityIssue.Installed,
                ProxySetup.Updated => CompatibilityIssue.Updated,
                ProxySetup.Conflict => CompatibilityIssue.ProxyConflict,
                ProxySetup.AlreadyPresent => CompatibilityIssue.ProxyInactive,
                ProxySetup.Incomplete => CompatibilityIssue.Incomplete,
                _ => CompatibilityIssue.InstallFailed
            };
        }
        else if (enabled && gameplay && (upscale || frameGeneration))
        {
            if ((flags & SomniumStatusFlags.FsrDeviceUnsupported) != 0)
                issues = CompatibilityIssue.Device;
            else if (upscale && (flags & SomniumStatusFlags.UpscaleUnsupported) != 0)
                issues = CompatibilityIssue.Upscaling;
            else if (status.LastErrorCode == 0)
            {
                const SomniumStatusFlags fallback = SomniumStatusFlags.UpscaleFallback | SomniumStatusFlags.FsrUpscalerReady;
                if (upscale && (flags & fallback) == fallback && status.UpscaleDispatchCount > 0)
                {
                    if (requested == FsrProviderMode.Fsr4Experimental && status.FsrUpscalerVersionMajor == 3)
                        issues |= CompatibilityIssue.Fsr4;
                    if (status.FsrUpscalerVersionMajor == 2)
                        issues |= CompatibilityIssue.Fsr3;
                }
                if (frameGeneration && (flags & SomniumStatusFlags.FrameGenUnsupported) != 0 &&
                    (flags & SomniumStatusFlags.FsrFrameGenActive) == 0)
                    issues |= CompatibilityIssue.FrameGeneration;
            }
        }

        // Wait for two matching samples across startup and live settings changes.
        issues &= ~_dismissed;
        Visible = issues == _pending ? issues : Visible & issues;
        _pending = issues;
    }

    public void Dismiss()
    {
        _dismissed |= Visible;
        _pending = Visible = CompatibilityIssue.None;
    }

    public (string Title, string Detail) Message(bool chinese, in SomniumRuntimeStatus status)
    {
        if (Visible == CompatibilityIssue.Incomplete)
            return chinese ? ("组件不完整或无法加载", "请修复 Somnium 和 VC++ x64 运行库，未写入游戏目录。") :
                ("Runtime unavailable", "Repair Somnium and the VC++ x64 runtime. No files installed.");

        if (Visible == CompatibilityIssue.Outdated)
            return chinese ? ("帧生成组件版本不同", "请按说明更新 d3d11.dll。现有文件已保留。") :
                ("Frame generation version differs", "See the update guide. The existing d3d11.dll was kept.");

        if (Visible == CompatibilityIssue.Updated)
            return chinese ? ("帧生成组件已更新", "请重启游戏一次，让新版本生效。") :
                ("Frame generation updated", "Restart the game once to use the new version.");

        if (Visible == CompatibilityIssue.Installed)
            return chinese ? ("帧生成组件已安装", "请重启游戏一次，即可启用帧生成。") :
                ("Frame generation installed", "Restart the game once to enable frame generation.");

        if (Visible == CompatibilityIssue.ProxyConflict)
            return chinese ? ("已保留原有组件", "无法确认文件来源，请查看 BepInEx/LogOutput.log。") :
                ("Existing files kept", "Could not verify files. Check BepInEx/LogOutput.log.");

        if (Visible == CompatibilityIssue.ProxyInactive)
            return chinese ? ("帧生成组件未加载", "请在 BepInEx/LogOutput.log 搜索 Somnium.FG.Setup。") :
                ("Frame generation not loaded", "Search BepInEx/LogOutput.log for Somnium.FG.Setup.");

        if (Visible == CompatibilityIssue.InstallFailed)
            return chinese ? ("帧生成组件安装失败", "请检查模组文件和游戏目录的写入权限。") :
                ("Frame generation setup failed", "Check mod files and game folder write access.");

        if (Visible == CompatibilityIssue.Device)
            return chinese ? ("当前显卡或驱动不支持 FSR", "已恢复游戏原有画面。") :
                ("FSR is unavailable on this GPU or driver", "The game’s original rendering has been restored.");

        if (Visible == CompatibilityIssue.Upscaling)
            return chinese ? ("FSR 超分辨率不可用", "已恢复游戏原有画面。") :
                ("FSR upscaling unavailable", "The game’s original rendering has been restored.");

        if (Visible == CompatibilityIssue.FrameGeneration)
            return chinese ? ("帧生成不可用", "游戏将继续运行，不使用帧生成。") :
                ("Frame generation unavailable", "You can keep playing without frame generation.");

        int requested = (Visible & CompatibilityIssue.Fsr4) != 0 ? 4 : 3;
        string actual = $"FSR {status.FsrUpscalerVersionMajor}.{status.FsrUpscalerVersionMinor}.{status.FsrUpscalerVersionPatch}";
        bool noFg = (Visible & CompatibilityIssue.FrameGeneration) != 0;
        return chinese
            ? ($"FSR {requested} 超分辨率不可用", $"已自动切换至 {actual}。" + (noFg ? "帧生成也不可用。" : ""))
            : ($"FSR {requested} upscaling unavailable", $"Switched to {actual}." + (noFg ? " Frame generation is unavailable." : ""));
    }
}
