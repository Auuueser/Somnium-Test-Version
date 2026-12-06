using System;
using BepInEx.Logging;
using Somnium.Core;
using UnityEngine;
using UnityEngine.Experimental.Rendering;
using UnityEngine.Rendering;
using UnityEngine.Rendering.HighDefinition;
using Object = UnityEngine.Object;

namespace Somnium.Plugin;

/// <summary>
/// Full HDRP 14 integration for Somnium using publicized Unity.RenderPipelines.HighDefinition.Runtime (zero reflection).
/// Handles:
///  1. Active gameplay camera discovery + automatic menu bypass
///  2. Halton subpixel projection jitter + AMD recommended texture LOD mip bias
///  3. BeforePreRefraction opaque capture (for FSR 3 auto-reactive mask)
///  4. BeforePostProcess FSR 3.1.x Super Resolution + FSR 3 FrameGen PrepareV2 dispatch
///  5. AfterPostProcess private HDRP UberPost tonemapping + HUD-less color submission + HUD RawImage presentation
/// </summary>
internal sealed class SomniumHdrpPipeline : IDisposable
{
    private const uint UberGroupSize = 8;
    private static readonly int DebugFlagsId = Shader.PropertyToID("_DebugFlags");
    private static readonly string[] DisabledUberKeywords =
    {
        "SCREEN_COORD_OVERRIDE",
        "CHROMATIC_ABERRATION",
        "VIGNETTE",
        "LENS_DISTORTION",
        "ENABLE_ALPHA",
        "GAMMA2_OUTPUT",
        "HDR_COLORSPACE_CONVERSION"
    };

    private readonly ManualLogSource _logger;
    private readonly NativeBridge _native;
    private readonly SomniumResolutionController _resController;
    private readonly SomniumHudPresenter _hudPresenter = new();
    private readonly FrameStateTracker _frameTracker = new();

    private SomniumSettings _settings = new();
    private GameObject? _volumeHost;
    private CustomPassVolume? _opaqueVolume;
    private CustomPassVolume? _upscaleVolume;
    private CustomPassVolume? _displayVolume;

    // Bound gameplay camera state (restored cleanly on switch/disable)
    private Camera? _boundCamera;
    private HDAdditionalCameraData? _boundCameraData;
    private HDAdditionalCameraData.AntialiasingMode _origAaMode;
    private float _origMipBias;
    private bool _origCustomRenderingSettings;
    private bool _origMvOverrideMask;
    private bool _origMvEnabled;
    private bool _cameraSettingsModified;
    private bool _lastMotionVectorsEnabled;
    private int _renderJitterStep;

    // Per-frame projection jitter backup
    private bool _jitterActiveThisFrame;
    private Matrix4x4 _savedProjection;
    private Matrix4x4 _savedNonJitteredProjection;
    private bool _savedTransparentJitter;
    private Vector2 _currentJitterPixels;

    // Staging & output textures
    private RenderTexture? _opaqueStage;
    private RenderTexture? _colorStage;
    private RenderTexture? _depthStage;
    private RenderTexture? _mvStage;
    private RenderTexture? _upscaleOutputRt;
    private RenderTexture? _uberInputStage;
    private RenderTexture? _uberOutputStage;
    private RenderTexture? _hudDisplayRt;
    private RenderTexture? _hudLessSrgbRt;

    // Private cloned HDRP UberPost compute shader
    private ComputeShader? _sourceUberCs;
    private ComputeShader? _clonedUberCs;
    private int _uberKernel = -1;
    private ConstantBuffer<ShaderVariablesGlobal>? _privateGlobalCb;

    // Frame handoff between BeforePostProcess and AfterPostProcess
    private ulong _lastDispatchedFrameId;
    private int _lastDispatchedUnityFrame = -1;
    private bool _dispatchedUpscaleThisFrame;
    private bool _hasOpaqueThisFrame;
    private int _opaqueCaptureUnityFrame = -1;
    private int _lastRenderW;
    private int _lastRenderH;
    private int _lastOutputW;
    private int _lastOutputH;
    private bool _loggedFirstCameraBind;
    private bool _loggedFirstUpscaleDispatch;
    private bool _loggedFirstDisplayTransform;
    private bool _disposed;

    public bool IsGameplayCameraActive => _boundCamera != null && _boundCamera.isActiveAndEnabled;
    public bool LastMotionVectorsEnabled => _lastMotionVectorsEnabled;
    public string ActiveHudTextureSummary
    {
        get
        {
            Texture? tex = HUDManager.Instance?.playerScreenTexture?.texture;
            return tex != null ? $"{tex.name} ({tex.width}x{tex.height})" : "none";
        }
    }
    public int ActiveRenderWidth => _lastRenderW;
    public int ActiveRenderHeight => _lastRenderH;
    public int ActiveOutputWidth => _lastOutputW;
    public int ActiveOutputHeight => _lastOutputH;
    public float SmoothedRenderFps => _frameTracker.SmoothedRenderFps;
    public float SmoothedFrameTimeMs => _frameTracker.SmoothedFrameTimeMs;

    public SomniumHdrpPipeline(
        ManualLogSource logger,
        NativeBridge native,
        SomniumResolutionController resController)
    {
        _logger = logger;
        _native = native;
        _resController = resController;
    }

    public void Install(SomniumSettings initialSettings)
    {
        _settings = initialSettings;
        EnsureCustomPassVolumes();

        RenderPipelineManager.beginCameraRendering += OnBeginCameraRendering;
        RenderPipelineManager.endCameraRendering += OnEndCameraRendering;
        _logger.LogInfo("Somnium HDRP 14 pipeline hooks installed.");
    }

    public void UpdateSettings(SomniumSettings settings)
    {
        _settings = settings;
        _frameTracker.ForceReset();

        if (!settings.Enabled)
        {
            RestoreCameraOverrides();
            _hudPresenter.Restore();
            _resController.Restore();
            _native.SetFrameGenerationState(false, SomniumFrameFlags.None);
            _native.AntiLag2Update(false, 0);
        }
        else
        {
            PushFrameGenUserState();
        }
    }

    /// <summary>
    /// Called every frame at earliest Update before input polling.
    /// </summary>
    public void OnEarlyFrameUpdate()
    {
        if (_disposed)
            return;

        if (!_settings.Enabled)
        {
            _native.AntiLag2Update(false, 0);
            return;
        }

        // 1. AMD Anti-Lag 2 CPU input pacing right before input sampling
        _native.AntiLag2Update(_settings.AntiLag2Enabled, _settings.ClampedMaxFps);

        // 2. Discover active 3D gameplay camera
        Camera? gameplayCam = ResolveGameplayCamera();
        if (gameplayCam != _boundCamera)
        {
            RestoreCameraOverrides();
            _boundCamera = gameplayCam;
            _frameTracker.ForceReset();

            if (_boundCamera != null)
            {
                if (!_loggedFirstCameraBind || _settings.VerboseLogging)
                {
                    _loggedFirstCameraBind = true;
                    _logger.LogInfo($"Somnium bound gameplay camera: '{_boundCamera.name}' ({_boundCamera.pixelWidth}x{_boundCamera.pixelHeight}, targetTex={_boundCamera.targetTexture?.width}x{_boundCamera.targetTexture?.height}).");
                }
            }
            else
            {
                _hudPresenter.Restore();
            }
        }

        // 3. Refresh resolution ownership & push FG menu bypass state
        if (_boundCamera != null)
        {
            _resController.Refresh(_settings, _boundCamera);
            _hudPresenter.ObserveCameraTarget(_boundCamera.targetTexture);
        }

        PushFrameGenUserState();
    }

    private void PushFrameGenUserState()
    {
        bool inGameplay = _boundCamera != null && _boundCamera.isActiveAndEnabled;
        bool fgAllowed = _settings.Enabled
            && _settings.FrameGenerationEnabled
            && (!_settings.FrameGenBypassInMenus || inGameplay);

        SomniumFrameFlags dbgFlags = _settings.FrameGenDebugView switch
        {
            FrameGenDebugViewMode.TearLines => SomniumFrameFlags.FgDebugTearLines,
            FrameGenDebugViewMode.ResetIndicator => SomniumFrameFlags.FgDebugResetIndicator,
            FrameGenDebugViewMode.PacingOverlay => SomniumFrameFlags.FgDebugPacing,
            FrameGenDebugViewMode.FullDebugView => SomniumFrameFlags.FgDebugView,
            _ => SomniumFrameFlags.None
        };

        _native.SetFrameGenerationState(fgAllowed, dbgFlags);
    }

    private static Camera? ResolveGameplayCamera()
    {
        Camera? cam = StartOfRound.Instance?.activeCamera;
        if (IsEligibleGameplayCamera(cam))
            return cam;

        cam = GameNetworkManager.Instance?.localPlayerController?.gameplayCamera;
        if (IsEligibleGameplayCamera(cam))
            return cam;

        return null;
    }

    private static bool IsEligibleGameplayCamera(Camera? cam)
    {
        if (cam == null || !cam.isActiveAndEnabled || cam.orthographic || cam.targetTexture == null)
            return false;

        if (cam.cameraType != CameraType.Game)
            return false;

        string camName = cam.name;
        if (camName.IndexOf("UI", StringComparison.OrdinalIgnoreCase) >= 0 ||
            camName.IndexOf("Map", StringComparison.OrdinalIgnoreCase) >= 0 ||
            camName.IndexOf("Monitor", StringComparison.OrdinalIgnoreCase) >= 0)
        {
            return false;
        }

        return cam.pixelWidth >= 160 && cam.pixelHeight >= 90;
    }

    private void OnBeginCameraRendering(ScriptableRenderContext context, Camera camera)
    {
        if (_disposed || !_settings.Enabled)
            return;

        // Refresh HUD RawImage right before UI camera draws so Terminal.Update() never steals back the low-res RT
        if (camera != _boundCamera)
        {
            if (_settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off)
            {
                _hudPresenter.RefreshBeforeUiRender();
            }
            return;
        }

        if (!IsEligibleGameplayCamera(camera))
            return;

        bool runUpscaler = _settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off;
        if (!runUpscaler)
        {
            RestoreCameraOverrides();
            return;
        }

        int renderW = camera.targetTexture != null ? camera.targetTexture.width : camera.pixelWidth;
        int renderH = camera.targetTexture != null ? camera.targetTexture.height : camera.pixelHeight;
        ResolutionPlan plan = _resController.CurrentPlan;
        int outW = plan.OutputWidth >= renderW ? plan.OutputWidth : Screen.width;
        int outH = plan.OutputHeight >= renderH ? plan.OutputHeight : Screen.height;

        ApplyCameraOverrides(camera, renderW, outW);

        int phases = _native.GetJitterPhaseCount(renderW, outW);
        _native.GetJitterOffset(_renderJitterStep++, phases, out float jx, out float jy);
        _currentJitterPixels = new Vector2(jx, jy);

        _savedProjection = camera.projectionMatrix;
        _savedNonJitteredProjection = camera.nonJitteredProjectionMatrix;
        _savedTransparentJitter = camera.useJitteredProjectionMatrixForTransparentRendering;

        Matrix4x4 jitterMat = Matrix4x4.identity;
        jitterMat.m03 = (2.0f * jx) / Math.Max(1, renderW);
        jitterMat.m13 = (-2.0f * jy) / Math.Max(1, renderH);

        camera.nonJitteredProjectionMatrix = _savedProjection;
        camera.projectionMatrix = jitterMat * _savedProjection;
        camera.useJitteredProjectionMatrixForTransparentRendering = true;
        _jitterActiveThisFrame = true;
    }

    private void OnEndCameraRendering(ScriptableRenderContext context, Camera camera)
    {
        if (_jitterActiveThisFrame && camera == _boundCamera && camera != null)
        {
            camera.projectionMatrix = _savedProjection;
            camera.nonJitteredProjectionMatrix = _savedNonJitteredProjection;
            camera.useJitteredProjectionMatrixForTransparentRendering = _savedTransparentJitter;
            _jitterActiveThisFrame = false;
        }
    }

    private void ApplyCameraOverrides(Camera camera, int renderW, int displayW)
    {
        HDAdditionalCameraData? hdData = camera.GetComponent<HDAdditionalCameraData>();
        if (hdData == null)
            return;

        if (!_cameraSettingsModified || _boundCameraData != hdData)
        {
            RestoreCameraOverrides();
            _boundCameraData = hdData;
            _origAaMode = hdData.antialiasing;
            _origMipBias = hdData.materialMipBias;
            _origCustomRenderingSettings = hdData.customRenderingSettings;
            _origMvOverrideMask = hdData.renderingPathCustomFrameSettingsOverrideMask.mask[(uint)FrameSettingsField.MotionVectors];
            _origMvEnabled = hdData.renderingPathCustomFrameSettings.IsEnabled(FrameSettingsField.MotionVectors);
            _cameraSettingsModified = true;
        }

        hdData.antialiasing = HDAdditionalCameraData.AntialiasingMode.None;
        float ratio = (float)renderW / Math.Max(1, displayW);
        float amdMipBias = Mathf.Log(Mathf.Clamp(ratio, 0.25f, 1.0f), 2f) - 1.0f;
        hdData.materialMipBias = Mathf.Clamp(_origMipBias + amdMipBias, -3.0f, 0.0f);

        // Force HDRP 14 MotionVectors ON even when Antialiasing is None (required for crisp FSR 3.1 SR & FSR 3 FG!)
        hdData.customRenderingSettings = true;
        hdData.renderingPathCustomFrameSettingsOverrideMask.mask[(uint)FrameSettingsField.MotionVectors] = true;
        hdData.renderingPathCustomFrameSettings.SetEnabled(FrameSettingsField.MotionVectors, true);

        camera.depthTextureMode |= DepthTextureMode.Depth | DepthTextureMode.MotionVectors;
    }

    private void RestoreCameraOverrides()
    {
        if (_cameraSettingsModified && _boundCameraData != null)
        {
            try
            {
                _boundCameraData.antialiasing = _origAaMode;
                _boundCameraData.materialMipBias = _origMipBias;
                _boundCameraData.customRenderingSettings = _origCustomRenderingSettings;
                _boundCameraData.renderingPathCustomFrameSettingsOverrideMask.mask[(uint)FrameSettingsField.MotionVectors] = _origMvOverrideMask;
                _boundCameraData.renderingPathCustomFrameSettings.SetEnabled(FrameSettingsField.MotionVectors, _origMvEnabled);
            }
            catch
            {
                // Ignore destroyed camera on unload
            }
        }
        _boundCameraData = null;
        _cameraSettingsModified = false;
        _jitterActiveThisFrame = false;
    }

    private void EnsureCustomPassVolumes()
    {
        if (_volumeHost != null)
            return;

        // Create inactive first so OnEnable() registers each CustomPassVolume with its configured injectionPoint!
        _volumeHost = new GameObject("Somnium_HDRP_CustomPassHost");
        _volumeHost.SetActive(false);
        Object.DontDestroyOnLoad(_volumeHost);
        _volumeHost.hideFlags = HideFlags.HideAndDontSave;

        _opaqueVolume = _volumeHost.AddComponent<CustomPassVolume>();
        _opaqueVolume.isGlobal = true;
        _opaqueVolume.injectionPoint = CustomPassInjectionPoint.BeforePreRefraction;
        _opaqueVolume.priority = -500f;
        _opaqueVolume.customPasses.Add(new OpaqueCapturePass(this));

        _upscaleVolume = _volumeHost.AddComponent<CustomPassVolume>();
        _upscaleVolume.isGlobal = true;
        _upscaleVolume.injectionPoint = CustomPassInjectionPoint.BeforePostProcess;
        _upscaleVolume.priority = 500f;
        _upscaleVolume.customPasses.Add(new UpscaleAndFgPreparePass(this));

        _displayVolume = _volumeHost.AddComponent<CustomPassVolume>();
        _displayVolume.isGlobal = true;
        _displayVolume.injectionPoint = CustomPassInjectionPoint.AfterPostProcess;
        _displayVolume.priority = 500f;
        _displayVolume.customPasses.Add(new DisplayTransformAndHudLessPass(this));

        _volumeHost.SetActive(true);
    }

    internal void ExecuteOpaqueCapture(CustomPassContext ctx)
    {
        if (_disposed || !_settings.Enabled || !_settings.SuperResolutionEnabled || !_settings.AutoReactiveMaskEnabled)
            return;

        Camera cam = ctx.hdCamera.camera;
        if (cam != _boundCamera || !IsEligibleGameplayCamera(cam))
            return;

        RenderTexture? colorRt = ctx.cameraColorBuffer?.rt;
        if (colorRt == null || !colorRt.IsCreated())
            return;

        if (!EnsureMatchingStage(ref _opaqueStage, colorRt, "Somnium_OpaqueStage"))
            return;

        ctx.cmd.CopyTexture(colorRt, _opaqueStage!);
        _hasOpaqueThisFrame = true;
        _opaqueCaptureUnityFrame = Time.frameCount;
    }

    internal void ExecuteUpscaleAndFgPrepare(CustomPassContext ctx)
    {
        _dispatchedUpscaleThisFrame = false;
        if (_disposed || !_settings.Enabled || !_native.IsNativeLoaded)
            return;

        Camera cam = ctx.hdCamera.camera;
        if (cam != _boundCamera || !IsEligibleGameplayCamera(cam))
            return;

        bool runUpscale = _settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off;
        bool runFg = _settings.FrameGenerationEnabled;
        if (!runUpscale && !runFg)
            return;

        RenderTexture? colorRt = ctx.cameraColorBuffer?.rt;
        RenderTexture? depthRt = ctx.cameraDepthBuffer?.rt;
        RenderTexture? mvRt = ctx.cameraMotionVectorsBuffer?.rt;
        if (colorRt == null || depthRt == null || mvRt == null)
            return;

        int renderW = ctx.hdCamera.actualWidth;
        int renderH = ctx.hdCamera.actualHeight;
        ResolutionPlan plan = _resController.CurrentPlan;
        int outW = plan.OutputWidth >= renderW ? plan.OutputWidth : Math.Max(Screen.width, renderW);
        int outH = plan.OutputHeight >= renderH ? plan.OutputHeight : Math.Max(Screen.height, renderH);

        _lastRenderW = renderW;
        _lastRenderH = renderH;
        _lastOutputW = outW;
        _lastOutputH = outH;
        _lastMotionVectorsEnabled = ctx.hdCamera.frameSettings.IsEnabled(FrameSettingsField.MotionVectors);

        if (!EnsureMatchingStage(ref _colorStage, colorRt, "Somnium_ColorStage") ||
            !EnsureMatchingStage(ref _depthStage, depthRt, "Somnium_DepthStage") ||
            !EnsureMatchingStage(ref _mvStage, mvRt, "Somnium_MvStage"))
        {
            return;
        }

        if (runUpscale && !EnsureUpscaleOutput(outW, outH))
            return;

        ctx.cmd.CopyTexture(colorRt, _colorStage!);
        ctx.cmd.CopyTexture(depthRt, _depthStage!);
        ctx.cmd.CopyTexture(mvRt, _mvStage!);

        Transform tr = cam.transform;
        Vector3 pos = tr.position;
        Vector3 fwd = tr.forward;
        Vector3 up = tr.up;
        Vector3 right = tr.right;

        var pose = new CameraPoseSnapshot(
            cam.GetInstanceID(),
            pos.x, pos.y, pos.z,
            fwd.x, fwd.y, fwd.z,
            renderW, renderH, outW, outH);

        float deltaMs = Mathf.Clamp(Time.unscaledDeltaTime * 1000f, 0.1f, 1000f);
        bool resetHistory = _frameTracker.AdvanceFrame(pose, deltaMs, forceReset: false, out ulong frameId, out _);

        SomniumFrameFlags flags = SomniumFrameFlags.DepthInverted;
        if (resetHistory) flags |= SomniumFrameFlags.ResetHistory;
        if (_settings.SharpnessEnabled) flags |= SomniumFrameFlags.EnableSharpening;
        if (_settings.AutoReactiveMaskEnabled && _hasOpaqueThisFrame && _opaqueCaptureUnityFrame == Time.frameCount)
            flags |= SomniumFrameFlags.EnableAutoReactive;
        if (runFg) flags |= SomniumFrameFlags.EnableFrameGeneration;
        if (_settings.FrameGenUiMode == FrameGenUiMode.HudLess) flags |= SomniumFrameFlags.FrameGenHudLess;
        if (_settings.FrameGenAsyncCompute) flags |= SomniumFrameFlags.FrameGenAsyncCompute;
        if (_settings.AntiLag2Enabled) flags |= SomniumFrameFlags.EnableAntiLag2;

        bool useOpaque = (flags & SomniumFrameFlags.EnableAutoReactive) != 0 && _opaqueStage != null;

        var submission = new SomniumFrameSubmission
        {
            StructSize = (uint)System.Runtime.InteropServices.Marshal.SizeOf<SomniumFrameSubmission>(),
            AbiVersion = SomniumConstants.NativeAbiVersion,
            FrameId = frameId,
            ColorInputTexture = runUpscale ? _colorStage!.GetNativeTexturePtr() : IntPtr.Zero,
            DepthInputTexture = _depthStage!.GetNativeTexturePtr(),
            MotionVectorTexture = _mvStage!.GetNativeTexturePtr(),
            OpaqueOnlyTexture = (runUpscale && useOpaque) ? _opaqueStage!.GetNativeTexturePtr() : IntPtr.Zero,
            UpscaleOutputTexture = runUpscale ? _upscaleOutputRt!.GetNativeTexturePtr() : IntPtr.Zero,
            HudLessColorTexture = IntPtr.Zero, // Submitted after UberPost tonemapping in AfterPostProcess
            RenderWidth = (uint)renderW,
            RenderHeight = (uint)renderH,
            OutputWidth = (uint)outW,
            OutputHeight = (uint)outH,
            JitterOffsetX = runUpscale ? _currentJitterPixels.x : 0f,
            JitterOffsetY = runUpscale ? _currentJitterPixels.y : 0f,
            // Unity HDRP motion vectors are in UV space [0,1] pointing prev -> curr; FSR expects pixel-space curr -> prev
            MotionVectorScaleX = -renderW,
            MotionVectorScaleY = -renderH,
            CameraNear = Mathf.Max(0.01f, cam.nearClipPlane),
            CameraFar = Mathf.Max(cam.nearClipPlane + 1f, cam.farClipPlane),
            CameraFovVerticalRadians = cam.fieldOfView * Mathf.Deg2Rad,
            FrameTimeDeltaMs = deltaMs,
            PreExposure = 1.0f,
            Sharpness = _settings.ClampedSharpness,
            CameraPosX = pos.x,
            CameraPosY = pos.y,
            CameraPosZ = pos.z,
            CameraUpX = up.x,
            CameraUpY = up.y,
            CameraUpZ = up.z,
            CameraRightX = right.x,
            CameraRightY = right.y,
            CameraRightZ = right.z,
            CameraForwardX = fwd.x,
            CameraForwardY = fwd.y,
            CameraForwardZ = fwd.z,
            AntiLag2MaxFps = _settings.ClampedMaxFps,
            Flags = (uint)flags
        };

        IntPtr stagedPtr = _native.StageSubmission(in submission);
        ctx.cmd.IssuePluginEventAndData(_native.RenderEventFunc, NativeBridge.EventDispatchUpscale, stagedPtr);

        if (!_loggedFirstUpscaleDispatch)
        {
            _loggedFirstUpscaleDispatch = true;
            _logger.LogInfo(
                $"Somnium first frame dispatched: SR={runUpscale} ({renderW}x{renderH} -> {outW}x{outH}), " +
                $"colorBacking={colorRt.width}x{colorRt.height}, depthBacking={depthRt.width}x{depthRt.height}, " +
                $"mvBacking={mvRt.width}x{mvRt.height}, mvEnabled={_lastMotionVectorsEnabled}, FG={runFg}, AutoReactive={useOpaque}.");
        }

        _lastDispatchedFrameId = frameId;
        _lastDispatchedUnityFrame = Time.frameCount;
        _dispatchedUpscaleThisFrame = runUpscale;
    }

    internal void ExecuteDisplayTransformAndHudLess(CustomPassContext ctx)
    {
        if (_disposed || !_settings.Enabled || !_native.IsNativeLoaded)
            return;

        Camera cam = ctx.hdCamera.camera;
        if (cam != _boundCamera || _lastDispatchedUnityFrame != Time.frameCount)
            return;

        RenderTexture? hudLessSource = null;
        int outW = _lastOutputW;
        int outH = _lastOutputH;

        if (_dispatchedUpscaleThisFrame && _upscaleOutputRt != null && _upscaleOutputRt.IsCreated())
        {
            if (TryRunPrivateHdrpUberPost(ctx, _upscaleOutputRt, out RenderTexture? displayRt) && displayRt != null)
            {
                _hudPresenter.Present(displayRt);
                hudLessSource = displayRt;
                outW = displayRt.width;
                outH = displayRt.height;
                if (!_loggedFirstDisplayTransform)
                {
                    _loggedFirstDisplayTransform = true;
                    _logger.LogInfo($"Somnium HDRP UberPost display transform active ({outW}x{outH}, fmt={displayRt.graphicsFormat}).");
                }
            }
        }
        else
        {
            // SR is Off, but FG is On: use the camera's own post-processed targetTexture as HUD-less world color
            _hudPresenter.Restore();
            if (cam.targetTexture != null && cam.targetTexture.IsCreated())
            {
                hudLessSource = cam.targetTexture;
                outW = hudLessSource.width;
                outH = hudLessSource.height;
            }
        }

        // Feed the clean HUD-less display-domain world texture into FSR 3 Frame Generation
        // Convert linear HDRP display output (B10G11R11) to sRGB-encoded R8G8B8A8 matching the DXGI swapchain backbuffer!
        if (_settings.FrameGenerationEnabled &&
            _settings.FrameGenUiMode == FrameGenUiMode.HudLess &&
            hudLessSource != null &&
            EnsureHudLessSrgbTarget(outW, outH))
        {
            ctx.cmd.Blit(hudLessSource, _hudLessSrgbRt!);
            var fgHudLessPayload = new SomniumFrameSubmission
            {
                StructSize = (uint)System.Runtime.InteropServices.Marshal.SizeOf<SomniumFrameSubmission>(),
                AbiVersion = SomniumConstants.NativeAbiVersion,
                FrameId = _lastDispatchedFrameId,
                HudLessColorTexture = _hudLessSrgbRt!.GetNativeTexturePtr(),
                OutputWidth = (uint)outW,
                OutputHeight = (uint)outH
            };
            IntPtr ptr = _native.StageSubmission(in fgHudLessPayload);
            ctx.cmd.IssuePluginEventAndData(_native.RenderEventFunc, NativeBridge.EventPrepareFrameGen, ptr);
        }
    }

    private bool TryRunPrivateHdrpUberPost(CustomPassContext ctx, RenderTexture fsrHdrOutput, out RenderTexture? outDisplay)
    {
        outDisplay = null;
        if (RenderPipelineManager.currentPipeline is not HDRenderPipeline pipeline || !pipeline.m_PostProcessEnabled)
            return false;

        RenderTexture? lut = pipeline.m_GradingAndTonemappingLUT?.rt;
        int lutSize = pipeline.m_LutSize;
        if (lut == null || !lut.IsCreated() || lutSize < 2)
            return false;

        if (!EnsurePrivateUberShader(pipeline))
            return false;

        GraphicsFormat outFmt = pipeline.GetPostprocessTextureFormat(ctx.hdCamera);
        if (outFmt == GraphicsFormat.None)
            outFmt = GraphicsFormat.B10G11R11_UFloatPack32;

        if (!EnsureDisplayTransformTargets(fsrHdrOutput.width, fsrHdrOutput.height, fsrHdrOutput.graphicsFormat, outFmt))
            return false;

        var colorAdjust = ctx.hdCamera.volumeStack.GetComponent<ColorAdjustments>();
        float postExposure = colorAdjust != null ? Mathf.Pow(2f, colorAdjust.postExposure.value) : 1.0f;
        if (!float.IsFinite(postExposure) || postExposure <= 0f)
            postExposure = 1.0f;

        ShaderVariablesGlobal globalState = ctx.currentGlobalState;
        float invW = 1f / fsrHdrOutput.width;
        float invH = 1f / fsrHdrOutput.height;
        Vector4 screenSize = new(fsrHdrOutput.width, fsrHdrOutput.height, invW, invH);
        globalState._ScreenSize = screenSize;
        globalState._PostProcessScreenSize = screenSize;
        globalState._ScreenParams = new Vector4(fsrHdrOutput.width, fsrHdrOutput.height, 1f + invW, 1f + invH);
        globalState._RTHandleScale = Vector4.one;
        globalState._RTHandleScaleHistory = Vector4.one;
        globalState._RTHandlePostProcessScale = Vector4.one;
        globalState._RTHandlePostProcessScaleHistory = Vector4.one;

        ComputeShader uber = _clonedUberCs!;
        ctx.cmd.CopyTexture(fsrHdrOutput, 0, 0, _uberInputStage!, 0, 0);
        _privateGlobalCb!.UpdateData(ctx.cmd, in globalState);
        _privateGlobalCb.Set(ctx.cmd, uber, HDShaderIDs._ShaderVariablesGlobal);

        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._LogLut3D, lut);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._LogLut3D_Params, new Vector4(1f / lutSize, lutSize - 1f, postExposure, 1f));
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._DistortionParams1, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._DistortionParams2, Vector4.zero);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._ChromaSpectralLut, Texture2D.blackTexture);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._ChromaParams, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._VignetteParams1, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._VignetteParams2, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._VignetteColor, Vector4.zero);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._VignetteMask, Texture2D.blackTexture);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._BloomTexture, _uberInputStage!);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._BloomDirtTexture, Texture2D.blackTexture);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._BloomParams, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._BloomTint, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._BloomBicubicParams, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._BloomDirtScaleOffset, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._BloomThreshold, Vector4.zero);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._AlphaScaleBias, new Vector4(1f, 0f, 0f, 0f));
        ctx.cmd.SetComputeVectorParam(uber, DebugFlagsId, Vector4.zero);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._InputTexture, _uberInputStage!);
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._OutputTexture, _uberOutputStage!);

        int gx = (fsrHdrOutput.width + (int)UberGroupSize - 1) / (int)UberGroupSize;
        int gy = (fsrHdrOutput.height + (int)UberGroupSize - 1) / (int)UberGroupSize;
        ctx.cmd.DispatchCompute(uber, _uberKernel, gx, gy, 1);

        ctx.cmd.CopyTexture(_uberOutputStage!, 0, 0, _hudDisplayRt!, 0, 0);
        outDisplay = _hudDisplayRt;
        return true;
    }

    private bool EnsurePrivateUberShader(HDRenderPipeline pipeline)
    {
        ComputeShader? src = pipeline.defaultResources?.shaders?.uberPostCS;
        if (src == null)
            return false;

        if (_clonedUberCs != null && _sourceUberCs == src && _uberKernel >= 0)
            return true;

        if (_clonedUberCs != null)
            Object.Destroy(_clonedUberCs);

        _sourceUberCs = src;
        _clonedUberCs = Object.Instantiate(src);
        _clonedUberCs.hideFlags = HideFlags.HideAndDontSave;
        foreach (string kw in DisabledUberKeywords)
            _clonedUberCs.DisableKeyword(kw);

        _uberKernel = _clonedUberCs.FindKernel("Uber");
        _privateGlobalCb ??= new ConstantBuffer<ShaderVariablesGlobal>();
        return _uberKernel >= 0;
    }

    private static bool EnsureMatchingStage(ref RenderTexture? target, RenderTexture source, string name)
    {
        if (target != null && target.IsCreated() &&
            target.width == source.width &&
            target.height == source.height &&
            target.graphicsFormat == source.graphicsFormat &&
            target.depthStencilFormat == source.depthStencilFormat &&
            target.dimension == source.dimension &&
            target.volumeDepth == source.volumeDepth)
        {
            return true;
        }

        DestroyRt(ref target);
        RenderTextureDescriptor desc = source.descriptor;
        desc.msaaSamples = 1;
        desc.useMipMap = false;
        desc.autoGenerateMips = false;

        var rt = new RenderTexture(desc)
        {
            name = name,
            hideFlags = HideFlags.HideAndDontSave
        };
        if (!rt.Create())
        {
            Object.Destroy(rt);
            return false;
        }
        target = rt;
        return true;
    }

    private bool EnsureUpscaleOutput(int width, int height)
    {
        if (_upscaleOutputRt != null && _upscaleOutputRt.IsCreated() &&
            _upscaleOutputRt.width == width && _upscaleOutputRt.height == height)
        {
            return true;
        }

        DestroyRt(ref _upscaleOutputRt);
        var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R16G16B16A16_SFloat, 0)
        {
            dimension = TextureDimension.Tex2D,
            enableRandomWrite = true,
            msaaSamples = 1,
            useMipMap = false,
            autoGenerateMips = false
        };
        var rt = new RenderTexture(desc)
        {
            name = "Somnium_FsrUpscaleOutput",
            hideFlags = HideFlags.HideAndDontSave
        };
        if (!rt.Create())
        {
            Object.Destroy(rt);
            return false;
        }
        _upscaleOutputRt = rt;
        return true;
    }

    private bool EnsureDisplayTransformTargets(int width, int height, GraphicsFormat inFmt, GraphicsFormat outFmt)
    {
        if (_uberInputStage != null && _uberOutputStage != null && _hudDisplayRt != null &&
            _hudDisplayRt.width == width && _hudDisplayRt.height == height &&
            _hudDisplayRt.graphicsFormat == outFmt)
        {
            return true;
        }

        DestroyRt(ref _uberInputStage);
        DestroyRt(ref _uberOutputStage);
        DestroyRt(ref _hudDisplayRt);
        DestroyRt(ref _hudLessSrgbRt);

        TextureDimension xrDim = TextureXR.dimension;
        int slices = TextureXR.slices;

        var inDesc = new RenderTextureDescriptor(width, height, inFmt, 0)
        {
            dimension = xrDim,
            volumeDepth = slices,
            msaaSamples = 1,
            enableRandomWrite = false
        };
        var outDesc = new RenderTextureDescriptor(width, height, outFmt, 0)
        {
            dimension = xrDim,
            volumeDepth = slices,
            msaaSamples = 1,
            enableRandomWrite = true
        };
        var hudDesc = new RenderTextureDescriptor(width, height, outFmt, 0)
        {
            dimension = TextureDimension.Tex2D,
            volumeDepth = 1,
            msaaSamples = 1,
            enableRandomWrite = false
        };

        _uberInputStage = new RenderTexture(inDesc) { name = "Somnium_UberIn", hideFlags = HideFlags.HideAndDontSave };
        _uberOutputStage = new RenderTexture(outDesc) { name = "Somnium_UberOut", hideFlags = HideFlags.HideAndDontSave };
        _hudDisplayRt = new RenderTexture(hudDesc) { name = "Somnium_HudDisplay", hideFlags = HideFlags.HideAndDontSave };

        return _uberInputStage.Create() && _uberOutputStage.Create() && _hudDisplayRt.Create();
    }

    private bool EnsureHudLessSrgbTarget(int width, int height)
    {
        if (_hudLessSrgbRt != null && _hudLessSrgbRt.IsCreated() &&
            _hudLessSrgbRt.width == width && _hudLessSrgbRt.height == height)
        {
            return true;
        }

        DestroyRt(ref _hudLessSrgbRt);
        var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R8G8B8A8_SRGB, 0)
        {
            dimension = TextureDimension.Tex2D,
            volumeDepth = 1,
            msaaSamples = 1,
            enableRandomWrite = false,
            useMipMap = false,
            autoGenerateMips = false
        };
        var rt = new RenderTexture(desc)
        {
            name = "Somnium_HudLessSrgb",
            hideFlags = HideFlags.HideAndDontSave
        };
        if (!rt.Create())
        {
            Object.Destroy(rt);
            return false;
        }
        _hudLessSrgbRt = rt;
        return true;
    }

    private static void DestroyRt(ref RenderTexture? rt)
    {
        if (rt != null)
        {
            if (rt.IsCreated())
                rt.Release();
            Object.Destroy(rt);
            rt = null;
        }
    }

    public void Dispose()
    {
        if (_disposed)
            return;
        _disposed = true;

        RenderPipelineManager.beginCameraRendering -= OnBeginCameraRendering;
        RenderPipelineManager.endCameraRendering -= OnEndCameraRendering;

        RestoreCameraOverrides();
        _hudPresenter.Restore();
        _resController.Restore();

        DestroyRt(ref _opaqueStage);
        DestroyRt(ref _colorStage);
        DestroyRt(ref _depthStage);
        DestroyRt(ref _mvStage);
        DestroyRt(ref _upscaleOutputRt);
        DestroyRt(ref _uberInputStage);
        DestroyRt(ref _uberOutputStage);
        DestroyRt(ref _hudDisplayRt);
        DestroyRt(ref _hudLessSrgbRt);

        _privateGlobalCb?.Release();
        _privateGlobalCb = null;

        if (_clonedUberCs != null)
        {
            Object.Destroy(_clonedUberCs);
            _clonedUberCs = null;
        }

        if (_volumeHost != null)
        {
            Object.Destroy(_volumeHost);
            _volumeHost = null;
        }
    }

    private sealed class OpaqueCapturePass : CustomPass
    {
        private readonly SomniumHdrpPipeline _owner;
        public OpaqueCapturePass(SomniumHdrpPipeline owner)
        {
            _owner = owner;
            name = "Somnium Opaque Capture (Auto-Reactive)";
            targetColorBuffer = TargetBuffer.None;
            targetDepthBuffer = TargetBuffer.None;
        }
        public override void Execute(CustomPassContext ctx) => _owner.ExecuteOpaqueCapture(ctx);
    }

    private sealed class UpscaleAndFgPreparePass : CustomPass
    {
        private readonly SomniumHdrpPipeline _owner;
        public UpscaleAndFgPreparePass(SomniumHdrpPipeline owner)
        {
            _owner = owner;
            name = "Somnium FSR 3.1 Upscale & FG Prepare";
            targetColorBuffer = TargetBuffer.None;
            targetDepthBuffer = TargetBuffer.None;
        }
        public override void Execute(CustomPassContext ctx) => _owner.ExecuteUpscaleAndFgPrepare(ctx);
    }

    private sealed class DisplayTransformAndHudLessPass : CustomPass
    {
        private readonly SomniumHdrpPipeline _owner;
        public DisplayTransformAndHudLessPass(SomniumHdrpPipeline owner)
        {
            _owner = owner;
            name = "Somnium HDRP Display Transform & HUD-Less";
            targetColorBuffer = TargetBuffer.None;
            targetDepthBuffer = TargetBuffer.None;
        }
        public override void Execute(CustomPassContext ctx) => _owner.ExecuteDisplayTransformAndHudLess(ctx);
    }
}
