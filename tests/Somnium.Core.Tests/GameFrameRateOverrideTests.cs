using Xunit;

namespace Somnium.Core.Tests;

public class GameFrameRateOverrideTests
{
    [Fact]
    public void GameLimitDefaultsOffAndAntiLagCapIsIndependent()
    {
        var settings = new SomniumSettings { AntiLag2MaxFps = 100 };
        Assert.False(settings.GameFrameRateLimit);
        Assert.Equal(100u, settings.ClampedMaxFps);
    }

    [Theory]
    [InlineData(250, 0)]
    [InlineData(60, 0)]
    [InlineData(-1, 1)]
    [InlineData(-1, 0)]
    public void RestoresOriginalChoiceOnlyOnce(int fps, int vSync)
    {
        var cap = new GameFrameRateOverride();
        Assert.Equal((fps, vSync), cap.Resolve(false, fps, vSync));
        Assert.Equal((-1, 0), cap.Resolve(true, fps, vSync));
        Assert.Equal((-1, 0), cap.Resolve(true, -1, 0));
        Assert.Equal((fps, vSync), cap.Resolve(false, -1, 0));
        Assert.Equal((-1, 0), cap.Resolve(false, -1, 0));
    }

    [Fact]
    public void KeepsLatestGameSelectionEvenWhenChangedJustBeforeRelease()
    {
        var cap = new GameFrameRateOverride();
        cap.Resolve(true, 250, 0);
        Assert.Equal((-1, 0), cap.Resolve(true, -1, 1));
        Assert.Equal((-1, 1), cap.Resolve(false, -1, 0));
        cap.Resolve(true, -1, 1);
        Assert.Equal((144, 0), cap.Resolve(false, 144, 0));
    }
}
