using Somnium.Core;
using Xunit;

namespace Somnium.Core.Tests;

public class FrameGenerationStartupTests
{
    [Fact]
    public void AsyncComputeIsOptInAndIndependentOfFrameGeneration()
    {
        var settings = new SomniumSettings();
        Assert.False(settings.FrameGenAsyncCompute);
        settings.FrameGenerationEnabled = false;
        settings.FrameGenAsyncCompute = true;
        Assert.False(settings.FrameGenerationEnabled);
    }

    private const SomniumStatusFlags Direct = SomniumStatusFlags.ProxyActive | SomniumStatusFlags.FrameGenDirectStart;
    private const SomniumStatusFlags Wrapped = SomniumStatusFlags.ProxyActive |
        SomniumStatusFlags.D3D12SwapChainReady | SomniumStatusFlags.FsrFrameGenReady;

    [Theory]
    [InlineData(Direct, true, true, FrameGenerationRestart.EnableGeneration)]
    [InlineData(Direct, true, false, FrameGenerationRestart.None)]
    [InlineData(Direct, false, true, FrameGenerationRestart.None)]
    [InlineData(Wrapped, true, false, FrameGenerationRestart.RestoreDirectOutput)]
    [InlineData(Wrapped, false, true, FrameGenerationRestart.RestoreDirectOutput)]
    [InlineData(Wrapped, true, true, FrameGenerationRestart.None)]
    [InlineData(SomniumStatusFlags.FrameGenDirectStart, true, true, FrameGenerationRestart.None)]
    [InlineData(SomniumStatusFlags.ProxyActive, true, true, FrameGenerationRestart.None)]
    public void NoticeMatchesActualStartupMode(SomniumStatusFlags flags, bool enabled, bool fg,
        FrameGenerationRestart expected)
    {
        Assert.Equal(expected, FrameGenerationStartup.PendingChange(flags, enabled, fg));
    }
}
