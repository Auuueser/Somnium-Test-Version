using System;
using System.Reflection;
using BepInEx.Bootstrap;
using BepInEx.Logging;
using HarmonyLib;
using Somnium.Core;
using UnityEngine;

namespace Somnium.Plugin;

/// <summary>Pause only competing resolution writes while Somnium owns the local gameplay textures.</summary>
internal sealed class ResolutionCompatibility : IDisposable
{
    private const string PatchId = SomniumConstants.PluginGuid + ".resolution";
    private static SomniumResolutionController? s_owner;
    private readonly ManualLogSource _log;
    private Harmony? _patch;
    private FieldInfo? _hdResolution;
    private bool _pausedHd;

    public ResolutionCompatibility(ManualLogSource log)
    {
        _log = log;
        try
        {
            var type = FindType(SomniumConstants.FixCameraResolutionsGuid,
                "Rumi.FixCameraResolutions.Resolutions.FCRResPatches");
            if (type != null)
            {
                var update = AccessTools.Method(type, "UpdateRenderTexture", new[] { typeof(RenderTexture) });
                if (update == null || !update.IsStatic || update.ReturnType != typeof(void))
                    throw new MissingMethodException(type.FullName, "UpdateRenderTexture");

                _patch = new Harmony(PatchId);
                _patch.Patch(update, prefix: new HarmonyMethod(typeof(ResolutionCompatibility), nameof(AllowResize)));
                _log.LogInfo("FixCameraResolution integration ready.");
            }
        }
        catch (Exception ex)
        {
            _log.LogWarning($"FixCameraResolution integration unavailable. Using pre-render checks. {ex.Message}");
        }

        const string hdType = "HDLethalCompany.Patch.GraphicsPatch";
        var hd = FindType(SomniumConstants.HdLethalCompanyGuid, hdType)
            ?? FindType(SomniumConstants.HdLethalCompanyLegacyGuid, hdType);
        var field = hd?.GetField("m_enableResolutionFix", BindingFlags.Public | BindingFlags.Static);
        if (field != null && field.FieldType == typeof(bool) && !field.IsInitOnly && !field.IsLiteral)
        {
            _hdResolution = field;
            _log.LogInfo("HDLethalCompany resolution integration ready.");
        }
    }

    private static Type? FindType(string guid, string name)
    {
        if (Chainloader.PluginInfos.TryGetValue(guid, out var plugin) && plugin.Instance != null)
            return plugin.Instance.GetType().Assembly.GetType(name, false);
        return null;
    }

    // FCR releases even correctly sized textures. Do not let it discard a live gameplay buffer.
    private static bool AllowResize(RenderTexture __0) =>
        s_owner == null || __0 == null || !s_owner.Owns(__0);

    public void SetOwner(SomniumResolutionController? owner)
    {
        if (ReferenceEquals(s_owner, owner)) return;
        s_owner = owner;
        if (_hdResolution == null) return;
        try
        {
            // HDLC 1.5.x uses a runtime switch for both its resize and legacy scan-node scaling.
            // Leave its config file and all other graphics features untouched.
            if (owner != null && _hdResolution.GetValue(null) is true)
            {
                _hdResolution.SetValue(null, false);
                _pausedHd = true;
            }
            else if (owner == null && _pausedHd)
            {
                _hdResolution.SetValue(null, true);
                _pausedHd = false;
            }
        }
        catch (Exception ex)
        {
            _log.LogWarning($"HDLethalCompany resolution switch unavailable. Using pre-render checks. {ex.Message}");
            _hdResolution = null;
        }
    }

    public void Dispose()
    {
        SetOwner(null);
        _patch?.UnpatchSelf();
    }
}
