using Somnium.Core;
using Xunit;

namespace Somnium.Core.Tests;

public class CompatibilityNoticeTests
{
    private readonly CompatibilityNotice _notice = new();
    private SomniumRuntimeStatus _status = new()
    {
        StatusFlags = (uint)(SomniumStatusFlags.FsrUpscalerReady | SomniumStatusFlags.UpscaleFallback),
        FsrUpscalerVersionMajor = 3, FsrUpscalerVersionMinor = 1, FsrUpscalerVersionPatch = 6,
        UpscaleDispatchCount = 1
    };

    private void Poll(bool enabled = true, bool playing = true, bool sr = true, bool fg = true,
        FsrProviderMode requested = FsrProviderMode.Fsr4Experimental)
        => _notice.Observe(enabled, playing, sr, requested, fg, _status);

    [Fact]
    public void ConfirmedFallbackIsNamedAndDismissedForTheSession()
    {
        Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        Poll();
        Assert.Equal(CompatibilityIssue.Fsr4, _notice.Visible);
        Assert.Contains("FSR 3.1.6", _notice.Message(true, _status).Detail);
        _notice.Dismiss();
        Poll(playing: false);
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        _status.StatusFlags |= (uint)SomniumStatusFlags.FrameGenUnsupported;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.FrameGeneration, _notice.Visible);
    }

    [Fact]
    public void DisabledMenuAndInactiveFeaturesStayQuiet()
    {
        Poll(enabled: false); Poll(enabled: false);
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        Poll(playing: false); Poll(playing: false);
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        Poll(sr: false); Poll(sr: false);
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        Poll(requested: FsrProviderMode.Fsr3); Poll(requested: FsrProviderMode.Fsr3);
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        _status.StatusFlags = (uint)SomniumStatusFlags.FrameGenUnsupported;
        Poll(fg: false); Poll(fg: false);
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
    }

    [Fact]
    public void NeverInferUnsupportedFromWarmingOrOldVersion()
    {
        _status.StatusFlags = (uint)SomniumStatusFlags.FsrUpscalerReady;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        _status.StatusFlags |= (uint)SomniumStatusFlags.UpscaleFallback;
        _status.FsrUpscalerVersionMajor = 0;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        _status.FsrUpscalerVersionMajor = 3;
        _status.UpscaleDispatchCount = 0;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
        _status.UpscaleDispatchCount = 25;
        _status.LastErrorCode = -6;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
    }

    [Fact]
    public void CombinesIssuesAndClearsWhenSupported()
    {
        _status.StatusFlags |= (uint)SomniumStatusFlags.FrameGenUnsupported;
        Poll(); Poll();
        Assert.Equal(CompatibilityIssue.FrameGeneration | CompatibilityIssue.Fsr4, _notice.Visible);
        Assert.Contains("Frame generation", _notice.Message(false, _status).Detail);
        _status.StatusFlags = (uint)SomniumStatusFlags.FsrFrameGenActive;
        Poll();
        Assert.Equal(CompatibilityIssue.None, _notice.Visible);
    }

    [Theory]
    [InlineData(SomniumStatusFlags.FsrDeviceUnsupported, CompatibilityIssue.Device)]
    [InlineData(SomniumStatusFlags.UpscaleUnsupported, CompatibilityIssue.Upscaling)]
    public void ReportsExplicitIncompatibilityEvenAfterRendererStopped(SomniumStatusFlags flag, CompatibilityIssue issue)
    {
        _status.StatusFlags = (uint)flag;
        _status.LastErrorCode = -5;
        Poll(); Poll();
        Assert.Equal(issue, _notice.Visible);
    }
}
