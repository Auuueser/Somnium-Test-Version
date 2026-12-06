using System;

namespace Somnium.Core;

public readonly struct ResolutionPlan : IEquatable<ResolutionPlan>
{
    public int RenderWidth { get; }
    public int RenderHeight { get; }
    public int OutputWidth { get; }
    public int OutputHeight { get; }
    public float ScaleRatio { get; }
    public bool ShouldResizeGameplayTexture { get; }

    public ResolutionPlan(
        int renderWidth,
        int renderHeight,
        int outputWidth,
        int outputHeight,
        float scaleRatio,
        bool shouldResizeGameplayTexture)
    {
        RenderWidth = renderWidth;
        RenderHeight = renderHeight;
        OutputWidth = outputWidth;
        OutputHeight = outputHeight;
        ScaleRatio = scaleRatio;
        ShouldResizeGameplayTexture = shouldResizeGameplayTexture;
    }

    public bool IsValid => RenderWidth >= ResolutionPlanner.MinDimension
        && RenderHeight >= ResolutionPlanner.MinDimension
        && OutputWidth >= RenderWidth
        && OutputHeight >= RenderHeight;

    public bool Equals(ResolutionPlan other) =>
        RenderWidth == other.RenderWidth &&
        RenderHeight == other.RenderHeight &&
        OutputWidth == other.OutputWidth &&
        OutputHeight == other.OutputHeight &&
        ShouldResizeGameplayTexture == other.ShouldResizeGameplayTexture &&
        Math.Abs(ScaleRatio - other.ScaleRatio) < 0.0001f;

    public override bool Equals(object? obj) => obj is ResolutionPlan other && Equals(other);

    public override int GetHashCode() =>
        HashCode.Combine(RenderWidth, RenderHeight, OutputWidth, OutputHeight, ShouldResizeGameplayTexture);

    public override string ToString() =>
        $"{RenderWidth}x{RenderHeight} -> {OutputWidth}x{OutputHeight} (ratio={ScaleRatio:0.00}x, own={ShouldResizeGameplayTexture})";
}

public static class ResolutionPlanner
{
    public const int MinDimension = 180;
    public const int MinWidth = 320;
    public const int MaxWidth = 7680;
    public const int MaxHeight = 4320;

    public static int AlignEven(int value, int min, int max)
    {
        int clamped = Math.Clamp(value, min, max);
        int even = clamped & ~1;
        return Math.Max(min, even);
    }

    public static ResolutionPlan ComputePlan(
        int displayWidth,
        int displayHeight,
        OutputResolutionMode outputMode,
        int customOutputWidth,
        int customOutputHeight,
        bool superResolutionEnabled,
        UpscaleQualityMode qualityMode,
        float customScaleRatio,
        ResolutionControlMode controlMode,
        bool externalResolutionModPresent)
    {
        int rawOutW = outputMode == OutputResolutionMode.Custom && customOutputWidth >= MinWidth
            ? customOutputWidth
            : displayWidth;
        int rawOutH = outputMode == OutputResolutionMode.Custom && customOutputHeight >= MinDimension
            ? customOutputHeight
            : displayHeight;

        int outW = AlignEven(Math.Max(rawOutW, MinWidth), MinWidth, MaxWidth);
        int outH = AlignEven(Math.Max(rawOutH, MinDimension), MinDimension, MaxHeight);

        bool shouldResize = controlMode switch
        {
            ResolutionControlMode.SomniumOwned => true,
            ResolutionControlMode.ExternalModCompatible => !externalResolutionModPresent,
            ResolutionControlMode.ObserveOnly => false,
            _ => false
        };

        float ratio = superResolutionEnabled && qualityMode != UpscaleQualityMode.Off
            ? UpscaleQualityRatios.GetScaleRatio(qualityMode, customScaleRatio)
            : 1.0f;

        if (!shouldResize)
        {
            // When not owning the render texture, render dimensions are observed from the camera at runtime.
            return new ResolutionPlan(outW, outH, outW, outH, ratio, false);
        }

        int renderW = AlignEven((int)Math.Round(outW / ratio), MinWidth, outW);
        int renderH = AlignEven((int)Math.Round(outH / ratio), MinDimension, outH);

        return new ResolutionPlan(renderW, renderH, outW, outH, ratio, true);
    }
}
