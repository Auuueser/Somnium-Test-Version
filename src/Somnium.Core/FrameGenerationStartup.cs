namespace Somnium.Core;

public enum FrameGenerationRestart
{
    None,
    EnableGeneration,
    RestoreDirectOutput
}

public static class FrameGenerationStartup
{
    public static FrameGenerationRestart PendingChange(SomniumStatusFlags flags, bool enabled, bool generate)
    {
        if ((flags & SomniumStatusFlags.ProxyActive) == 0)
            return FrameGenerationRestart.None;

        if (enabled && generate)
            return (flags & SomniumStatusFlags.FrameGenDirectStart) != 0
                ? FrameGenerationRestart.EnableGeneration : FrameGenerationRestart.None;

        return (flags & SomniumStatusFlags.D3D12SwapChainReady) != 0
            ? FrameGenerationRestart.RestoreDirectOutput : FrameGenerationRestart.None;
    }
}
