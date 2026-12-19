using System;
using System.Collections.Generic;
using BepInEx.Bootstrap;
using BepInEx.Logging;
using Somnium.Core;
using UnityEngine;
using Object = UnityEngine.Object;

namespace Somnium.Plugin;

/// <summary>
/// Manages gameplay and terminal RenderTexture dimensions directly via publicized game types
/// (no FixCameraResolution or HDLethalCompany required, while remaining backward-compatible with both).
/// </summary>
internal sealed class SomniumResolutionController : IDisposable
{
    private readonly ManualLogSource _logger;
    private readonly bool _externalResolutionModPresent;
    private readonly Dictionary<int, OriginalTextureRecord> _originals = new();

    private ResolutionPlan _currentPlan;
    private bool _hasPlan;
    private readonly ResolutionCompatibility _compatibility;
    private int _lastSceneHandle = int.MinValue;
    private Terminal[]? _cachedTerminals;

    public ResolutionPlan CurrentPlan => _currentPlan;
    public bool ExternalResolutionModPresent => _externalResolutionModPresent;

    public SomniumResolutionController(ManualLogSource logger)
    {
        _logger = logger;
        _compatibility = new ResolutionCompatibility(logger);
        _externalResolutionModPresent =
            Chainloader.PluginInfos.ContainsKey(SomniumConstants.FixCameraResolutionsGuid) ||
            Chainloader.PluginInfos.ContainsKey(SomniumConstants.HdLethalCompanyGuid) ||
            Chainloader.PluginInfos.ContainsKey(SomniumConstants.HdLethalCompanyLegacyGuid);

        if (_externalResolutionModPresent)
        {
            _logger.LogInfo("Detected external resolution mod (FixCameraResolutions / HDLethalCompany). ResolutionControl config determines ownership.");
        }
    }

    public ResolutionPlan Refresh(SomniumSettings settings, Camera? gameplayCamera, bool forceImmediate = false)
    {
        int dispW = Screen.width > 320 ? Screen.width : Screen.currentResolution.width;
        int dispH = Screen.height > 180 ? Screen.height : Screen.currentResolution.height;

        ResolutionPlan plan = ResolutionPlanner.ComputePlan(
            dispW, dispH,
            settings.OutputMode,
            settings.CustomOutputWidth,
            settings.CustomOutputHeight,
            settings.Enabled && settings.SuperResolutionEnabled,
            settings.QualityMode,
            settings.CustomScaleRatio,
            settings.Enabled ? settings.ResolutionControl : ResolutionControlMode.ObserveOnly,
            _externalResolutionModPresent);

        if (!plan.ShouldResizeGameplayTexture)
        {
            if (_originals.Count != 0)
            {
                Restore();
            }
            _currentPlan = plan;
            _hasPlan = true;
            return plan;
        }

        int sceneHandle = gameplayCamera != null ? gameplayCamera.gameObject.scene.handle : int.MinValue;
        bool sceneChanged = sceneHandle != int.MinValue && sceneHandle != _lastSceneHandle;
        if (sceneHandle != int.MinValue)
            _lastSceneHandle = sceneHandle;

        bool planChanged = !_hasPlan || !_currentPlan.Equals(plan);
        bool resizedAny = false;

        _compatibility.SetOwner(settings.ResolutionControl == ResolutionControlMode.SomniumOwned ? this : null);

        // 1. Primary gameplay RenderTexture owned by IngamePlayerSettings (O(1) per-frame guard against FixCameraResolutions / SetPixelResolution)
        IngamePlayerSettings? gameSettings = IngamePlayerSettings.Instance;
        RenderTexture? primary = gameSettings != null ? gameSettings.playerGameplayScreenTex : null;
        if (primary != null)
        {
            resizedAny |= ResizeRenderTexture(primary, plan.RenderWidth, plan.RenderHeight);
        }

        // 2. Active gameplay camera targetTexture if different (O(1) per-frame check)
        RenderTexture? target = gameplayCamera != null ? gameplayCamera.targetTexture : null;
        if (target != null && !ReferenceEquals(target, primary))
        {
            resizedAny |= ResizeRenderTexture(target, plan.RenderWidth, plan.RenderHeight);
        }

        // 3. Terminal screen textures (cache Terminal[] and only rescan on scene/plan change or dead ref — avoids periodic FindObjectsOfType hitches)
        bool needTerminalRescan = forceImmediate || planChanged || sceneChanged || _cachedTerminals == null;
        if (!needTerminalRescan && _cachedTerminals != null)
        {
            for (int i = 0; i < _cachedTerminals.Length; i++)
            {
                if (_cachedTerminals[i] == null)
                {
                    needTerminalRescan = true;
                    break;
                }
            }
        }
        if (needTerminalRescan)
        {
            PruneDeadRecords();
            _cachedTerminals = Object.FindObjectsOfType<Terminal>(includeInactive: true);
        }
        if (_cachedTerminals != null)
        {
            for (int i = 0; i < _cachedTerminals.Length; i++)
            {
                Terminal term = _cachedTerminals[i];
                if (term == null)
                    continue;
                if (term.playerScreenTex != null)
                    resizedAny |= ResizeRenderTexture(term.playerScreenTex, plan.RenderWidth, plan.RenderHeight);
                if (term.playerScreenTexHighRes != null)
                    resizedAny |= ResizeRenderTexture(term.playerScreenTexHighRes, plan.RenderWidth, plan.RenderHeight);
            }
        }

        if (planChanged)
        {
            _logger.LogInfo($"Somnium resolution plan updated: {plan}");
        }

        _currentPlan = plan;
        _hasPlan = true;

        if (resizedAny)
        {
            ResetCameraAspects(gameplayCamera);
        }

        return plan;
    }

    internal bool Owns(RenderTexture target) =>
        _originals.TryGetValue(target.GetInstanceID(), out var record) && record.Texture == target;

    // Called after LateUpdate, before HDRP calculates camera dimensions. Other mods may have
    // replaced the texture or changed its size since the early update, even without a config event.
    public void BeforeRender(SomniumSettings settings, Camera camera)
    {
        if (!_hasPlan || !_currentPlan.ShouldResizeGameplayTexture ||
            settings.ResolutionControl != ResolutionControlMode.SomniumOwned) return;

        var game = IngamePlayerSettings.Instance;
        if (NeedsResize(camera.targetTexture) ||
            (game != null && NeedsResize(game.playerGameplayScreenTex)))
        {
            Refresh(settings, camera);
            return;
        }

        if (_cachedTerminals == null) return;
        foreach (var terminal in _cachedTerminals)
        {
            if (terminal != null && (NeedsResize(terminal.playerScreenTex) || NeedsResize(terminal.playerScreenTexHighRes)))
            {
                Refresh(settings, camera);
                return;
            }
        }
    }

    private bool NeedsResize(RenderTexture? rt) => rt != null &&
        (rt.width != _currentPlan.RenderWidth || rt.height != _currentPlan.RenderHeight);

    public void Dispose()
    {
        Restore();
        _compatibility.Dispose();
    }

    public void Restore()
    {
        _compatibility.SetOwner(null);
        _hasPlan = false;
        _cachedTerminals = null;
        if (_originals.Count == 0) return;

        foreach (OriginalTextureRecord rec in _originals.Values)
        {
            try
            {
                if (rec.Texture != null &&
                    (rec.Texture.width != rec.OriginalWidth || rec.Texture.height != rec.OriginalHeight))
                {
                    ResizeTextureStorage(rec.Texture, rec.OriginalWidth, rec.OriginalHeight);
                }
            }
            catch
            {
                // Ignore destroyed Unity objects during shutdown
            }
        }

        _originals.Clear();
        ResetCameraAspects(null);
        _logger.LogInfo("Somnium restored original gameplay RenderTexture dimensions.");
    }

    private bool ResizeRenderTexture(RenderTexture rt, int targetW, int targetH)
    {
        int id = rt.GetInstanceID();
        if (!_originals.TryGetValue(id, out OriginalTextureRecord? rec) || !ReferenceEquals(rec.Texture, rt))
        {
            _originals[id] = new OriginalTextureRecord(rt, rt.width, rt.height);
        }

        if (rt.width == targetW && rt.height == targetH)
            return false;

        ResizeTextureStorage(rt, targetW, targetH);
        return true;
    }

    private static void ResizeTextureStorage(RenderTexture rt, int width, int height)
    {
        bool wasActive = RenderTexture.active == rt;
        if (wasActive)
            RenderTexture.active = null;

        bool wasCreated = rt.IsCreated();
        if (wasCreated)
            rt.Release();

        rt.width = width;
        rt.height = height;

        if (wasCreated)
            rt.Create();

        if (wasActive)
            RenderTexture.active = rt;
    }

    private static void ResetCameraAspects(Camera? preferred)
    {
        if (preferred != null)
            preferred.ResetAspect();

        StartOfRound? sor = StartOfRound.Instance;
        Camera? active = sor != null ? sor.activeCamera : null;
        if (active != null && active != preferred)
            active.ResetAspect();

        GameNetworkManager? gnm = GameNetworkManager.Instance;
        GameNetcodeStuff.PlayerControllerB? localPlayer = gnm != null ? gnm.localPlayerController : null;
        Camera? localCam = localPlayer != null ? localPlayer.gameplayCamera : null;
        if (localCam != null && localCam != preferred && localCam != active)
            localCam.ResetAspect();
    }

    private void PruneDeadRecords()
    {
        List<int>? dead = null;
        foreach (var kv in _originals)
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
            _originals.Remove(id);
    }

    private sealed class OriginalTextureRecord
    {
        public RenderTexture Texture { get; }
        public int OriginalWidth { get; }
        public int OriginalHeight { get; }

        public OriginalTextureRecord(RenderTexture texture, int originalWidth, int originalHeight)
        {
            Texture = texture;
            OriginalWidth = originalWidth;
            OriginalHeight = originalHeight;
        }
    }
}
