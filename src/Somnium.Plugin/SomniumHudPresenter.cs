using System.Collections.Generic;
using UnityEngine;
using UnityEngine.UI;

namespace Somnium.Plugin;

/// <summary>
/// Safely swaps Lethal Company's HUD world RawImage (HUDManager.Instance.playerScreenTexture)
/// to Somnium's upscaled display-domain RenderTexture while keeping HUD/UI at native output resolution.
/// Handles Terminal.Update() resets (including playerScreenTexHighRes) and restores cleanly on disable or shutdown.
/// </summary>
internal sealed class SomniumHudPresenter
{
    private readonly HashSet<Texture> _knownGameTextures = new();
    private RawImage? _capturedRawImage;
    private Texture? _originalGameTexture;
    private Texture? _latestGameTexture;
    private RenderTexture? _installedOutput;

    public bool IsPresenting =>
        _capturedRawImage != null &&
        _installedOutput != null &&
        _installedOutput.IsCreated() &&
        _capturedRawImage.texture == _installedOutput;

    public void ObserveCameraTarget(Texture? cameraTarget)
    {
        if (cameraTarget != null && cameraTarget != _installedOutput)
        {
            _latestGameTexture = cameraTarget;
            _knownGameTextures.Add(cameraTarget);
        }

        IngamePlayerSettings? settings = IngamePlayerSettings.Instance;
        RenderTexture? settingsTex = settings != null ? settings.playerGameplayScreenTex : null;
        if (settingsTex != null && settingsTex != _installedOutput)
        {
            _knownGameTextures.Add(settingsTex);
        }
    }

    public bool Present(RenderTexture? output)
    {
        if (output == null || !output.IsCreated())
            return false;

        HUDManager? hud = HUDManager.Instance;
        RawImage? screen = hud != null ? hud.playerScreenTexture : null;
        if (screen == null)
            return false;

        if (_capturedRawImage == null || _capturedRawImage != screen)
        {
            Restore();
            _capturedRawImage = screen;
            _originalGameTexture = screen.texture;
            if (_originalGameTexture != null && _originalGameTexture != output)
            {
                _knownGameTextures.Add(_originalGameTexture);
            }
            if (_latestGameTexture == null)
            {
                _latestGameTexture = _originalGameTexture;
            }
        }

        output.filterMode = FilterMode.Bilinear;
        output.wrapMode = TextureWrapMode.Clamp;
        output.anisoLevel = 0;

        if (screen.texture != output)
        {
            if (screen.texture != null && screen.texture != _installedOutput)
            {
                _latestGameTexture = screen.texture;
                _knownGameTextures.Add(screen.texture);
            }
            screen.texture = output;
        }

        // CRITICAL: RawImage.texture setter only calls SetMaterialDirty() (deferred to next Canvas.willRenderCanvases).
        // When Present() runs in AfterPostProcess (after willRenderCanvases already ran and baked Terminal.Update()'s
        // raw low-res jittered playerScreenTex), we MUST also push the texture straight to CanvasRenderer so UICamera
        // actually draws Somnium_HudDisplay instead of the raw jittered camera RT!
        SyncCanvasRendererTexture(screen, output);

        _installedOutput = output;
        return true;
    }

    public void RefreshBeforeUiRender()
    {
        if (_capturedRawImage == null || _installedOutput == null || !_installedOutput.IsCreated())
            return;

        HUDManager? hud = HUDManager.Instance;
        RawImage? screen = hud != null ? hud.playerScreenTexture : null;
        if (screen == null || screen != _capturedRawImage)
            return;

        // Shipped Terminal.Update() overwrites playerScreenTexture back to playerScreenTex or playerScreenTexHighRes every frame.
        Texture? current = screen.texture;
        if (current != _installedOutput && IsKnownGameTexture(current))
        {
            screen.texture = _installedOutput;
        }

        if (screen.texture == _installedOutput)
        {
            SyncCanvasRendererTexture(screen, _installedOutput);
        }
    }

    private static void SyncCanvasRendererTexture(RawImage screen, Texture? tex)
    {
        CanvasRenderer? cr = screen.canvasRenderer;
        if (cr != null && tex != null)
        {
            cr.SetTexture(tex);
        }
    }

    private bool IsKnownGameTexture(Texture? tex)
    {
        if (tex == null)
            return false;
        if (tex == _latestGameTexture || tex == _originalGameTexture)
            return true;
        if (_knownGameTextures.Contains(tex))
            return true;

        IngamePlayerSettings? settings = IngamePlayerSettings.Instance;
        RenderTexture? settingsTex = settings != null ? settings.playerGameplayScreenTex : null;
        return settingsTex != null && tex == settingsTex;
    }

    public void Restore()
    {
        try
        {
            if (_capturedRawImage != null && _installedOutput != null && _capturedRawImage.texture == _installedOutput)
            {
                Texture? fallback = _latestGameTexture != null ? _latestGameTexture : _originalGameTexture;
                _capturedRawImage.texture = fallback;
                SyncCanvasRendererTexture(_capturedRawImage, fallback);
            }
        }
        catch
        {
            // Ignore destroyed Unity objects on scene unload / quit
        }
        finally
        {
            _capturedRawImage = null;
            _originalGameTexture = null;
            _installedOutput = null;
            _knownGameTextures.Clear();
        }
    }
}
