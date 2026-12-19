using System;
using BepInEx.Configuration;
using Somnium.Core;
using UnityEngine;
using UnityEngine.InputSystem;
using UnityEngine.UI;
using Object = UnityEngine.Object;

namespace Somnium.Plugin;

/// <summary>Lives with the local player's pause canvas. Uses the same entries as LethalConfig.</summary>
internal sealed class SomniumQuickMenu : IDisposable
{
    private const int FirstRow = 50;
    // Leave room for the restart notice above the game's subtitle area.
    private const int RowHeight = 36;
    private const int RowStep = RowHeight + 4;
    private const int ButtonInset = (RowHeight - 32) / 2;
    private const int ProviderRow = FirstRow + 3 * RowStep;
    private const int QualityRow = ProviderRow + RowStep;
    private const int PanelHeight = FirstRow + 8 * RowStep + 4;
    private const int NoticeHeight = 34;
    private static readonly Color Accent = new(1f, .49f, .12f);
    private static readonly Color Surface = new(.20f, .13f, .10f);
    private static readonly Color Ink = new(.10f, .065f, .05f);
    private static readonly Color Paper = new(1f, .91f, .80f);
    private static readonly UpscaleQualityMode[] Modes =
        (UpscaleQualityMode[])Enum.GetValues(typeof(UpscaleQualityMode));

    private readonly SomniumConfig _config;
    private readonly SomniumHdrpPipeline _pipeline;
    private FrameGenerationRestart _pending;
    private Text _notice = null!;
    private QuickMenuManager? _menu;
    private Font? _font;
    private RectTransform? _root;
    private RectTransform _entry = null!;
    private RectTransform _panel = null!;
    private Action? _refresh;
    private bool _dirty;

    public SomniumQuickMenu(SomniumConfig config, SomniumHdrpPipeline pipeline)
    {
        _config = config;
        _pipeline = pipeline;
        _config.Changed += Invalidate;
    }

    private void Invalidate() => _dirty = true;
    private string T(string zh, string en) => _config.UseChinese ? zh : en;

    public void Tick()
    {
        var network = GameNetworkManager.Instance;
        var player = network != null ? network.localPlayerController : null;
        var menu = player != null ? player.quickMenuManager : null;
        if (menu == null || !menu.isMenuOpen || menu.mainButtonsPanel == null ||
            !menu.mainButtonsPanel.activeInHierarchy || menu.menuContainer == null)
        {
            if (_root != null && _root.gameObject.activeSelf)
            {
                _panel.gameObject.SetActive(false);
                _root.gameObject.SetActive(false);
            }
            return;
        }

        if (_root == null || _menu != menu)
        {
            var canvas = menu.menuContainer.GetComponentInParent<Canvas>();
            if (canvas == null) return;
            ClearView();
            _menu = menu;
            Build(canvas.transform, menu);
        }

        if (!_root!.gameObject.activeSelf) _root.gameObject.SetActive(true);
        // Both companion mods anchor 48-unit icons at the top right. They can load in either order.
        float top = 16;
        StackBelow("Enhanced Spectator Fear UI/Fear Menu Pixel Icon", ref top);
        StackBelow("AutoCruiserJump3 QuickMenu UI/Cruiser Menu Pixel Icon", ref top);
        _entry.anchoredPosition = new Vector2(-18, -top);
        if (!_panel.gameObject.activeSelf) return;

        var pending = _pipeline.PendingRestart;
        if (_dirty || pending != _pending)
        {
            _pending = pending;
            _notice.text = pending switch
            {
                FrameGenerationRestart.EnableGeneration =>
                    T("已保存，重启游戏后开启帧生成。", "Restart the game to enable frame generation."),
                FrameGenerationRestart.RestoreDirectOutput =>
                    T("帧生成已停止，重启游戏可恢复原生输出。", "FG stopped. Restart to restore native output."),
                _ => string.Empty
            };
            _panel.sizeDelta = new Vector2(374, PanelHeight + (pending == FrameGenerationRestart.None ? 0 : NoticeHeight));
        }
        var size = _root.rect.size;
        // Reserve the left side for the game's Resume / Settings buttons.
        float width = Mathf.Max(size.x * .42f - 76, 280);
        float scale = Mathf.Clamp(Mathf.Min(width / 374, (size.y - 32) / _panel.sizeDelta.y), .25f, 1);
        _panel.localScale = new Vector3(scale, scale, 1);
        var mouse = Mouse.current;
        if (mouse != null && mouse.leftButton.wasPressedThisFrame)
        {
            var canvas = _root.GetComponentInParent<Canvas>();
            var camera = canvas.renderMode == RenderMode.ScreenSpaceOverlay ? null : canvas.worldCamera;
            var point = mouse.position.ReadValue();
            if (!RectTransformUtility.RectangleContainsScreenPoint(_panel, point, camera) &&
                !RectTransformUtility.RectangleContainsScreenPoint(_entry, point, camera))
                _panel.gameObject.SetActive(false);
        }
        if (!_dirty) return;
        _dirty = false;
        _refresh?.Invoke();
    }

    private void StackBelow(string path, ref float top)
    {
        var icon = _root!.parent.Find(path) as RectTransform;
        if (icon != null && icon.gameObject.activeInHierarchy)
            top = Mathf.Max(top, -icon.anchoredPosition.y + icon.rect.height + 10);
    }

    private void Build(Transform canvas, QuickMenuManager menu)
    {
        if (_font == null)
            _font = Font.CreateDynamicFontFromOSFont(new[] { "Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI", "Arial" }, 20);
        _root = Rect(canvas, "Somnium QuickMenu UI", 0, 0, 0, 0);
        _root.anchorMin = Vector2.zero;
        _root.anchorMax = Vector2.one;
        _root.offsetMin = _root.offsetMax = Vector2.zero;

        var entry = ButtonAt(_root, "Somnium", 18, 16, 48, 48, TogglePanel, true);
        var template = menu.PleaseConfirmChangesSettingsPanelBackButton;
        if (template == null) template = menu.mainButtonsPanel.GetComponentInChildren<Button>(true);
        if (template != null && template.targetGraphic is Image source)
        {
            var image = entry.image;
            image.sprite = source.sprite;
            image.type = source.type;
            image.pixelsPerUnitMultiplier = source.pixelsPerUnitMultiplier;
        }
        _entry = (RectTransform)entry.transform;
        DrawMonitor(_entry);

        _panel = Rect(_root, "Quick settings", 76, 16, 374, PanelHeight, true);
        Paint(_panel, new Color(.084f, .055f, .042f, .98f), true);
        Paint(Rect(_panel, "Accent", 0, 0, 374, 3), Accent);
        Label(_panel, "SOMNIUM", 16, 8, 228, 38, 21, false).fontStyle = FontStyle.Bold;
        var close = ButtonAt(_panel, "Close", 328, 11, 32, 30, () => _panel.gameObject.SetActive(false));
        Label(close.transform, "×", 0, 0, 32, 30, 22);

        Toggle(FirstRow, "Enabled", T("模组开关", "Enable Somnium"), _config.Enabled);
        Toggle(FirstRow + RowStep, "Frame Generation", T("帧生成", "Frame generation"), _config.FrameGenerationEnabled);
        Toggle(FirstRow + 2 * RowStep, "Async Compute", T("异步计算", "Async compute"), _config.FrameGenAsyncCompute);
        Row(ProviderRow, T("超分版本", "Upscaler"));
        Provider(165, "FSR 3", FsrProviderMode.Fsr3);
        Provider(265, "FSR 4", FsrProviderMode.Fsr4Experimental);
        Row(QualityRow, T("画质模式", "Quality mode"));
        Stepper(165, "Previous", "<", -1);
        Stepper(328, "Next", ">", 1);
        var quality = Label(_panel, "", 196, QualityRow, 132, RowHeight, 14);
        quality.color = Accent;
        _refresh += () => quality.text = ModeLabel();
        Toggle(QualityRow + RowStep, "Anti-Lag 2", "AMD Anti-Lag 2", _config.AntiLag2Enabled);
        Toggle(QualityRow + 2 * RowStep, "Game FPS limit", T("游戏帧率限制", "Game FPS cap"), _config.GameFrameRateLimit);
        Toggle(QualityRow + 3 * RowStep, "FPS", T("帧率显示", "FPS overlay"), _config.OverlayEnabled);
        _notice = Label(_panel, "", 10, PanelHeight - 6, 354, NoticeHeight, 14);
        _notice.color = Accent;
        _notice.resizeTextForBestFit = true;
        _notice.resizeTextMinSize = 11;
        _notice.resizeTextMaxSize = 14;
        _panel.gameObject.SetActive(false);
    }

    private void TogglePanel()
    {
        _dirty = true;
        _root!.SetAsLastSibling();
        _panel.gameObject.SetActive(!_panel.gameObject.activeSelf);
    }

    private void Row(int y, string caption)
    {
        Paint(Rect(_panel, caption, 10, y, 354, RowHeight), new Color(1, .75f, .52f, .06f));
        Label(_panel, caption, 20, y, 145, RowHeight, 15, false);
    }

    private void Toggle(int y, string name, string caption, ConfigEntry<bool> setting)
    {
        Row(y, caption);
        var button = ButtonAt(_panel, name, 265, y + ButtonInset, 95, 32, () => setting.Value = !setting.Value);
        var value = Label(button.transform, "", 0, 0, 95, 32, 15);
        _refresh += () =>
        {
            value.text = setting.Value ? T("开启", "ON") : T("关闭", "OFF");
            Style(button, value, setting.Value);
        };
    }

    private void Provider(int x, string title, FsrProviderMode mode)
    {
        var button = ButtonAt(_panel, title, x, ProviderRow + ButtonInset, 95, 32, () => _config.FsrProvider.Value = mode);
        var label = Label(button.transform, title, 0, 0, 95, 32, 15);
        _refresh += () => Style(button, label, _config.FsrProvider.Value == mode);
    }

    private UpscaleQualityMode CurrentMode => _config.SuperResolutionEnabled.Value
        ? _config.QualityMode.Value : UpscaleQualityMode.Off;

    private string ModeLabel() => CurrentMode switch
    {
        UpscaleQualityMode.NativeAA => T("原生抗锯齿", "Native AA"),
        UpscaleQualityMode.Quality => T("质量", "Quality"),
        UpscaleQualityMode.Balanced => T("平衡", "Balanced"),
        UpscaleQualityMode.Performance => T("性能", "Performance"),
        UpscaleQualityMode.UltraPerformance => T("超级性能", "Ultra Performance"),
        UpscaleQualityMode.Custom => T("自定义", "Custom"),
        _ => T("关闭", "Off")
    };

    private void Stepper(int x, string name, string symbol, int direction)
    {
        var button = ButtonAt(_panel, name, x, QualityRow + ButtonInset, 32, 32, () =>
        {
            int index = Array.IndexOf(Modes, CurrentMode);
            var next = Modes[(index + direction + Modes.Length) % Modes.Length];
            _config.QualityMode.Value = next;
            _config.SuperResolutionEnabled.Value = next != UpscaleQualityMode.Off;
        });
        Label(button.transform, symbol, 0, 0, 32, 32, 18);
    }

    private static void Style(Button button, Text label, bool active)
    {
        label.color = active ? Ink : Paper;
        var colors = button.colors;
        colors.normalColor = colors.selectedColor = active ? Accent : Surface;
        colors.highlightedColor = active ? new Color(1, .70f, .35f) : new Color(.52f, .26f, .10f);
        colors.pressedColor = new Color(.72f, .37f, .13f);
        colors.fadeDuration = .05f;
        button.colors = colors;
    }

    private static RectTransform Rect(Transform parent, string name, float x, float y, float w, float h, bool right = false)
    {
        var rect = (RectTransform)new GameObject(name, typeof(RectTransform)).transform;
        rect.SetParent(parent, false);
        rect.anchorMin = rect.anchorMax = rect.pivot = new Vector2(right ? 1 : 0, 1);
        rect.anchoredPosition = new Vector2(right ? -x : x, -y);
        rect.sizeDelta = new Vector2(w, h);
        return rect;
    }

    private static Image Paint(RectTransform rect, Color color, bool hit = false)
    {
        var image = rect.gameObject.AddComponent<Image>();
        image.color = color;
        image.raycastTarget = hit;
        return image;
    }

    private static Button ButtonAt(Transform parent, string name, int x, int y, int w, int h, Action action, bool right = false)
    {
        var rect = Rect(parent, name, x, y, w, h, right);
        var image = Paint(rect, Color.white, true);
        var button = rect.gameObject.AddComponent<Button>();
        button.targetGraphic = image;
        button.navigation = new Navigation { mode = Navigation.Mode.None };
        button.onClick.AddListener(() => action());
        var colors = button.colors;
        colors.normalColor = colors.selectedColor = Surface;
        colors.highlightedColor = new Color(.45f, .24f, .11f);
        colors.pressedColor = Ink;
        button.colors = colors;
        return button;
    }

    private Text Label(Transform parent, string caption, int x, int y, int w, int h, int size, bool center = true)
    {
        var text = Rect(parent, "Text", x, y, w, h).gameObject.AddComponent<Text>();
        text.font = _font;
        text.text = caption;
        text.fontSize = size;
        text.alignment = center ? TextAnchor.MiddleCenter : TextAnchor.MiddleLeft;
        text.horizontalOverflow = HorizontalWrapMode.Overflow;
        text.color = Paper;
        text.raycastTarget = false;
        return text;
    }

    private static void DrawMonitor(RectTransform parent)
    {
        Paint(Rect(parent, "Display", 8, 10, 32, 23), Accent);
        Paint(Rect(parent, "Screen", 11, 13, 26, 17), Ink);
        Paint(Rect(parent, "Stand", 22, 33, 4, 3), Accent);
        Paint(Rect(parent, "Base", 16, 36, 16, 3), Accent);
        for (int i = 0; i < 2; i++)
        for (int row = -2; row <= 2; row++)
            Paint(Rect(parent, "Chevron", 20 + i * 8 - 2 * Math.Abs(row), 20 + 2 * row, 4, 3), Paper);
    }

    private void ClearView()
    {
        if (_root != null) Object.Destroy(_root.gameObject);
        _root = null;
        _menu = null;
        _refresh = null;
    }

    public void Dispose()
    {
        _config.Changed -= Invalidate;
        ClearView();
        if (_font != null) Object.Destroy(_font);
    }
}
