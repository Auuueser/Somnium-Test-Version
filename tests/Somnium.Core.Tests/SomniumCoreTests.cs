using System.Runtime.InteropServices;
using Somnium.Core;
using Xunit;

namespace Somnium.Core.Tests;

public class ResolutionPlannerTests
{
    [Fact]
    public void QualityMode_2560x1440_ComputesEvenScaledDimensions()
    {
        var plan = ResolutionPlanner.ComputePlan(
            displayWidth: 2560,
            displayHeight: 1440,
            outputMode: OutputResolutionMode.Auto,
            customOutputWidth: 0,
            customOutputHeight: 0,
            superResolutionEnabled: true,
            qualityMode: UpscaleQualityMode.Quality,
            customScaleRatio: 1.5f,
            controlMode: ResolutionControlMode.SomniumOwned,
            externalResolutionModPresent: true);

        Assert.True(plan.IsValid);
        Assert.True(plan.ShouldResizeGameplayTexture);
        Assert.Equal(2560, plan.OutputWidth);
        Assert.Equal(1440, plan.OutputHeight);
        Assert.Equal(1706, plan.RenderWidth); // round(2560/1.5)=1707 -> aligned even 1706
        Assert.Equal(960, plan.RenderHeight);
        Assert.Equal(0, plan.RenderWidth % 2);
        Assert.Equal(0, plan.RenderHeight % 2);
    }

    [Fact]
    public void NativeAA_MatchesDisplayResolution()
    {
        var plan = ResolutionPlanner.ComputePlan(
            2560, 1440,
            OutputResolutionMode.Auto, 0, 0,
            superResolutionEnabled: true,
            qualityMode: UpscaleQualityMode.NativeAA,
            customScaleRatio: 1.5f,
            controlMode: ResolutionControlMode.SomniumOwned,
            externalResolutionModPresent: false);

        Assert.Equal(2560, plan.RenderWidth);
        Assert.Equal(1440, plan.RenderHeight);
        Assert.Equal(2560, plan.OutputWidth);
        Assert.Equal(1440, plan.OutputHeight);
    }

    [Fact]
    public void ExternalModCompatible_YieldsWhenExternalModPresent()
    {
        var plan = ResolutionPlanner.ComputePlan(
            2560, 1440,
            OutputResolutionMode.Auto, 0, 0,
            superResolutionEnabled: true,
            qualityMode: UpscaleQualityMode.Quality,
            customScaleRatio: 1.5f,
            controlMode: ResolutionControlMode.ExternalModCompatible,
            externalResolutionModPresent: true);

        Assert.False(plan.ShouldResizeGameplayTexture);
    }

    [Fact]
    public void ExternalModCompatible_OwnsResolutionWhenNoExternalModPresent()
    {
        var plan = ResolutionPlanner.ComputePlan(
            1920, 1080,
            OutputResolutionMode.Auto, 0, 0,
            superResolutionEnabled: true,
            qualityMode: UpscaleQualityMode.Performance,
            customScaleRatio: 1.5f,
            controlMode: ResolutionControlMode.ExternalModCompatible,
            externalResolutionModPresent: false);

        Assert.True(plan.ShouldResizeGameplayTexture);
        Assert.Equal(960, plan.RenderWidth);
        Assert.Equal(540, plan.RenderHeight);
    }
}

public class FrameStateTrackerTests
{
    [Fact]
    public void DetectsCameraSwitchAndTeleportResets()
    {
        var tracker = new FrameStateTracker();
        var pose1 = new CameraPoseSnapshot(1, 0, 0, 0, 0, 0, 1, 1706, 960, 2560, 1440);
        var pose2 = new CameraPoseSnapshot(1, 0.1f, 0, 0.1f, 0, 0, 1, 1706, 960, 2560, 1440);
        var poseTeleport = new CameraPoseSnapshot(1, 20f, 0, 0, 0, 0, 1, 1706, 960, 2560, 1440);
        var poseNewCam = new CameraPoseSnapshot(2, 20f, 0, 0, 0, 0, 1, 1706, 960, 2560, 1440);

        Assert.True(tracker.AdvanceFrame(pose1, 16.6f, false, out ulong f1, out int j1));
        Assert.Equal(1ul, f1);
        Assert.Equal(0, j1);

        Assert.False(tracker.AdvanceFrame(pose2, 16.6f, false, out ulong f2, out int j2));
        Assert.Equal(2ul, f2);
        Assert.Equal(1, j2);

        Assert.True(tracker.AdvanceFrame(poseTeleport, 16.6f, false, out _, out int j3));
        Assert.Equal(0, j3);

        Assert.True(tracker.AdvanceFrame(poseNewCam, 16.6f, false, out _, out int j4));
        Assert.Equal(0, j4);
    }

    [Fact]
    public void HaltonJitter_StaysWithinSubpixelBounds()
    {
        int phases = FrameStateTracker.ComputeRecommendedJitterPhaseCount(1706, 2560);
        Assert.True(phases >= 18);

        for (int i = 0; i < phases * 2; i++)
        {
            FrameStateTracker.ComputeHaltonJitter(i, phases, out float jx, out float jy);
            Assert.InRange(jx, -0.5f, 0.5f);
            Assert.InRange(jy, -0.5f, 0.5f);
        }
    }
}

public class NativeAbiTests
{
    [Fact]
    public void AbiStructSizes_AreDeterministicAndNonZero()
    {
        int submissionSize = Marshal.SizeOf<SomniumFrameSubmission>();
        int statusSize = Marshal.SizeOf<SomniumRuntimeStatus>();

        Assert.Equal(176, submissionSize);
        Assert.Equal(112, statusSize);
    }

    [Fact]
    public void SettingsClamping_HandlesOutOfRangeInputs()
    {
        var s = new SomniumSettings
        {
            Sharpness = 5.0f,
            AntiLag2MaxFps = -50
        };
        Assert.Equal(1.0f, s.ClampedSharpness);
        Assert.Equal(0u, s.ClampedMaxFps);

        s.Sharpness = -2.0f;
        s.AntiLag2MaxFps = 9999;
        Assert.Equal(0.0f, s.ClampedSharpness);
        Assert.Equal(1000u, s.ClampedMaxFps);
    }

    [Fact]
    public void FrameTracker_DetectsRotationSnapAndLargeDeltaSpike()
    {
        var tracker = new FrameStateTracker();
        var p1 = new CameraPoseSnapshot(1, 0, 0, 0, 0, 0, 1, 1280, 720, 1920, 1080);
        var p2 = new CameraPoseSnapshot(1, 0, 0, 0, 0, 0, 1, 1280, 720, 1920, 1080);
        var pSnap = new CameraPoseSnapshot(1, 0, 0, 0, 0, 0, -1, 1280, 720, 1920, 1080);

        Assert.True(tracker.AdvanceFrame(p1, 16.6f, false, out _, out _));
        Assert.False(tracker.AdvanceFrame(p2, 16.6f, false, out _, out _));
        Assert.True(tracker.AdvanceFrame(pSnap, 16.6f, false, out _, out _)); // 180 deg snap
        Assert.True(tracker.AdvanceFrame(pSnap, 350.0f, false, out _, out _)); // >250ms hitch
    }

    [Fact]
    public void ResolutionPlanner_HandlesCustomOutputAndAllPresets()
    {
        foreach (UpscaleQualityMode mode in new[]
                 {
                     UpscaleQualityMode.Off,
                     UpscaleQualityMode.NativeAA,
                     UpscaleQualityMode.Quality,
                     UpscaleQualityMode.Balanced,
                     UpscaleQualityMode.Performance,
                     UpscaleQualityMode.UltraPerformance,
                     UpscaleQualityMode.Custom
                 })
        {
            var plan = ResolutionPlanner.ComputePlan(
                1920, 1080,
                OutputResolutionMode.Custom, 3840, 2160,
                superResolutionEnabled: true,
                qualityMode: mode,
                customScaleRatio: 1.85f,
                controlMode: ResolutionControlMode.SomniumOwned,
                externalResolutionModPresent: false);

            Assert.True(plan.IsValid);
            Assert.Equal(3840, plan.OutputWidth);
            Assert.Equal(2160, plan.OutputHeight);
            Assert.Equal(0, plan.RenderWidth % 2);
            Assert.Equal(0, plan.RenderHeight % 2);
            Assert.InRange(plan.RenderWidth, ResolutionPlanner.MinWidth, 3840);
            Assert.InRange(plan.RenderHeight, ResolutionPlanner.MinDimension, 2160);
        }
    }
}
