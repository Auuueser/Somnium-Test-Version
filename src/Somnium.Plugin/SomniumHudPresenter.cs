using UnityEngine;
using UnityEngine.UI;

namespace Somnium.Plugin;

/// <summary>
/// Safely swaps Lethal Company's HUD world RawImage (HUDManager.Instance.playerScreenTexture)
/// to Somnium's upscaled display-domain RenderTexture while keeping HUD/UI at native output resolution.
/// Handles Terminal.Update() resets and restores cleanly on disable or shutdown.
/// </summary>
internal sealed class SomniumHudPresenter
{
    private RawImage? _capturedRawImage;
    private Texture? _originalGameTexture;
    private Texture? _latestGameTexture;
    private RenderTexture? _installedOutput;

    public void ObserveCameraTarget(Texture? cameraTarget)
    {
        if (cameraTarget != null && cameraTarget != _installedOutput)
        {
            _latestGameTexture = cameraTarget;
        }
    }

    public bool Present(RenderTexture? output)
    {
        if (output == null || !output.IsCreated())
            return false;

        RawImage? screen = HUDManager.Instance?.playerScreenTexture;
        if (screen == null)
            return false;

        if (_capturedRawImage == null || _capturedRawImage != screen)
        {
            Restore();
            _capturedRawImage = screen;
            _originalGameTexture = screen.texture;
            _latestGameTexture ??= _originalGameTexture;
        }

        if (screen.texture != output)
        {
            if (screen.texture != null && screen.texture != _installedOutput)
            {
                _latestGameTexture = screen.texture;
            }
            screen.texture = output;
        }

        _installedOutput = output;
        return true;
    }

    public void RefreshBeforeUiRender()
    {
        if (_capturedRawImage == null || _installedOutput == null)
            return;

        RawImage? screen = HUDManager.Instance?.playerScreenTexture;
        if (screen == null || screen != _capturedRawImage)
            return;

        // Shipped Terminal.Update() can overwrite playerScreenTexture back to the low-res world RT
        if (screen.texture != _installedOutput &&
            (screen.texture == _latestGameTexture || screen.texture == _originalGameTexture))
        {
            screen.texture = _installedOutput;
        }
    }

    public void Restore()
    {
        try
        {
            if (_capturedRawImage != null && _installedOutput != null && _capturedRawImage.texture == _installedOutput)
            {
                _capturedRawImage.texture = _latestGameTexture ?? _originalGameTexture;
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
        }
    }
}
