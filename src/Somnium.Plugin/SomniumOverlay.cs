using Somnium.Core;
using UnityEngine;
using UnityEngine.InputSystem;

namespace Somnium.Plugin;

internal sealed class SomniumOverlay
{
    private readonly NativeBridge _native;
    private readonly SomniumHdrpPipeline _pipeline;
    private readonly SomniumConfig _config;
    private readonly CompatibilityPopup _popup;
    private readonly PresentationMonitor _output = new();

    private GUIStyle? _boxStyle;
    private GUIStyle? _textStyle;
    private SomniumRuntimeStatus _cachedStatus;
    private int _lastSampleFrame;
    private float _lastSampleTime;
    private float _renderFps;
    private float _nextStatusPollTime;
    private string _cachedOverlayText = string.Empty;
    private static readonly Rect OverlayRect = new(12f, 12f, 600f, 138f);
    private static readonly Rect OverlayTextRect = new(22f, 18f, 580f, 126f);

    public SomniumOverlay(NativeBridge native, SomniumHdrpPipeline pipeline, SomniumConfig config)
    {
        _native = native;
        _pipeline = pipeline;
        _config = config;
        _popup = new CompatibilityPopup(config);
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
            // Count game frames even when native presentation bypasses both FSR passes.
            float now = Time.realtimeSinceStartup;
            if (_lastSampleTime > 0 && now > _lastSampleTime)
                _renderFps = (Time.frameCount - _lastSampleFrame) / (now - _lastSampleTime);
            _lastSampleFrame = Time.frameCount;
            _lastSampleTime = now;
            bool valid = _native.TryGetRuntimeStatus(out _cachedStatus);
            _output.Observe(now, valid && Application.isFocused, _cachedStatus);
            if (valid || _native.Setup != ProxySetup.None)
                _popup.Observe(_cachedStatus, _native.Setup);
            if (_config.OverlayEnabled.Value)
            {
                _cachedOverlayText = BuildOverlayText();
            }
        }
    }

    public void Dispose() => _popup.Dispose();

    public void OnGui()
    {
        DrawTelemetry();
        _popup.Draw();
    }

    private void DrawTelemetry()
    {
        if (!_config.OverlayEnabled.Value)
            return;

        if (Event.current == null || Event.current.type != EventType.Repaint)
            return;

        EnsureStyles();
        if (string.IsNullOrEmpty(_cachedOverlayText))
        {
            _cachedOverlayText = BuildOverlayText();
        }

        GUI.Box(OverlayRect, GUIContent.none, _boxStyle);
        GUI.Label(OverlayTextRect, _cachedOverlayText, _textStyle);
    }

    private string BuildOverlayText()
    {
        if (_pipeline.RenderFailure != null)
            return _config.UseChinese
                ? "Somnium 已停用，已恢复游戏画面。重启游戏后重试。"
                : "Somnium disabled. Using game rendering. Restart to retry.";

        var flags = (SomniumStatusFlags)_cachedStatus.StatusFlags;

        string swapDims = _cachedStatus.SwapChainWidth > 0 && _cachedStatus.SwapChainHeight > 0
            ? $" ({_cachedStatus.SwapChainWidth}x{_cachedStatus.SwapChainHeight})"
            : string.Empty;

        string backend;
        if (flags.HasFlag(SomniumStatusFlags.D3D11On12Ready))
        {
            backend = $"D3D11On12 -> DX12{swapDims}";
        }
        else if (flags.HasFlag(SomniumStatusFlags.D3D12SwapChainReady) || flags.HasFlag(SomniumStatusFlags.FsrFrameGenReady))
        {
            backend = $"Native D3D11 + Sidecar DX12 FG{swapDims}";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrUpscalerReady))
        {
            backend = "Native D3D11 + Sidecar DX12 SR";
        }
        else
        {
            backend = "Native D3D11 (Sidecar Standby)";
        }

        string srLine;
        if (!_config.Enabled.Value || !_config.SuperResolutionEnabled.Value || _config.QualityMode.Value == UpscaleQualityMode.Off)
        {
            srLine = "SR: OFF";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrUpscalerReady))
        {
            string versionTag = _cachedStatus.FsrUpscalerVersionMajor >= 4
                ? $"{_cachedStatus.FsrUpscalerVersionMajor}.{_cachedStatus.FsrUpscalerVersionMinor}.{_cachedStatus.FsrUpscalerVersionPatch} ML"
                : $"{_cachedStatus.FsrUpscalerVersionMajor}.{_cachedStatus.FsrUpscalerVersionMinor}.{_cachedStatus.FsrUpscalerVersionPatch}";
            if (flags.HasFlag(SomniumStatusFlags.UpscaleFallback))
            {
                versionTag += " (Fallback)";
            }

            srLine = $"SR: FSR {versionTag} " +
                     $"[{_config.QualityMode.Value}] {_pipeline.ActiveRenderWidth}x{_pipeline.ActiveRenderHeight} -> {_pipeline.ActiveOutputWidth}x{_pipeline.ActiveOutputHeight} " +
                     $"({_cachedStatus.LastUpscaleGpuMs:0.00}ms)";
        }
        else
        {
            string requested = _config.FsrProvider.Value == FsrProviderMode.Fsr4Experimental ? "FSR4 ML" : "FSR3";
            srLine = $"SR: Standby [{requested} / {_config.QualityMode.Value}]";
        }

        string fgLine;
        if (_pipeline.PendingRestart == FrameGenerationRestart.EnableGeneration)
        {
            fgLine = "FG: OFF (restart to enable)";
        }
        else if (_pipeline.PendingRestart == FrameGenerationRestart.RestoreDirectOutput)
        {
            fgLine = "FG: OFF (restart for native DX11 output)";
        }
        else if (!_config.Enabled.Value || !_config.FrameGenerationEnabled.Value)
        {
            fgLine = "FG: OFF";
        }
        else if (_output.Stalled || !Application.isFocused)
        {
            fgLine = "FG: Paused";
        }
        else if (_output.Generating)
        {
            fgLine = $"FG: FSR3 {_cachedStatus.FsrFrameGenVersionMajor}.{_cachedStatus.FsrFrameGenVersionMinor}.{_cachedStatus.FsrFrameGenVersionPatch} ACTIVE " +
                     $"({_config.FrameGenUiMode.Value}) | Gen:{_cachedStatus.InterpolatedPresentCount}";
        }
        else if (flags.HasFlag(SomniumStatusFlags.FsrFrameGenReady))
        {
            if (_pipeline.IsFrameGenBypassedInMenu)
                fgLine = _pipeline.IsPauseMenuOpen ? "FG: Pause Menu Bypass" : "FG: Menu Bypass";
            else
                fgLine = "FG: Armed (Warming)";
        }
        else
        {
            fgLine = "FG: Unavailable (Needs Proxy + FFX DLL)";
        }

        string al2Line;
        if (!_config.Enabled.Value || !_config.AntiLag2Enabled.Value)
        {
            al2Line = "Anti-Lag 2: OFF";
        }
        else if (!flags.HasFlag(SomniumStatusFlags.AntiLag2Supported))
        {
            al2Line = "Anti-Lag 2: Not Supported (Non-AMD or Proxy Off)";
        }
        else if (flags.HasFlag(SomniumStatusFlags.AntiLag2Active))
        {
            string cap = _config.AntiLag2MaxFps.Value > 0 ? $"Cap {_config.AntiLag2MaxFps.Value}" :
                QualitySettings.vSyncCount > 0 ? "VSync" :
                Application.targetFrameRate > 0 ? $"Game cap {Application.targetFrameRate}" : "Uncapped";
            al2Line = $"Anti-Lag 2: ACTIVE ({cap})";
        }
        else
        {
            al2Line = "Anti-Lag 2: Standby";
        }

        string displayFpsText = _output.Presenting && !_output.Stalled && _cachedStatus.EffectivePresentedFps > 0.1f
            ? (_output.Generating
                ? $"Display (FG): {_cachedStatus.EffectivePresentedFps:0.0} FPS"
                : $"Display: {_cachedStatus.EffectivePresentedFps:0.0} FPS")
            : "Display: -- FPS";

        string fpsLine = _renderFps > 0 ? $"Render: {_renderFps:0.0} FPS ({1000f / _renderFps:0.0}ms)" : "Render: -- FPS";
        if (flags.HasFlag(SomniumStatusFlags.D3D12SwapChainReady))
            fpsLine += $" | {displayFpsText}";

        string diagLine = $"HUD: {_pipeline.ActiveHudTextureSummary} | MV:{(_pipeline.LastMotionVectorsEnabled ? "ON" : "OFF")} | SR Ok:{_cachedStatus.UpscaleDispatchCount} Fail:{_cachedStatus.UpscaleFailureCount}";

        return
            $"Somnium v{SomniumConstants.PluginVersion}  [{_config.OverlayToggleKey.Value}]\n" +
            $"Backend: {backend}\n" +
            $"{fpsLine}\n" +
            $"{srLine}\n" +
            $"{fgLine}\n" +
            $"{al2Line}\n" +
            $"{diagLine}";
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
