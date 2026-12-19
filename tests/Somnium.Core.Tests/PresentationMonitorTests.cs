using Xunit;

namespace Somnium.Core.Tests;

public class PresentationMonitorTests
{
    private static SomniumRuntimeStatus Sample(ulong real, ulong gen) => new()
    {
        RealPresentCount = real, InterpolatedPresentCount = gen,
        StatusFlags = (uint)SomniumStatusFlags.FsrFrameGenActive,
        EffectivePresentedFps = 360
    };

    [Fact]
    public void ConfigurationAndOldFpsAloneDoNotProveOutput()
    {
        var monitor = new PresentationMonitor();
        monitor.Observe(0, true, Sample(150, 150));
        monitor.Observe(.8f, true, Sample(150, 150));
        Assert.True(monitor.Stalled);
        Assert.False(monitor.Generating);
        Assert.False(monitor.Presenting);
        monitor.Observe(1, true, Sample(180, 180));
        Assert.True(monitor.Generating);
        Assert.False(monitor.Stalled);
    }

    [Fact]
    public void LiveGameWithStalledGenerationRecoversAfterInvalidSample()
    {
        var monitor = new PresentationMonitor();
        monitor.Observe(0, true, Sample(0, 0));
        monitor.Observe(.25f, true, Sample(40, 40));
        Assert.True(monitor.Generating);
        monitor.Observe(.5f, true, Sample(80, 40));
        Assert.True(monitor.Generating);
        monitor.Observe(1, true, Sample(150, 40));
        Assert.False(monitor.Generating);
        Assert.True(monitor.Presenting);
        Assert.True(monitor.Stalled);
        monitor.Observe(2, false, Sample(160, 42));
        monitor.Observe(3, true, Sample(175, 50));
        Assert.False(monitor.Generating);
        monitor.Observe(3.25f, true, Sample(190, 65));
        Assert.True(monitor.Generating);
        monitor.Observe(3.5f, true, Sample(1, 0));
        Assert.False(monitor.Presenting);
        Assert.False(monitor.Generating);
    }

    [Fact]
    public void ContinuingPresentationSurvivesAPollingGapButFrozenCountersExpire()
    {
        var monitor = new PresentationMonitor();
        monitor.Observe(0, true, Sample(0, 0));
        monitor.Observe(.25f, true, Sample(40, 40));
        monitor.Observe(3.5f, true, Sample(607, 607));
        Assert.True(monitor.Generating);
        Assert.True(monitor.Presenting);
        monitor.Observe(4.3f, true, Sample(607, 607));
        Assert.True(monitor.Stalled);
        Assert.False(monitor.Generating);
        monitor.Observe(4.6f, true, Sample(625, 625));
        Assert.True(monitor.Generating);
    }
}
