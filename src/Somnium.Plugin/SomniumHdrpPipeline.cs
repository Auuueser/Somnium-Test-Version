using System;
using System.Collections.Generic;
using BepInEx.Logging;
using Somnium.Core;
using TMPro;
using UnityEngine;
using UnityEngine.Experimental.Rendering;
using UnityEngine.Rendering;
using UnityEngine.Rendering.HighDefinition;
using UnityEngine.SceneManagement;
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
    private Matrix4x4 _savedCleanNonJitteredViewProj;
    private bool _hasSavedCleanNonJitteredViewProj;
    private bool _savedTransparentJitter;
    private bool _savedProjectionWasStandardPerspective;
    private Vector2 _currentJitterPixels;
    private bool _lastPauseMenuOpen;
    private bool _wasFgAllowedLastFrame;
    private float _lastPreExposure = 1.0f;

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

    // Anti-shimmer global anisotropic filtering & world-space font atlas state (restored cleanly on disable/dispose)
    private bool _anisotropicOverridden;
    private AnisotropicFiltering _origAnisotropicFiltering;
    private readonly Dictionary<int, OriginalFontAtlasState> _origFontAtlasStates = new();
    private bool _loggedFontAtlasUpgrade;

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
    public bool IsPauseMenuOpen => _lastPauseMenuOpen;
    public bool IsFrameGenBypassedInMenu => _settings.FrameGenBypassInMenus && (!IsGameplayCameraActive || _lastPauseMenuOpen);
    public bool LastMotionVectorsEnabled => _lastMotionVectorsEnabled;
    public string ActiveHudTextureSummary
    {
        get
        {
            HUDManager? hud = HUDManager.Instance;
            UnityEngine.UI.RawImage? screen = hud != null ? hud.playerScreenTexture : null;
            Texture? tex = screen != null ? screen.texture : null;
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
        Canvas.willRenderCanvases += OnWillRenderCanvases;
        SceneManager.sceneLoaded += OnSceneLoaded;

        if (_settings.Enabled)
        {
            ApplyGlobalAnisotropicFiltering();
            if (_settings.WorldTextFilteringEnabled)
            {
                ApplyWorldTextFontAtlasFiltering();
            }
        }

        _logger.LogInfo("Somnium HDRP 14 pipeline hooks installed.");
    }

    public void UpdateSettings(SomniumSettings settings)
    {
        _settings = settings;
        _frameTracker.ForceReset();

        if (!settings.Enabled)
        {
            RestoreCameraOverrides();
            RestoreGlobalAnisotropicFiltering();
            RestoreWorldTextFontAtlasFiltering();
            _hudPresenter.Restore();
            _resController.Restore();
            _native.SetFrameGenerationState(false, SomniumFrameFlags.None);
            _native.AntiLag2Update(false, 0);
        }
        else
        {
            ApplyGlobalAnisotropicFiltering();
            if (settings.WorldTextFilteringEnabled)
            {
                ApplyWorldTextFontAtlasFiltering();
            }
            else
            {
                RestoreWorldTextFontAtlasFiltering();
            }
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
                if (_settings.WorldTextFilteringEnabled)
                {
                    ApplyWorldTextFontAtlasFiltering();
                }

                if (!_loggedFirstCameraBind || _settings.VerboseLogging)
                {
                    _loggedFirstCameraBind = true;
                    RenderTexture? camTarget = _boundCamera.targetTexture;
                    string targetSummary = camTarget != null ? $"{camTarget.width}x{camTarget.height}" : "none";
                    _logger.LogInfo($"Somnium bound gameplay camera: '{_boundCamera.name}' ({_boundCamera.pixelWidth}x{_boundCamera.pixelHeight}, targetTex={targetSummary}).");
                }
            }
            else
            {
                _hudPresenter.Restore();
            }
        }

        // 3. Refresh resolution ownership, apply pre-frame HDRP overrides, & push FG menu bypass state
        if (_boundCamera != null)
        {
            ResolutionPlan plan = _resController.Refresh(_settings, _boundCamera);
            _hudPresenter.ObserveCameraTarget(_boundCamera.targetTexture);

            bool runUpscaler = _settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off;
            if (runUpscaler)
            {
                int renderW = plan.RenderWidth > 0
                    ? plan.RenderWidth
                    : (_boundCamera.targetTexture != null ? _boundCamera.targetTexture.width : _boundCamera.pixelWidth);
                int renderH = plan.RenderHeight > 0
                    ? plan.RenderHeight
                    : (_boundCamera.targetTexture != null ? _boundCamera.targetTexture.height : _boundCamera.pixelHeight);
                int outW = plan.OutputWidth >= renderW ? plan.OutputWidth : Math.Max(Screen.width, renderW);
                int outH = plan.OutputHeight >= renderH ? plan.OutputHeight : Math.Max(Screen.height, renderH);
                ApplyCameraOverrides(_boundCamera, renderW, renderH, outW, outH);
            }
            else
            {
                RestoreCameraOverrides();
            }
        }

        _lastPauseMenuOpen = DetectPauseMenuOpen();
        PushFrameGenUserState();
    }

    /// <summary>
    /// Runs in LateUpdate (after Terminal.Update() and before Canvas.SendWillRenderCanvases())
    /// so HUDManager.Instance.playerScreenTexture is restored to Somnium_HudDisplay BEFORE Unity bakes CanvasRenderer!
    /// </summary>
    public void OnLateFrameUpdate()
    {
        if (_disposed || !_settings.Enabled)
            return;

        if (_settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off)
        {
            Camera? bound = _boundCamera;
            if (bound != null)
            {
                _hudPresenter.ObserveCameraTarget(bound.targetTexture);
            }
            _hudPresenter.RefreshBeforeUiRender();
        }
    }

    private void OnWillRenderCanvases()
    {
        if (_disposed || !_settings.Enabled)
            return;

        if (_settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off)
        {
            Camera? bound = _boundCamera;
            if (bound != null)
            {
                _hudPresenter.ObserveCameraTarget(bound.targetTexture);
            }
            _hudPresenter.RefreshBeforeUiRender();
        }
    }

    private bool ShouldRunFrameGenerationNow()
    {
        return HdrpUpscaleMath.ShouldRunFrameGeneration(
            _settings.Enabled,
            _settings.FrameGenerationEnabled,
            _settings.FrameGenBypassInMenus,
            IsGameplayCameraActive,
            _lastPauseMenuOpen);
    }

    private static bool DetectPauseMenuOpen()
    {
        GameNetworkManager? gnm = GameNetworkManager.Instance;
        if (gnm == null)
            return false;
        GameNetcodeStuff.PlayerControllerB? localPlayer = gnm.localPlayerController;
        if (localPlayer == null)
            return false;
        QuickMenuManager? quickMenu = localPlayer.quickMenuManager;
        return quickMenu != null && quickMenu.isMenuOpen;
    }

    private void PushFrameGenUserState()
    {
        bool fgAllowed = ShouldRunFrameGenerationNow();
        if (fgAllowed && !_wasFgAllowedLastFrame)
        {
            // Clean temporal reset on returning from main menu / ESC pause without tearing down FG context
            _frameTracker.ForceReset();
        }
        _wasFgAllowedLastFrame = fgAllowed;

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
        StartOfRound? sor = StartOfRound.Instance;
        Camera? cam = sor != null ? sor.activeCamera : null;
        if (IsEligibleGameplayCamera(cam))
            return cam;

        GameNetworkManager? gnm = GameNetworkManager.Instance;
        GameNetcodeStuff.PlayerControllerB? localPlayer = gnm != null ? gnm.localPlayerController : null;
        cam = localPlayer != null ? localPlayer.gameplayCamera : null;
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
        if (_disposed || !_settings.Enabled || camera == null)
            return;

        // Clear destroyed camera reference safely (never use C# ?. on UnityEngine.Object!)
        if (!ReferenceEquals(_boundCamera, null) && _boundCamera == null)
        {
            RestoreCameraOverrides();
            _boundCamera = null;
            _hudPresenter.Restore();
        }

        // Refresh HUD RawImage right before UI camera draws so Terminal.Update() never steals back the low-res RT
        if (camera != _boundCamera)
        {
            if (_settings.SuperResolutionEnabled && _settings.QualityMode != UpscaleQualityMode.Off)
            {
                if (_boundCamera != null)
                {
                    _hudPresenter.ObserveCameraTarget(_boundCamera.targetTexture);
                }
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

        HDCamera? hdCamera = HDCamera.GetOrCreate(camera, 0);
        int renderW = hdCamera != null && hdCamera.actualWidth > 0
            ? hdCamera.actualWidth
            : (camera.targetTexture != null ? camera.targetTexture.width : camera.pixelWidth);
        int renderH = hdCamera != null && hdCamera.actualHeight > 0
            ? hdCamera.actualHeight
            : (camera.targetTexture != null ? camera.targetTexture.height : camera.pixelHeight);
        ResolutionPlan plan = _resController.CurrentPlan;
        int outW = plan.OutputWidth >= renderW ? plan.OutputWidth : Math.Max(Screen.width, renderW);
        int outH = plan.OutputHeight >= renderH ? plan.OutputHeight : Math.Max(Screen.height, renderH);

        ApplyCameraOverrides(camera, renderW, renderH, outW, outH);
        if (hdCamera != null && _boundCameraData != null)
        {
            hdCamera.globalMipBias = _boundCameraData.materialMipBias;
        }

        int phases = _native.GetJitterPhaseCount(renderW, outW);
        _native.GetJitterOffset(_renderJitterStep++, phases, out float jx, out float jy);
        _currentJitterPixels = new Vector2(jx, jy);

        // Apply Halton jitter to BOTH camera.projectionMatrix (so world-space Canvas / TextMeshPro ship screens
        // reading UNITY_MATRIX_VP get the EXACT same subpixel jitter as 3D HDRP geometry!) AND hdCamera.mainViewConstants.
        // We save the clean unjittered nonJitteredViewProjMatrix computed by HDCamera.Update() and restore BOTH
        // camera.projectionMatrix and nonJitteredViewProjMatrix right in BeforePostProcess + OnEndCameraRendering,
        // so HDRP's RestoreNonJitteredPass NEVER poisons nonJitteredViewProjMatrix or next frame's prevViewProjMatrix!
        _savedProjection = camera.projectionMatrix;
        _savedNonJitteredProjection = camera.nonJitteredProjectionMatrix;
        _savedTransparentJitter = camera.useJitteredProjectionMatrixForTransparentRendering;
        _savedProjectionWasStandardPerspective = IsStandardPerspectiveProjection(camera, in _savedProjection);
        _hasSavedCleanNonJitteredViewProj = false;

        HdrpUpscaleMath.ComputeProjectionJitterOffset(
            jx, jy, renderW, renderH,
            SystemInfo.graphicsUVStartsAtTop,
            out float projOffsetX, out float projOffsetY);

        Matrix4x4 jitterMat = Matrix4x4.identity;
        jitterMat.m03 = projOffsetX;
        jitterMat.m13 = projOffsetY;
        Matrix4x4 jitteredProj = jitterMat * _savedProjection;

        camera.nonJitteredProjectionMatrix = _savedProjection;
        camera.projectionMatrix = jitteredProj;
        camera.useJitteredProjectionMatrixForTransparentRendering = true;

        if (hdCamera != null && hdCamera.mainViewConstants.viewMatrix.m33 != 0f)
        {
            _savedCleanNonJitteredViewProj = hdCamera.mainViewConstants.nonJitteredViewProjMatrix;
            _hasSavedCleanNonJitteredViewProj = true;

            Matrix4x4 gpuJitteredProj = GL.GetGPUProjectionMatrix(jitteredProj, renderIntoTexture: true);
            Matrix4x4 viewMat = hdCamera.mainViewConstants.viewMatrix;
            Matrix4x4 viewProj = gpuJitteredProj * viewMat;

            hdCamera.mainViewConstants.projMatrix = gpuJitteredProj;
            hdCamera.mainViewConstants.invProjMatrix = gpuJitteredProj.inverse;
            hdCamera.mainViewConstants.viewProjMatrix = viewProj;
            hdCamera.mainViewConstants.invViewProjMatrix = viewProj.inverse;
            hdCamera.mainViewConstants.nonJitteredViewProjMatrix = _savedCleanNonJitteredViewProj;

            float aspect = HDUtils.ProjectionMatrixAspect(in gpuJitteredProj);
            hdCamera.mainViewConstants.pixelCoordToViewDirWS =
                hdCamera.ComputePixelCoordToWorldSpaceViewDirectionMatrix(
                    hdCamera.mainViewConstants,
                    hdCamera.screenSize,
                    aspect,
                    cameraRelativeRendering: 1);

            if (hdCamera.m_XRViewConstants != null && hdCamera.m_XRViewConstants.Length > 0)
            {
                hdCamera.m_XRViewConstants[0] = hdCamera.mainViewConstants;
            }

            hdCamera.UpdateFrustum(in hdCamera.mainViewConstants);
            hdCamera.taaJitter = new Vector4(
                -jx,
                -jy,
                -jx / Math.Max(1, renderW),
                -jy / Math.Max(1, renderH));
        }

        _jitterActiveThisFrame = true;
    }

    private void RestoreJitterProjectionState(Camera camera, HDCamera? hdCamera)
    {
        if (!_jitterActiveThisFrame || camera == null)
            return;

        if (_savedProjectionWasStandardPerspective)
        {
            camera.ResetProjectionMatrix();
        }
        else
        {
            camera.projectionMatrix = _savedProjection;
        }
        camera.nonJitteredProjectionMatrix = _savedNonJitteredProjection;
        camera.useJitteredProjectionMatrixForTransparentRendering = _savedTransparentJitter;

        if (_hasSavedCleanNonJitteredViewProj && hdCamera != null)
        {
            hdCamera.mainViewConstants.nonJitteredViewProjMatrix = _savedCleanNonJitteredViewProj;
            if (hdCamera.m_XRViewConstants != null && hdCamera.m_XRViewConstants.Length > 0)
            {
                hdCamera.m_XRViewConstants[0].nonJitteredViewProjMatrix = _savedCleanNonJitteredViewProj;
            }
        }

        _jitterActiveThisFrame = false;
        _hasSavedCleanNonJitteredViewProj = false;
    }

    private void OnEndCameraRendering(ScriptableRenderContext context, Camera camera)
    {
        if (_jitterActiveThisFrame && camera == _boundCamera && camera != null)
        {
            HDCamera? hdCamera = HDCamera.GetOrCreate(camera, 0);
            RestoreJitterProjectionState(camera, hdCamera);
        }
    }

    private static bool IsStandardPerspectiveProjection(Camera camera, in Matrix4x4 currentProj)
    {
        if (camera.orthographic || camera.usePhysicalProperties)
            return false;

        Matrix4x4 expected = Matrix4x4.Perspective(
            camera.fieldOfView,
            camera.aspect,
            camera.nearClipPlane,
            camera.farClipPlane);

        for (int i = 0; i < 16; i++)
        {
            if (Mathf.Abs(currentProj[i] - expected[i]) > 1e-4f)
                return false;
        }
        return true;
    }

    private void ApplyCameraOverrides(Camera camera, int renderW, int renderH, int displayW, int displayH)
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
        float amdMipBias = HdrpUpscaleMath.ComputeAmdMipBias(renderW, renderH, displayW, displayH);
        hdData.materialMipBias = Mathf.Clamp(_origMipBias + amdMipBias, HdrpUpscaleMath.MinMipBias, HdrpUpscaleMath.MaxMipBias);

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
        bool runFg = ShouldRunFrameGenerationNow();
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

        SomniumFrameFlags flags = SystemInfo.usesReversedZBuffer ? SomniumFrameFlags.DepthInverted : SomniumFrameFlags.None;
        if (resetHistory) flags |= SomniumFrameFlags.ResetHistory;
        if (_settings.SharpnessEnabled) flags |= SomniumFrameFlags.EnableSharpening;
        if (_settings.AutoReactiveMaskEnabled && _hasOpaqueThisFrame && _opaqueCaptureUnityFrame == Time.frameCount)
            flags |= SomniumFrameFlags.EnableAutoReactive;
        if (runFg) flags |= SomniumFrameFlags.EnableFrameGeneration;
        if (_settings.FrameGenUiMode == FrameGenUiMode.HudLess) flags |= SomniumFrameFlags.FrameGenHudLess;
        if (_settings.FrameGenAsyncCompute) flags |= SomniumFrameFlags.FrameGenAsyncCompute;
        if (_settings.AntiLag2Enabled) flags |= SomniumFrameFlags.EnableAntiLag2;
        if (_settings.FsrProvider == FsrProviderMode.Fsr4Experimental)
            flags |= SomniumFrameFlags.PreferFsr4;

        bool useOpaque = (flags & SomniumFrameFlags.EnableAutoReactive) != 0 && _opaqueStage != null;
        float preExposure = ReadHdrpPreExposure(ctx.hdCamera);
        _lastPreExposure = preExposure;
        HdrpUpscaleMath.ComputeMotionVectorScale(renderW, renderH, out float mvScaleX, out float mvScaleY);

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
            JitterOffsetX = (runUpscale && _jitterActiveThisFrame) ? _currentJitterPixels.x : 0f,
            JitterOffsetY = (runUpscale && _jitterActiveThisFrame) ? _currentJitterPixels.y : 0f,
            // Unity HDRP motion vectors are in UV space [0,1] pointing prev -> curr; FSR expects pixel-space curr -> prev
            MotionVectorScaleX = mvScaleX,
            MotionVectorScaleY = mvScaleY,
            // Clamp cameraNear >= 0.1f for FSR depth separation (matches LCFSR FsrCameraContract.MinimumNearPlane;
            // avoids Lethal Company's 0.03f nearClip triggering 4,700+ FFX depth-separation edge shimmer warnings).
            CameraNear = Mathf.Max(0.1f, cam.nearClipPlane),
            CameraFar = Mathf.Max(Mathf.Max(0.1f, cam.nearClipPlane) + 1f, cam.farClipPlane),
            CameraFovVerticalRadians = cam.fieldOfView * Mathf.Deg2Rad,
            FrameTimeDeltaMs = deltaMs,
            PreExposure = preExposure,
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
            Vector4 rtScale = ctx.hdCamera.historyRTHandleProperties.rtHandleScale;
            _logger.LogInfo(
                $"Somnium first frame dispatched: SR={runUpscale} ({renderW}x{renderH} -> {outW}x{outH}), " +
                $"colorBacking={colorRt.width}x{colorRt.height}, depthBacking={depthRt.width}x{depthRt.height}, " +
                $"mvBacking={mvRt.width}x{mvRt.height}, mvEnabled={_lastMotionVectorsEnabled}, " +
                $"jitter=({submission.JitterOffsetX:0.###},{submission.JitterOffsetY:0.###}), " +
                $"preExp={preExposure:0.###}, mipBias={ctx.hdCamera.globalMipBias:0.###}, " +
                $"rtScale=({rtScale.x:0.###},{rtScale.y:0.###}), FG={runFg}, AutoReactive={useOpaque}, Provider={_settings.FsrProvider}.");
        }

        _lastDispatchedFrameId = frameId;
        _lastDispatchedUnityFrame = Time.frameCount;
        _dispatchedUpscaleThisFrame = runUpscale;

        // Restore unjittered camera.projectionMatrix & nonJitteredViewProjMatrix RIGHT HERE at BeforePostProcess,
        // BEFORE HDRP's post-process RestoreNonJitteredPass runs UpdateAllViewConstants(false)!
        RestoreJitterProjectionState(cam, ctx.hdCamera);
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
            else
            {
                _hudPresenter.Restore();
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
        if (ShouldRunFrameGenerationNow() &&
            _settings.FrameGenUiMode == FrameGenUiMode.HudLess &&
            hudLessSource != null &&
            EnsureHudLessSrgbTarget(outW, outH))
        {
            // Unity D3D11 offscreen RTs are Y-inverted (row 0 = bottom), while DXGI SwapChain backbuffers are
            // right-side-up (row 0 = top). Flip Y during the linear->sRGB blit so FSR 3 FG HUD-less matches backbuffer.
            ctx.cmd.Blit(hudLessSource, _hudLessSrgbRt!, new Vector2(1f, -1f), new Vector2(0f, 1f));
            // Unbind _hudLessSrgbRt from D3D11 OMSetRenderTargets and restore HDRP's RT/viewport
            // BEFORE EventPrepareFrameGen reads _hudLessSrgbRt on native D3D11 / sidecar DX12!
            if (ctx.cameraColorBuffer != null && ctx.cameraDepthBuffer != null)
            {
                CoreUtils.SetRenderTarget(ctx.cmd, ctx.cameraColorBuffer, ctx.cameraDepthBuffer);
            }
            else if (ctx.cameraColorBuffer != null)
            {
                CoreUtils.SetRenderTarget(ctx.cmd, ctx.cameraColorBuffer);
            }
            else
            {
                ctx.cmd.SetRenderTarget(BuiltinRenderTextureType.None);
            }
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

    private float ReadHdrpPreExposure(HDCamera hdCamera)
    {
        try
        {
            if (RenderPipelineManager.currentPipeline is not HDRenderPipeline pipeline)
                return _lastPreExposure;

            RTHandle? exposureTexture = pipeline.GetExposureTexture(hdCamera);
            RenderTexture? exposureRt = exposureTexture?.rt;
            if (exposureRt == null || !exposureRt.IsCreated() ||
                exposureRt.width != 1 || exposureRt.height != 1)
            {
                return _lastPreExposure;
            }

            // Match HDRP 14's built-in DLSS integration: enqueue 1x1 GPU readback before consuming latest completed value
            hdCamera.RequestGpuExposureValue(exposureTexture);
            return HdrpUpscaleMath.NormalizePreExposure(hdCamera.GpuExposureValue());
        }
        catch
        {
            return 1.0f;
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

        bool applyLut = pipeline.m_ColorGradingFS || pipeline.m_TonemappingFS;
        ctx.cmd.SetComputeTextureParam(uber, _uberKernel, HDShaderIDs._LogLut3D, lut);
        ctx.cmd.SetComputeVectorParam(uber, HDShaderIDs._LogLut3D_Params, new Vector4(1f / lutSize, lutSize - 1f, postExposure, applyLut ? 1f : 0f));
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
        HDRenderPipelineRuntimeResources? defaultRes = pipeline.defaultResources;
        HDRenderPipelineRuntimeResources.ShaderResources? shaders = defaultRes != null ? defaultRes.shaders : null;
        ComputeShader? src = shaders != null ? shaders.uberPostCS : null;
        if (src == null)
            return false;

        if (_clonedUberCs != null && _sourceUberCs == src && _uberKernel >= 0)
            return true;

        if (_clonedUberCs != null)
            Object.Destroy(_clonedUberCs);

        _sourceUberCs = src;
        _clonedUberCs = Object.Instantiate(src);
        _clonedUberCs.hideFlags = HideFlags.HideAndDontSave;
        // Clear ALL keywords on the private clone (matches HDRP DoUberPost & LCFSR) so no stale BLOOM/VIGNETTE/DISTORTION/GAMMA2 keywords leak in
        _clonedUberCs.shaderKeywords = Array.Empty<string>();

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

        _uberInputStage = new RenderTexture(inDesc)
        {
            name = "Somnium_UberIn",
            filterMode = FilterMode.Bilinear,
            wrapMode = TextureWrapMode.Clamp,
            anisoLevel = 0,
            hideFlags = HideFlags.HideAndDontSave
        };
        _uberOutputStage = new RenderTexture(outDesc)
        {
            name = "Somnium_UberOut",
            filterMode = FilterMode.Bilinear,
            wrapMode = TextureWrapMode.Clamp,
            anisoLevel = 0,
            hideFlags = HideFlags.HideAndDontSave
        };
        _hudDisplayRt = new RenderTexture(hudDesc)
        {
            name = "Somnium_HudDisplay",
            filterMode = FilterMode.Bilinear,
            wrapMode = TextureWrapMode.Clamp,
            anisoLevel = 0,
            hideFlags = HideFlags.HideAndDontSave
        };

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
            filterMode = FilterMode.Bilinear,
            wrapMode = TextureWrapMode.Clamp,
            anisoLevel = 0,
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

    private void OnSceneLoaded(Scene scene, LoadSceneMode mode)
    {
        if (_disposed || !_settings.Enabled)
            return;

        ApplyGlobalAnisotropicFiltering();
        if (_settings.WorldTextFilteringEnabled)
        {
            ApplyWorldTextFontAtlasFiltering();
        }
    }

    private void ApplyGlobalAnisotropicFiltering()
    {
        if (!_anisotropicOverridden)
        {
            _origAnisotropicFiltering = QualitySettings.anisotropicFiltering;
            _anisotropicOverridden = true;
        }

        if (QualitySettings.anisotropicFiltering != AnisotropicFiltering.ForceEnable)
        {
            QualitySettings.anisotropicFiltering = AnisotropicFiltering.ForceEnable;
        }
    }

    private void RestoreGlobalAnisotropicFiltering()
    {
        if (!_anisotropicOverridden)
            return;

        QualitySettings.anisotropicFiltering = _origAnisotropicFiltering;
        _anisotropicOverridden = false;
    }

    private void ApplyWorldTextFontAtlasFiltering()
    {
        try
        {
            PruneDeadFontAtlasRecords();
            int upgradedCount = 0;

            TMP_FontAsset[] tmpFonts = Resources.FindObjectsOfTypeAll<TMP_FontAsset>();
            foreach (TMP_FontAsset fontAsset in tmpFonts)
            {
                if (fontAsset == null)
                    continue;

                if (fontAsset.atlasTexture is Texture2D primaryAtlas)
                {
                    upgradedCount += UpgradeFontAtlasTexture(primaryAtlas) ? 1 : 0;
                }

                Texture2D[]? atlases = fontAsset.atlasTextures;
                if (atlases != null)
                {
                    for (int i = 0; i < atlases.Length; i++)
                    {
                        if (atlases[i] != null)
                        {
                            upgradedCount += UpgradeFontAtlasTexture(atlases[i]) ? 1 : 0;
                        }
                    }
                }
            }

            Font[] legacyFonts = Resources.FindObjectsOfTypeAll<Font>();
            foreach (Font font in legacyFonts)
            {
                if (font != null && font.material != null && font.material.mainTexture is Texture2D fontTex)
                {
                    upgradedCount += UpgradeFontAtlasTexture(fontTex) ? 1 : 0;
                }
            }

            Texture2D[] textures = Resources.FindObjectsOfTypeAll<Texture2D>();
            foreach (Texture2D tex in textures)
            {
                if (tex == null || (tex.anisoLevel >= 16 && tex.filterMode == FilterMode.Trilinear))
                    continue;

                if (IsLikelyFontAtlasTextureName(tex.name, tex.filterMode))
                {
                    upgradedCount += UpgradeFontAtlasTexture(tex) ? 1 : 0;
                }
            }

            if (upgradedCount > 0 && (!_loggedFontAtlasUpgrade || _settings.VerboseLogging))
            {
                _loggedFontAtlasUpgrade = true;
                _logger.LogInfo($"Somnium upgraded {upgradedCount} world-space font atlas texture(s) to Trilinear + 16x Anisotropic Filtering.");
            }
        }
        catch (Exception ex)
        {
            _logger.LogWarning($"World-space font atlas filtering scan skipped: {ex.Message}");
        }
    }

    private bool UpgradeFontAtlasTexture(Texture2D tex)
    {
        if (tex == null || tex.width <= 1 || tex.height <= 1)
            return false;

        int id = tex.GetInstanceID();
        if (!_origFontAtlasStates.TryGetValue(id, out OriginalFontAtlasState existing) || !ReferenceEquals(existing.Texture, tex))
        {
            _origFontAtlasStates[id] = new OriginalFontAtlasState(tex, tex.filterMode, tex.anisoLevel);
        }

        bool changed = false;
        if (tex.filterMode != FilterMode.Trilinear)
        {
            tex.filterMode = FilterMode.Trilinear;
            changed = true;
        }
        if (tex.anisoLevel < 16)
        {
            tex.anisoLevel = 16;
            changed = true;
        }
        return changed;
    }

    private static bool IsLikelyFontAtlasTextureName(string? name, FilterMode currentFilter)
    {
        if (string.IsNullOrEmpty(name))
            return false;

        if (name.IndexOf("SDF", StringComparison.OrdinalIgnoreCase) >= 0 ||
            name.IndexOf("Font", StringComparison.OrdinalIgnoreCase) >= 0)
        {
            return true;
        }

        if (currentFilter != FilterMode.Point &&
            name.IndexOf("Atlas", StringComparison.OrdinalIgnoreCase) >= 0 &&
            name.IndexOf("Shadow", StringComparison.OrdinalIgnoreCase) < 0 &&
            name.IndexOf("Light", StringComparison.OrdinalIgnoreCase) < 0 &&
            name.IndexOf("Cookie", StringComparison.OrdinalIgnoreCase) < 0 &&
            name.IndexOf("Decal", StringComparison.OrdinalIgnoreCase) < 0)
        {
            return true;
        }

        return false;
    }

    private void RestoreWorldTextFontAtlasFiltering()
    {
        if (_origFontAtlasStates.Count == 0)
            return;

        foreach (OriginalFontAtlasState state in _origFontAtlasStates.Values)
        {
            try
            {
                if (state.Texture != null)
                {
                    state.Texture.filterMode = state.FilterMode;
                    state.Texture.anisoLevel = state.AnisoLevel;
                }
            }
            catch
            {
                // Ignore destroyed Unity textures on unload
            }
        }

        _origFontAtlasStates.Clear();
    }

    private void PruneDeadFontAtlasRecords()
    {
        if (_origFontAtlasStates.Count == 0)
            return;

        List<int>? dead = null;
        foreach (var kv in _origFontAtlasStates)
        {
            if (kv.Value.Texture == null)
            {
                dead ??= new List<int>();
                dead.Add(kv.Key);
            }
        }

        if (dead == null)
            return;

        foreach (int id in dead)
            _origFontAtlasStates.Remove(id);
    }

    private readonly struct OriginalFontAtlasState
    {
        public Texture2D Texture { get; }
        public FilterMode FilterMode { get; }
        public int AnisoLevel { get; }

        public OriginalFontAtlasState(Texture2D texture, FilterMode filterMode, int anisoLevel)
        {
            Texture = texture;
            FilterMode = filterMode;
            AnisoLevel = anisoLevel;
        }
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
        Canvas.willRenderCanvases -= OnWillRenderCanvases;
        SceneManager.sceneLoaded -= OnSceneLoaded;

        RestoreCameraOverrides();
        RestoreGlobalAnisotropicFiltering();
        RestoreWorldTextFontAtlasFiltering();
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
