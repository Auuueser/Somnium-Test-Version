using System;

namespace Somnium.Core;

public readonly struct CameraPoseSnapshot
{
    public int CameraInstanceId { get; }
    public float PosX { get; }
    public float PosY { get; }
    public float PosZ { get; }
    public float FwdX { get; }
    public float FwdY { get; }
    public float FwdZ { get; }
    public int RenderWidth { get; }
    public int RenderHeight { get; }
    public int OutputWidth { get; }
    public int OutputHeight { get; }

    public CameraPoseSnapshot(
        int cameraInstanceId,
        float posX, float posY, float posZ,
        float fwdX, float fwdY, float fwdZ,
        int renderWidth, int renderHeight,
        int outputWidth, int outputHeight)
    {
        CameraInstanceId = cameraInstanceId;
        PosX = posX;
        PosY = posY;
        PosZ = posZ;
        FwdX = fwdX;
        FwdY = fwdY;
        FwdZ = fwdZ;
        RenderWidth = renderWidth;
        RenderHeight = renderHeight;
        OutputWidth = outputWidth;
        OutputHeight = outputHeight;
    }
}

public sealed class FrameStateTracker
{
    // Thresholds for detecting camera teleports / cuts that require FSR temporal reset
    public const float TeleportDistanceSquaredThreshold = 25.0f; // 5 meters in one frame
    public const float MinForwardDotProductThreshold = 0.25f;    // ~75 deg instant snap
    public const float MaxNormalDeltaMs = 250.0f;

    private bool _hasPrevious;
    private CameraPoseSnapshot _previous;
    private ulong _frameId;
    private int _jitterIndex;
    private float _smoothedDeltaMs = 16.6667f;

    public ulong FrameId => _frameId;
    public int JitterIndex => _jitterIndex;
    public float SmoothedFrameTimeMs => _smoothedDeltaMs;
    public float SmoothedRenderFps => _smoothedDeltaMs > 0.001f ? 1000.0f / _smoothedDeltaMs : 0f;

    public void ForceReset()
    {
        _hasPrevious = false;
        _jitterIndex = 0;
    }

    public bool AdvanceFrame(CameraPoseSnapshot current, float deltaMs, bool forceReset, out ulong frameId, out int jitterIndex)
    {
        _frameId++;
        frameId = _frameId;

        float clampedDelta = float.IsFinite(deltaMs) ? Math.Clamp(deltaMs, 0.1f, 1000.0f) : 16.6667f;
        _smoothedDeltaMs = _smoothedDeltaMs * 0.90f + clampedDelta * 0.10f;

        bool shouldReset = forceReset || !_hasPrevious || clampedDelta > MaxNormalDeltaMs;

        if (!shouldReset)
        {
            if (current.CameraInstanceId != _previous.CameraInstanceId ||
                current.RenderWidth != _previous.RenderWidth ||
                current.RenderHeight != _previous.RenderHeight ||
                current.OutputWidth != _previous.OutputWidth ||
                current.OutputHeight != _previous.OutputHeight)
            {
                shouldReset = true;
            }
            else
            {
                float dx = current.PosX - _previous.PosX;
                float dy = current.PosY - _previous.PosY;
                float dz = current.PosZ - _previous.PosZ;
                float distSq = dx * dx + dy * dy + dz * dz;

                float dot = current.FwdX * _previous.FwdX
                          + current.FwdY * _previous.FwdY
                          + current.FwdZ * _previous.FwdZ;

                if (distSq > TeleportDistanceSquaredThreshold || dot < MinForwardDotProductThreshold)
                {
                    shouldReset = true;
                }
            }
        }

        if (shouldReset)
        {
            _jitterIndex = 0;
        }
        else
        {
            _jitterIndex++;
        }

        jitterIndex = _jitterIndex;
        _previous = current;
        _hasPrevious = true;
        return shouldReset;
    }

    /// <summary>
    /// Standard Halton sequence fallback (used if native ffxQuery jitter is unavailable).
    /// Returns subpixel jitter in [-0.5, 0.5].
    /// </summary>
    public static void ComputeHaltonJitter(int index, int phaseCount, out float jitterX, out float jitterY)
    {
        int phases = Math.Max(phaseCount, 8);
        int sampleIndex = (index % phases) + 1;
        jitterX = Halton(sampleIndex, 2) - 0.5f;
        jitterY = Halton(sampleIndex, 3) - 0.5f;
    }

    public static int ComputeRecommendedJitterPhaseCount(int renderWidth, int displayWidth)
    {
        if (renderWidth <= 0 || displayWidth <= 0)
            return 8;
        float ratio = (float)displayWidth / renderWidth;
        return Math.Max(8, (int)Math.Ceiling(8.0f * ratio * ratio));
    }

    private static float Halton(int index, int baseValue)
    {
        float f = 1.0f;
        float result = 0.0f;
        int current = index;
        while (current > 0)
        {
            f /= baseValue;
            result += f * (current % baseValue);
            current /= baseValue;
        }
        return result;
    }
}
