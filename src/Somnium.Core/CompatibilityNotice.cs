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
    FrameGeneration = 16
}

public sealed class CompatibilityNotice
{
    private CompatibilityIssue _pending;
    private CompatibilityIssue _dismissed;

    public CompatibilityIssue Visible { get; private set; }

    public void Observe(bool enabled, bool gameplay, bool upscale, FsrProviderMode requested,
        bool frameGeneration, in SomniumRuntimeStatus status)
    {
        var flags = (SomniumStatusFlags)status.StatusFlags;
        var issues = CompatibilityIssue.None;
        if (enabled && gameplay && (upscale || frameGeneration))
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
