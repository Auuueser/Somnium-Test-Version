using Somnium.Core;
using UnityEngine;
using UnityEngine.InputSystem;

namespace Somnium.Plugin;

internal sealed class SomniumOverlay
{
    private readonly NativeBridge _native;
    private readonly SomniumHdrpPipeline _pipeline;
    private readonly SomniumConfig _config;

    private GUIStyle? _boxStyle;
    private GUIStyle? _textStyle;
    private SomniumRuntimeStatus _cachedStatus;
    private float _nextStatusPollTime;

    public SomniumOverlay(NativeBridge native, SomniumHdrpPipeline pipeline, SomniumConfig config)
    {
        _native = native;
        _pipeline = pipeline;
        _config = config;
    }

    public void OnUpdate()
    {
        Keyboard? kb = Keyboard.current;
        Key toggleKey = _config.OverlayToggleKey.Value;
        if (kb != null && toggleKey != Key.None && kb[toggleKey].wasPressedThisFrame)
        {
            _config.OverlayEnabled.Value = !_config.OverlayEnabled.Value;
        }

        if (Time.unscaledTime >= _nextStatusPollTime)
        {
            _nextStatusPollTime = Time.unscaledTime + 0.25f;
            _native.TryGetRuntimeStatus(out _cachedStatus);
        }
    }

    public void OnGui()
    {
        if (!_config.OverlayEnabled.Value)
            return;

        EnsureStyles();
        var flags = (SomniumStatusFlags)_cachedStatus.StatusFlags;

        string backend = flags.HasFlag(SomniumStatusFlags.D3D11On12Ready)
            ? $"D3D11On12 -> DX12 ({_cachedStatus.SwapChainWidth}x{_cachedStatus.SwapChainHeight})"
            : "Native D3D11 (Proxy Inactive)";

        string srLine;
        if (!_config.Enabled.Value || !_config.SuperResolutionEnabled.Value || _config.QualityMode.Value == UpscaleQualityMode.Off)
        {
            srLine = "SR: OFF";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrUpscalerReady))
        {
            srLine = $"SR: FSR {_cachedStatus.FsrUpscalerVersionMajor}.{_cachedStatus.FsrUpscalerVersionMinor}.{_cachedStatus.FsrUpscalerVersionPatch} " +
                     $"[{_config.QualityMode.Value}] {_pipeline.ActiveRenderWidth}x{_pipeline.ActiveRenderHeight} -> {_pipeline.ActiveOutputWidth}x{_pipeline.ActiveOutputHeight} " +
                     $"({_cachedStatus.LastUpscaleGpuMs:0.00}ms)";
        }
        else
        {
            srLine = $"SR: Standby [{_config.QualityMode.Value}]";
        }

        string fgLine;
        if (!_config.Enabled.Value || !_config.FrameGenerationEnabled.Value)
        {
            fgLine = "FG: OFF";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrFrameGenActive))
        {
            fgLine = $"FG: FSR3 {_cachedStatus.FsrFrameGenVersionMajor}.{_cachedStatus.FsrFrameGenVersionMinor}.{_cachedStatus.FsrFrameGenVersionPatch} ACTIVE " +
                     $"({_config.FrameGenUiMode.Value}) | Gen:{_cachedStatus.InterpolatedPresentCount}";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrFrameGenReady))
        {
            fgLine = _pipeline.IsGameplayCameraActive ? "FG: Armed (Warming)" : "FG: Menu Bypass";
        }
        else
        {
            fgLine = "FG: Unavailable (Needs Proxy + FFX DLL)";
        }

        string al2Line;
        if (!flags.HasFlag(SomniumStatusFlags.AntiLag2Supported))
        {
            al2Line = "Anti-Lag 2: Not Supported (Non-AMD or Proxy Off)";
        }
        else if (flags.HasFlag(SomniumStatusFlags.AntiLag2Active))
        {
            string cap = _config.AntiLag2MaxFps.Value > 0 ? $"Cap {_config.AntiLag2MaxFps.Value}" : "Uncapped";
            al2Line = $"Anti-Lag 2: ACTIVE ({cap})";
        }
        else
        {
            al2Line = "Anti-Lag 2: OFF";
        }

        string fpsLine = $"Render: {_pipeline.SmoothedRenderFps:0.0} FPS ({_pipeline.SmoothedFrameTimeMs:0.0}ms) | " +
                         $"Display: {_cachedStatus.EffectivePresentedFps:0.0} FPS";

        string diagLine = $"HUD: {_pipeline.ActiveHudTextureSummary} | MV:{(_pipeline.LastMotionVectorsEnabled ? "ON" : "OFF")} | SR Ok:{_cachedStatus.UpscaleDispatchCount} Fail:{_cachedStatus.UpscaleFailureCount}";

        string text =
            $"Somnium v{SomniumConstants.PluginVersion}  [{_config.OverlayToggleKey.Value}]\n" +
            $"Backend: {backend}\n" +
            $"{fpsLine}\n" +
            $"{srLine}\n" +
            $"{fgLine}\n" +
            $"{al2Line}\n" +
            $"{diagLine}";

        var rect = new Rect(12f, 12f, 560f, 136f);
        GUI.Box(rect, GUIContent.none, _boxStyle);
        GUI.Label(new Rect(rect.x + 10f, rect.y + 6f, rect.width - 20f, rect.height - 12f), text, _textStyle);
    }

    private void EnsureStyles()
    {
        if (_boxStyle != null && _textStyle != null)
            return;

        var bgTex = new Texture2D(1, 1);
        bgTex.SetPixel(0, 0, new Color(0.05f, 0.07f, 0.10f, 0.78f));
        bgTex.Apply();

        _boxStyle = new GUIStyle(GUI.skin.box)
        {
            normal = { background = bgTex }
        };

        _textStyle = new GUIStyle(GUI.skin.label)
        {
            fontSize = 13,
            richText = false,
            normal = { textColor = new Color(0.90f, 0.96f, 1.0f, 1.0f) }
        };
    }
}
