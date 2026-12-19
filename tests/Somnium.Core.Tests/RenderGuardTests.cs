using Somnium.Core;
using Xunit;

namespace Somnium.Core.Tests;

public sealed class RenderGuardTests
{
    [Fact]
    public void StopsWhenRenderCallbacksStopAdvancing()
    {
        var guard = new RenderGuard();
        guard.BeginOutput(1);
        for (ulong frame = 1; frame <= 20; frame++)
        {
            guard.QueuedUpscale();
            guard.Observe(0, frame);
        }
        Assert.True(guard.CanPresent);
        for (int i = 0; i < 8; i++)
        {
            guard.QueuedUpscale();
            guard.Observe(0, 20);
        }
        Assert.False(guard.CanPresent);
        Assert.NotNull(guard.Failure);
    }

    [Fact]
    public void WaitsForOutputAfterResize()
    {
        var guard = new RenderGuard();
        guard.BeginOutput(1);
        Assert.False(guard.CanPresent);
        guard.Observe(0, 1);
        Assert.True(guard.CanPresent);
        guard.BeginOutput(5);
        guard.Observe(0, 4);
        Assert.False(guard.CanPresent);
        guard.Observe(0, 6);
        Assert.True(guard.CanPresent);
    }

    [Theory]
    [InlineData(-1)]
    [InlineData(-4)]
    [InlineData(-5)]
    [InlineData(-6)]
    public void ErrorStopsPresentationAndSurvivesNewSettings(int error)
    {
        var guard = new RenderGuard();
        guard.BeginOutput(1);
        guard.Observe(0, 1);
        guard.Observe(error, 1);
        guard.Observe(0, 2);
        Assert.False(guard.CanPresent);
        var snapshot = new SomniumSettings();
        guard.Apply(snapshot);
        Assert.False(snapshot.Enabled);
        var afterRestart = new SomniumSettings();
        new RenderGuard().Apply(afterRestart);
        Assert.True(afterRestart.Enabled);
    }

    [Fact]
    public void ToleratesTemporaryMissingCameraInputs()
    {
        var guard = new RenderGuard();
        guard.Miss("switching scene");
        guard.Miss("switching scene");
        guard.Presented();
        guard.Miss("missing");
        guard.Miss("missing");
        Assert.Null(guard.Failure);
        guard.Miss("missing");
        Assert.Equal("missing", guard.Failure);
    }
}
