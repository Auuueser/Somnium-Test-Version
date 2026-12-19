using System;
using Somnium.Core;
using UnityEngine;
using UnityEngine.InputSystem;
using UnityEngine.InputSystem.LowLevel;

namespace Somnium.Plugin;

internal sealed class CompatibilityPopup : IDisposable
{
    private readonly CompatibilityNotice _notice = new();
    private readonly SomniumConfig _config;
    private readonly string _gpu = SystemInfo.graphicsDeviceName;
    private Keyboard? _held;
    private bool _listening;
    private float _opened;
    private string _title = "", _detail = "";
    private GUIStyle? _label;
    private Font? _font;
    private Texture2D? _warning;

    public CompatibilityPopup(SomniumConfig config) => _config = config;

    private bool Visible => _notice.Visible != CompatibilityIssue.None;

    public void Observe(in SomniumRuntimeStatus status, ProxySetup setup)
    {
        var network = GameNetworkManager.Instance;
        var player = network != null ? network.localPlayerController : null;
        // The rendering pipeline may already be disabled on unsupported hardware.
        bool playing = player != null && player.isPlayerControlled && !player.isPlayerDead &&
            (player.quickMenuManager == null || !player.quickMenuManager.isMenuOpen);
        var previous = _notice.Visible;
        _notice.Observe(_config.Enabled.Value, playing,
            _config.SuperResolutionEnabled.Value && _config.QualityMode.Value != UpscaleQualityMode.Off,
            _config.FsrProvider.Value, _config.FrameGenerationEnabled.Value, status, setup);
        if (previous == _notice.Visible) return;
        if (Visible)
        {
            (_title, _detail) = _notice.Message(_config.UseChinese, status);
            if (previous == CompatibilityIssue.None) _opened = Time.unscaledTime;
        }
        UpdateListener();
    }

    private void UpdateListener()
    {
        bool listen = Visible || _held != null;
        if (listen == _listening) return;
        if (listen) InputSystem.onEvent += OnInput;
        else InputSystem.onEvent -= OnInput;
        _listening = listen;
    }

    private void OnInput(InputEventPtr evt, InputDevice device)
    {
        if (device is not Keyboard keyboard || (!evt.IsA<StateEvent>() && !evt.IsA<DeltaStateEvent>()) ||
            !keyboard.escapeKey.ReadValueFromEvent(evt, out float value))
            return;
        if (value < 0.5f)
        {
            if (keyboard == _held) _held = null;
            return;
        }
        if (!Visible && keyboard != _held) return;
        if (_held == null && keyboard.escapeKey.isPressed) return;

        // Clear only Esc in this event before the game's menu action sees it.
        keyboard.escapeKey.WriteValueIntoEvent(0f, evt);
        _held = keyboard;
        _notice.Dismiss();
    }

    public void Draw()
    {
        if (_held != null && (!_held.added || !Application.isFocused)) _held = null;
        if (!Visible)
        {
            UpdateListener();
            return;
        }
        if (Event.current.type != EventType.Repaint) return;
        if (_label == null) CreateStyles();

        float scale = Mathf.Min(Mathf.Clamp(Screen.height / 1080f, 0.83f, 2.5f),
            Screen.width / 560f, Screen.height / 230f);
        float fade = Mathf.SmoothStep(0f, 1f, (Time.unscaledTime - _opened) / 0.14f);
        float x = Mathf.Round((Screen.width - 520 * scale) / 2f);
        float y = Mathf.Round((Screen.height - 196 * scale) / 2f + 8f * (1f - fade));
        int depth = GUI.depth;
        Color saved = GUI.color;
        Matrix4x4 matrix = GUI.matrix;
        try
        {
            GUI.depth = -10000;
            GUI.matrix = Matrix4x4.TRS(new Vector3(x, y, 0), Quaternion.identity, new Vector3(scale, scale, 1));
            GUI.color = new Color(1, 1, 1, fade);
            RectFill(4, 6, 520, 196, new Color32(0, 0, 0, 92));
            RectFill(0, 0, 520, 196, new Color32(22, 23, 26, 251));
            RectFill(0, 0, 520, 4, Accent);
            Label(26, 16, 300, 24, "S O M N I U M", 14, Accent, true);
            bool installed = _notice.Visible == CompatibilityIssue.Installed || _notice.Visible == CompatibilityIssue.Updated;
            if (!installed) GUI.DrawTexture(new Rect(26, 56, 34, 30), _warning);
            float left = installed ? 26 : 74;
            Label(left, 44, 498 - left, 48, _title, 23, Color.white, true);
            Label(left, 89, 498 - left, 38, _detail, 17, new Color32(220, 222, 226, 255));
            RectFill(0, 139, 520, 57, new Color32(34, 36, 40, 255));
            Label(26, 150, 345, 34, _gpu, 15, new Color32(195, 199, 206, 255));
            RectFill(389, 154, 46, 26, new Color32(201, 204, 210, 255));
            RectFill(390, 155, 44, 24, new Color32(34, 36, 40, 255));
            Label(389, 154, 46, 26, "ESC", 14, Color.white, true, true);
            Label(445, 150, 68, 34, _config.UseChinese ? "关闭" : "Close", 15, Color.white);
        }
        finally
        {
            GUI.matrix = matrix;
            GUI.color = saved;
            GUI.depth = depth;
        }
    }

    private static readonly Color Accent = new Color32(255, 85, 43, 255);

    private static void RectFill(float x, float y, float w, float h, Color color)
    {
        Color previous = GUI.color;
        GUI.color = previous * color;
        GUI.DrawTexture(new Rect(x, y, w, h), Texture2D.whiteTexture);
        GUI.color = previous;
    }

    private void Label(float x, float y, float w, float h, string text, int size, Color color,
        bool bold = false, bool centered = false)
    {
        GUIStyle style = _label!;
        style.normal.textColor = color;
        style.fontStyle = bold ? FontStyle.Bold : FontStyle.Normal;
        style.alignment = centered ? TextAnchor.MiddleCenter : TextAnchor.MiddleLeft;
        style.fontSize = size;
        while (style.fontSize > 11 && style.CalcSize(new GUIContent(text)).x > w)
            style.fontSize--;
        GUI.Label(new Rect(x, y, w, h), text, style);
    }

    private void CreateStyles()
    {
        _font = Font.CreateDynamicFontFromOSFont(new[] { "Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI", "Arial" }, 20);
        _label = new GUIStyle(GUI.skin.label) { richText = false, wordWrap = false, padding = new RectOffset() };
        if (_font != null) _label.font = _font;

        _warning = new Texture2D(136, 120, TextureFormat.RGBA32, true) { hideFlags = HideFlags.HideAndDontSave };
        for (int y = 0; y < 120; y++)
        for (int x = 0; x < 136; x++)
        {
            int dx = Math.Abs(68 - x);
            bool mark = dx <= 6 && ((y >= 39 && y <= 76) || (y >= 17 && y <= 28));
            _warning.SetPixel(x, y, !mark && dx * 120 <= (119 - y) * 68 ? Accent : Color.clear);
        }
        _warning.Apply(true, true);
    }

    public void Dispose()
    {
        if (_listening) InputSystem.onEvent -= OnInput;
        if (_warning != null) UnityEngine.Object.Destroy(_warning);
        if (_font != null) UnityEngine.Object.Destroy(_font);
    }
}
