using System;

namespace Somnium.Core;

public enum UpscaleQualityMode
{
    Off = 0,
    NativeAA = 1,
    Quality = 2,
    Balanced = 3,
    Performance = 4,
    UltraPerformance = 5,
    Custom = 6
}

public enum FsrProviderMode
{
    /// <summary>
    /// Default AMD FidelityFX FSR 3.1.6 analytical upscaler (works across all DX12 GPUs).
    /// </summary>
    Fsr3 = 0,

    /// <summary>
    /// Experimental AMD FidelityFX FSR 4.1.2 ML upscaler (requires RDNA 3/4 + AMD SDK 2.4.0+; auto-falls back to FSR 3.1.6 if unsupported).
    /// </summary>
    Fsr4Experimental = 1
}

public enum OutputResolutionMode
{
    Auto = 0,
    Custom = 1
}

public enum ResolutionControlMode
{
    /// <summary>
    /// Somnium directly owns gameplay camera render resolution (no FixCameraResolution/HDLethalCompany required).
    /// </summary>
    SomniumOwned = 0,

    /// <summary>
    /// Respects external resolution mods when present (keeps their render resolution, runs NativeAA/FG/Anti-Lag 2).
    /// </summary>
    ExternalModCompatible = 1,

    /// <summary>
    /// Do not modify camera render textures at all (diagnostic / bypass mode).
    /// </summary>
    ObserveOnly = 2
}

public enum FrameGenUiMode
{
    /// <summary>
    /// Feed clean HUD-less world color texture to FSR 3 FG so crosshairs/HUD stay crisp without ghosting.
    /// </summary>
    HudLess = 0,

    /// <summary>
    /// Interpolate the final composited backbuffer directly.
    /// </summary>
    BackbufferOnly = 1
}

public enum FrameGenDebugViewMode
{
    None = 0,
    TearLines = 1,
    ResetIndicator = 2,
    PacingOverlay = 3,
    FullDebugView = 4
}

public static class UpscaleQualityRatios
{
    public const float MinCustomRatio = 1.0f;
    public const float MaxCustomRatio = 3.0f;

    public static float GetScaleRatio(UpscaleQualityMode mode, float customRatio = 1.5f)
    {
        return mode switch
        {
            UpscaleQualityMode.Off => 1.0f,
            UpscaleQualityMode.NativeAA => 1.0f,
            UpscaleQualityMode.Quality => 1.5f,
            UpscaleQualityMode.Balanced => 1.7f,
            UpscaleQualityMode.Performance => 2.0f,
            UpscaleQualityMode.UltraPerformance => 3.0f,
            UpscaleQualityMode.Custom => Math.Clamp(customRatio, MinCustomRatio, MaxCustomRatio),
            _ => 1.5f
        };
    }
}
