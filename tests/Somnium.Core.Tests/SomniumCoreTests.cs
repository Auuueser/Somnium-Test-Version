using System;
using System.Runtime.InteropServices;
using Somnium.Core;
using Xunit;

namespace Somnium.Core.Tests;

public class ResolutionPlannerTests
{
    [Theory]
    [InlineData(UpscaleQualityMode.Quality, 1706, 960)]
    [InlineData(UpscaleQualityMode.NativeAA, 2560, 1440)]
    [InlineData(UpscaleQualityMode.Off, 2560, 1440)]
    public void DefaultControl_KeepsPriorityWithOtherResolutionMods(UpscaleQualityMode mode, int width, int height)
    {
        var settings = new SomniumSettings();
        var plan = ResolutionPlanner.ComputePlan(2560, 1440, OutputResolutionMode.Auto, 0, 0,
            true, mode, 1.5f, settings.ResolutionControl, externalResolutionModPresent: true);

        Assert.True(plan.ShouldResizeGameplayTexture);
        Assert.Equal(width, plan.RenderWidth);
        Assert.Equal(height, plan.RenderHeight);
    }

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
    public void FramePayloadRawBytesMatchNativeMarshalling()
    {
        // StageSubmission writes the unmanaged value straight into the ring.
        // Distinct values across the payload catch width, padding and offset changes.
        var frames = new SomniumFrameSubmission[1];
        var raw = MemoryMarshal.AsBytes(frames.AsSpan());
        Assert.Equal(Marshal.SizeOf<SomniumFrameSubmission>(), raw.Length);
        for (int i = 0; i < raw.Length; ++i)
            raw[i] = (byte)(i + 1);
        var marshalled = new byte[raw.Length];
        var ptr = Marshal.AllocHGlobal(raw.Length);
        try
        {
            Marshal.StructureToPtr(frames[0], ptr, false);
            Marshal.Copy(ptr, marshalled, 0, raw.Length);
            Assert.Equal(raw.ToArray(), marshalled);
        }
        finally
        {
            Marshal.FreeHGlobal(ptr);
        }
    }

    [Fact]
    public void AbiStructSizes_AreDeterministicAndNonZero()
    {
        int submissionSize = Marshal.SizeOf<SomniumFrameSubmission>();
        int statusSize = Marshal.SizeOf<SomniumRuntimeStatus>();

        Assert.Equal(176, submissionSize);
        Assert.Equal(112, statusSize);
    }

    [Fact]
    public void PreferFsr4Flag_UsesDistinctBit14AndMatchesFsrProviderDefaults()
    {
        // Bits 0..13 are already allocated (1u << 9 is MotionVectorsJittered); PreferFsr4 must be bit 14 without collisions.
        Assert.Equal(1u << 9, (uint)SomniumFrameFlags.MotionVectorsJittered);
        Assert.Equal(1u << 14, (uint)SomniumFrameFlags.PreferFsr4);
        Assert.Equal(1u << 15, (uint)SomniumFrameFlags.DeferCopyBack);

        SomniumFrameFlags existingMask =
            SomniumFrameFlags.ResetHistory |
            SomniumFrameFlags.EnableSharpening |
            SomniumFrameFlags.EnableAutoReactive |
            SomniumFrameFlags.EnableFrameGeneration |
            SomniumFrameFlags.FrameGenHudLess |
            SomniumFrameFlags.FrameGenAsyncCompute |
            SomniumFrameFlags.EnableAntiLag2 |
            SomniumFrameFlags.DepthInverted |
            SomniumFrameFlags.DepthInfinite |
            SomniumFrameFlags.MotionVectorsJittered |
            SomniumFrameFlags.FgDebugTearLines |
            SomniumFrameFlags.FgDebugResetIndicator |
            SomniumFrameFlags.FgDebugPacing |
            SomniumFrameFlags.FgDebugView;

        Assert.Equal(0u, (uint)(existingMask & SomniumFrameFlags.PreferFsr4));

        var sub = new SomniumFrameSubmission { Flags = (uint)SomniumFrameFlags.PreferFsr4 };
        Assert.Equal(1u << 14, sub.Flags);

        var defaults = new SomniumSettings();
        Assert.Equal(FsrProviderMode.Fsr3, defaults.FsrProvider);
        Assert.Equal(0, (int)FsrProviderMode.Fsr3);
        Assert.Equal(1, (int)FsrProviderMode.Fsr4Experimental);
        Assert.False(defaults.AutoReactiveMaskEnabled);
        Assert.Equal(0.15f, defaults.Sharpness);
        Assert.True(defaults.WorldTextFilteringEnabled);

        Assert.Contains("3.1.6", SomniumLocalization.FsrProviderDescription(useChinese: false));
        Assert.Contains("4.1.2", SomniumLocalization.FsrProviderDescription(useChinese: false));
        Assert.Contains("3.1.6", SomniumLocalization.FsrProviderDescription(useChinese: true));
        Assert.Contains("4.1.2", SomniumLocalization.FsrProviderDescription(useChinese: true));
        Assert.False(string.IsNullOrWhiteSpace(SomniumLocalization.WorldTextFilteringDescription(useChinese: true)));
        Assert.False(string.IsNullOrWhiteSpace(SomniumLocalization.WorldTextFilteringDescription(useChinese: false)));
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

public class HdrpUpscaleMathTests
{
    [Fact]
    public void ProjectionJitter_D3D11UvStartsAtTop_ShiftsTexturePixelByExactJitter()
    {
        const int width = 1706;
        const int height = 960;
        const float jx = 0.375f;
        const float jy = -0.25f;

        HdrpUpscaleMath.ComputeProjectionJitterOffset(
            jx, jy, width, height, uvStartsAtTop: true,
            out float m03, out float m13);

        // Simulate Unity D3D11 renderIntoTexture=true pipeline on center point (ndc_GL = 0, 0):
        // After jitterMat * proj: ndc_GL = (m03, m13)
        // After GL.GetGPUProjectionMatrix(..., renderIntoTexture: true): row 1 is negated -> ndc_D3D = (m03, -m13)
        // D3D11 rasterizer: px = (1 + ndc_D3D.x) * W/2, py = (1 - ndc_D3D.y) * H/2
        float ndcD3dX = m03;
        float ndcD3dY = -m13;
        float deltaPx = ndcD3dX * (width * 0.5f);
        float deltaPy = -ndcD3dY * (height * 0.5f);

        Assert.InRange(System.Math.Abs(deltaPx - jx), 0f, 1e-4f);
        Assert.InRange(System.Math.Abs(deltaPy - jy), 0f, 1e-4f);
    }

    [Fact]
    public void ProjectionJitter_OpenGlUvStartsAtBottom_FlipsYOffsetSign()
    {
        HdrpUpscaleMath.ComputeProjectionJitterOffset(
            0.25f, 0.25f, 1706, 960, uvStartsAtTop: false,
            out float m03, out float m13);

        Assert.True(m03 > 0f);
        Assert.True(m13 < 0f);
    }

    [Fact]
    public void MotionVectorScale_MatchesHdrpCurrToPrevConvention()
    {
        HdrpUpscaleMath.ComputeMotionVectorScale(1706, 960, out float sx, out float sy);
        Assert.Equal(-1706f, sx);
        Assert.Equal(-960f, sy);
    }

    [Fact]
    public void PreExposure_ClampsToHdrp14SafeRangeAndHandlesInvalidValues()
    {
        Assert.Equal(1.0f, HdrpUpscaleMath.NormalizePreExposure(float.NaN));
        Assert.Equal(1.0f, HdrpUpscaleMath.NormalizePreExposure(float.PositiveInfinity));
        Assert.Equal(1.0f, HdrpUpscaleMath.NormalizePreExposure(0f));
        Assert.Equal(1.0f, HdrpUpscaleMath.NormalizePreExposure(-2f));
        Assert.Equal(HdrpUpscaleMath.MinPreExposure, HdrpUpscaleMath.NormalizePreExposure(0.05f));
        Assert.Equal(HdrpUpscaleMath.MaxPreExposure, HdrpUpscaleMath.NormalizePreExposure(8.0f));
        Assert.Equal(1.25f, HdrpUpscaleMath.NormalizePreExposure(1.25f));
    }

    [Fact]
    public void AmdMipBias_MatchesHdrpDynamicResolutionFormula()
    {
        float qualityBias = HdrpUpscaleMath.ComputeAmdMipBias(1706, 960, 2560, 1440);
        float nativeBias = HdrpUpscaleMath.ComputeAmdMipBias(2560, 1440, 2560, 1440);
        float ultraPerfBias = HdrpUpscaleMath.ComputeAmdMipBias(852, 480, 2560, 1440);

        Assert.InRange(qualityBias, -0.60f, -0.57f);
        Assert.InRange(nativeBias, -0.01f, 0.01f);
        Assert.InRange(ultraPerfBias, -1.60f, -1.57f);
    }

    [Fact]
    public void FrameGenBypass_BypassesMainMenuAndInGamePauseMenuWhenEnabled()
    {
        // Active gameplay -> FG runs
        Assert.True(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: true, fgEnabled: true, bypassInMenus: true, gameplayCameraActive: true, pauseMenuOpen: false));

        // Main menu (no gameplay camera) -> bypassed
        Assert.False(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: true, fgEnabled: true, bypassInMenus: true, gameplayCameraActive: false, pauseMenuOpen: false));

        // In-game ESC quick menu open -> bypassed
        Assert.False(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: true, fgEnabled: true, bypassInMenus: true, gameplayCameraActive: true, pauseMenuOpen: true));

        // Bypass disabled -> runs even when ESC menu open
        Assert.True(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: true, fgEnabled: true, bypassInMenus: false, gameplayCameraActive: true, pauseMenuOpen: true));

        // Mod or FG disabled -> never runs
        Assert.False(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: false, fgEnabled: true, bypassInMenus: false, gameplayCameraActive: true, pauseMenuOpen: false));
        Assert.False(HdrpUpscaleMath.ShouldRunFrameGeneration(
            modEnabled: true, fgEnabled: false, bypassInMenus: false, gameplayCameraActive: true, pauseMenuOpen: false));
    }
}
