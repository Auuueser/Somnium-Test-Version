using System;

namespace Somnium.Core;

public sealed class SomniumSettings
{
    public bool Enabled { get; set; } = true;
    public bool GameFrameRateLimit { get; set; } = false;

    // Super Resolution (FSR 3.1.6 / experimental FSR 4.1.2 ML)
    public bool SuperResolutionEnabled { get; set; } = true;
    public FsrProviderMode FsrProvider { get; set; } = FsrProviderMode.Fsr3;
    public UpscaleQualityMode QualityMode { get; set; } = UpscaleQualityMode.Quality;
    public float CustomScaleRatio { get; set; } = 1.5f;
    public bool SharpnessEnabled { get; set; } = true;
    public float Sharpness { get; set; } = 0.15f;
    public bool AutoReactiveMaskEnabled { get; set; } = false;
    public bool WorldTextFilteringEnabled { get; set; } = true;

    // Resolution ownership
    public ResolutionControlMode ResolutionControl { get; set; } = ResolutionControlMode.SomniumOwned;
    public OutputResolutionMode OutputMode { get; set; } = OutputResolutionMode.Auto;
    public int CustomOutputWidth { get; set; } = 2560;
    public int CustomOutputHeight { get; set; } = 1440;

    // Frame Generation (FSR 3)
    public bool FrameGenerationEnabled { get; set; } = true;
    public FrameGenUiMode FrameGenUiMode { get; set; } = FrameGenUiMode.HudLess;
    public const bool DefaultFrameGenAsyncCompute = false;
    public bool FrameGenAsyncCompute { get; set; } = DefaultFrameGenAsyncCompute;
    public bool FrameGenBypassInMenus { get; set; } = true;
    public FrameGenDebugViewMode FrameGenDebugView { get; set; } = FrameGenDebugViewMode.None;

    // AMD Anti-Lag 2
    public bool AntiLag2Enabled { get; set; } = true;
    public int AntiLag2MaxFps { get; set; } = 0; // 0 = unlimited

    // Diagnostics & Overlay
    public bool OverlayEnabled { get; set; } = true;
    public bool VerboseLogging { get; set; } = false;

    public float ClampedSharpness => Math.Clamp(Sharpness, 0.0f, 1.0f);
    public uint ClampedMaxFps => (uint)Math.Clamp(AntiLag2MaxFps, 0, 1000);
}
