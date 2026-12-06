using System;

namespace Somnium.Core;

/// <summary>
/// Pure mathematical helpers for Unity HDRP 14 + AMD FidelityFX FSR 3.1 integration.
/// Kept in Somnium.Core so every coordinate convention and safety clamp is unit-tested.
/// </summary>
public static class HdrpUpscaleMath
{
    public const float MinPreExposure = 0.35f;
    public const float MaxPreExposure = 2.0f;
    public const float MinMipBias = -3.0f;
    public const float MaxMipBias = 0.0f;

    /// <summary>
    /// Converts FSR pixel-space jitter offsets (jitterX, jitterY in [-0.5, 0.5], top-left texture origin)
    /// into OpenGL clip-space translation elements (m03, m13) for left-multiplying Unity's camera.projectionMatrix.
    ///
    /// On D3D11/D3D12 (uvStartsAtTop = true), Unity's GL.GetGPUProjectionMatrix(proj, renderIntoTexture: true)
    /// negates row 1 (Y flip), so OpenGL clip-space m13 = +2*jy/H becomes D3D11 clip-space -2*jy/H,
    /// shifting D3D11 texture-space pixel Y by +jy (matching FSR's jitterOffset.y and HDRP DLSSPass).
    /// On OpenGL (uvStartsAtTop = false), row 1 is not negated, so m13 = -2*jy/H.
    /// </summary>
    public static void ComputeProjectionJitterOffset(
        float jitterPixelX,
        float jitterPixelY,
        int renderWidth,
        int renderHeight,
        bool uvStartsAtTop,
        out float projOffsetX,
        out float projOffsetY)
    {
        if (renderWidth <= 0 || renderHeight <= 0 ||
            !float.IsFinite(jitterPixelX) || !float.IsFinite(jitterPixelY))
        {
            projOffsetX = 0f;
            projOffsetY = 0f;
            return;
        }

        projOffsetX = (2.0f * jitterPixelX) / renderWidth;
        projOffsetY = ((uvStartsAtTop ? 2.0f : -2.0f) * jitterPixelY) / renderHeight;
    }

    /// <summary>
    /// Converts Unity HDRP UV-space motion vectors (currentUV - previousUV) into FSR pixel-space
    /// motion vectors pointing from current pixel to previous-frame pixel position.
    /// Matches HDRP 14 DLSSPass (-inputWidth, -inputHeight).
    /// </summary>
    public static void ComputeMotionVectorScale(
        int renderWidth,
        int renderHeight,
        out float mvScaleX,
        out float mvScaleY)
    {
        mvScaleX = renderWidth > 0 ? -renderWidth : 0f;
        mvScaleY = renderHeight > 0 ? -renderHeight : 0f;
    }

    /// <summary>
    /// Normalizes HDRP's GPU-readback exposure multiplier into HDRP 14's official upscaler safety range [0.35, 2.0].
    /// </summary>
    public static float NormalizePreExposure(float rawExposure)
    {
        if (!float.IsFinite(rawExposure) || rawExposure <= 0f)
            return 1.0f;

        return Math.Clamp(rawExposure, MinPreExposure, MaxPreExposure);
    }

    /// <summary>
    /// Computes HDRP 14's texture LOD mip bias (matching DynamicResolutionHandler.CalculateMipBias):
    /// log2(render / display), clamped to [-3, 0]. Avoids the extra -1.0 offset that aliases distant thin edges/text.
    /// </summary>
    public static float ComputeAmdMipBias(int renderWidth, int renderHeight, int displayWidth, int displayHeight)
    {
        if (renderWidth <= 0 || renderHeight <= 0 || displayWidth <= 0 || displayHeight <= 0)
            return 0f;

        float ratioX = (float)renderWidth / displayWidth;
        float ratioY = (float)renderHeight / displayHeight;
        float scale = Math.Clamp(Math.Min(ratioX, ratioY), 0.25f, 1.0f);
        float bias = (float)Math.Log(scale, 2.0);
        return Math.Clamp(bias, MinMipBias, MaxMipBias);
    }

    /// <summary>
    /// Determines whether FSR 3 Frame Generation should actively interpolate on the current frame.
    /// When bypassInMenus is enabled, both main-menu (no gameplay camera) and in-game ESC quick menu bypass FG cleanly.
    /// </summary>
    public static bool ShouldRunFrameGeneration(
        bool modEnabled,
        bool fgEnabled,
        bool bypassInMenus,
        bool gameplayCameraActive,
        bool pauseMenuOpen)
    {
        if (!modEnabled || !fgEnabled)
            return false;

        if (!bypassInMenus)
            return true;

        return gameplayCameraActive && !pauseMenuOpen;
    }
}
