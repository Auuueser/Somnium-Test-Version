using System;
using System.Globalization;
using BepInEx.Bootstrap;
using BepInEx.Configuration;
using Somnium.Core;
using UnityEngine.InputSystem;

namespace Somnium.Plugin;

internal sealed class SomniumConfig
{
    public bool UseChinese { get; }

    // General
    public ConfigEntry<bool> Enabled { get; }
    public ConfigEntry<bool> GameFrameRateLimit { get; }
    public ConfigEntry<ResolutionControlMode> ResolutionControl { get; }
    public ConfigEntry<OutputResolutionMode> OutputMode { get; }
    public ConfigEntry<int> CustomOutputWidth { get; }
    public ConfigEntry<int> CustomOutputHeight { get; }

    // Super Resolution (FSR 3.1.6 / experimental FSR 4.1.2 ML)
    public ConfigEntry<bool> SuperResolutionEnabled { get; }
    public ConfigEntry<FsrProviderMode> FsrProvider { get; }
    public ConfigEntry<UpscaleQualityMode> QualityMode { get; }
    public ConfigEntry<float> CustomScaleRatio { get; }
    public ConfigEntry<bool> SharpnessEnabled { get; }
    public ConfigEntry<float> Sharpness { get; }
    public ConfigEntry<bool> AutoReactiveMask { get; }
    public ConfigEntry<bool> WorldTextFiltering { get; }

    // Frame Generation (FSR 3)
    public ConfigEntry<bool> FrameGenerationEnabled { get; }
    public ConfigEntry<FrameGenUiMode> FrameGenUiMode { get; }
    public ConfigEntry<bool> FrameGenAsyncCompute { get; }
    public ConfigEntry<bool> FrameGenBypassInMenus { get; }
    public ConfigEntry<FrameGenDebugViewMode> FrameGenDebugView { get; }

    // AMD Anti-Lag 2
    public ConfigEntry<bool> AntiLag2Enabled { get; }
    public ConfigEntry<int> AntiLag2MaxFps { get; }

    // Diagnostics & Overlay
    public ConfigEntry<bool> OverlayEnabled { get; }
    public ConfigEntry<Key> OverlayToggleKey { get; }
    public ConfigEntry<bool> VerboseLogging { get; }

    public event Action? Changed;

    public SomniumConfig(ConfigFile config)
    {
        UseChinese = Chainloader.PluginInfos.ContainsKey(SomniumConstants.LcChineseProjectGuid)
            || Chainloader.PluginInfos.ContainsKey(SomniumConstants.LcChineseProjectLegacyGuid)
            || CultureInfo.CurrentUICulture.TwoLetterISOLanguageName.Equals("zh", StringComparison.OrdinalIgnoreCase);

        string P(string zh, string en) => SomniumLocalization.Pick(UseChinese, zh, en);

        Enabled = config.Bind("General", "Enabled", true,
            P("总开关：启用或停用 Somnium（超分辨率 / FSR 3 帧生成 / Anti-Lag 2）。",
              "Master switch for Somnium (Super Resolution / FSR 3 Frame Generation / Anti-Lag 2)."));

        GameFrameRateLimit = config.Bind("General", "GameFrameRateLimit", false,
            P("游戏帧率限制。关闭时在游玩中解除游戏限帧和垂直同步，开启时使用游戏设置。Anti-Lag 2 限帧独立生效。",
              "Use the game's FPS limit or VSync during gameplay. Off by default. The Anti-Lag 2 cap is independent."));

        ResolutionControl = config.Bind("General", "ResolutionControl", ResolutionControlMode.SomniumOwned,
            P("SomniumOwned 由 Somnium 优先控制游戏分辨率，停用后交还。ExternalModCompatible 优先使用 FixCameraResolution 或 HDLethalCompany。ObserveOnly 不改分辨率。",
              "SomniumOwned gives Somnium priority until disabled. ExternalModCompatible defers to FixCameraResolution or HDLethalCompany. ObserveOnly leaves resolution unchanged."));

        OutputMode = config.Bind("General", "OutputResolutionMode", OutputResolutionMode.Auto,
            P("输出分辨率模式：Auto=自动跟随当前显示器/窗口分辨率；Custom=使用下方自定义宽高。",
              "Target output resolution mode: Auto (follows display) or Custom."));

        CustomOutputWidth = config.Bind("General", "CustomOutputWidth", 2560,
            new ConfigDescription(
                P("自定义输出宽度（仅在 OutputResolutionMode=Custom 时生效）。",
                  "Custom output width (used when OutputResolutionMode=Custom)."),
                new AcceptableValueRange<int>(640, 7680)));

        CustomOutputHeight = config.Bind("General", "CustomOutputHeight", 1440,
            new ConfigDescription(
                P("自定义输出高度（仅在 OutputResolutionMode=Custom 时生效）。",
                  "Custom output height (used when OutputResolutionMode=Custom)."),
                new AcceptableValueRange<int>(360, 4320)));

        // Super Resolution
        SuperResolutionEnabled = config.Bind("SuperResolution", "Enabled", true,
            P("启用 AMD FidelityFX FSR 超分辨率（默认 FSR 3.1.6，可切换实验性 FSR 4.1.2 ML）。",
              "Enable AMD FidelityFX FSR Super Resolution (FSR 3.1.6 default, optional experimental FSR 4.1.2 ML)."));

        FsrProvider = config.Bind("SuperResolution", "FsrProvider", FsrProviderMode.Fsr3,
            SomniumLocalization.FsrProviderDescription(UseChinese));

        QualityMode = config.Bind("SuperResolution", "QualityMode", UpscaleQualityMode.Quality,
            P("超分辨率画质档位：Off(关闭)、NativeAA(1.0x原生抗锯齿)、Quality(1.5x质量)、Balanced(1.7x平衡)、Performance(2.0x性能)、UltraPerformance(3.0x超级性能)、Custom(自定义倍率)。",
              "FSR quality preset: Off, NativeAA (1.0x), Quality (1.5x), Balanced (1.7x), Performance (2.0x), UltraPerformance (3.0x), or Custom."));

        CustomScaleRatio = config.Bind("SuperResolution", "CustomScaleRatio", 1.5f,
            new ConfigDescription(
                P("自定义缩放倍率（1.0~3.0，仅在 QualityMode=Custom 时生效）。",
                  "Custom upscale ratio (1.0 to 3.0, used when QualityMode=Custom)."),
                new AcceptableValueRange<float>(1.0f, 3.0f)));

        SharpnessEnabled = config.Bind("SuperResolution", "SharpnessEnabled", true,
            P("启用 FSR RCAS 锐化。",
              "Enable FSR RCAS sharpening pass."));

        Sharpness = config.Bind("SuperResolution", "Sharpness", 0.15f,
            new ConfigDescription(
                P("RCAS 锐化强度（0.0 ~ 1.0，默认 0.15 以避免细边过锐与闪烁）。",
                  "RCAS sharpening strength (0.0 to 1.0; default 0.15 avoids over-sharpened shimmer)."),
                new AcceptableValueRange<float>(0.0f, 1.0f)));

        AutoReactiveMask = config.Bind("SuperResolution", "AutoReactiveMask", false,
            P("开启全局柔顺自动响应遮罩（减轻透明粒子鬼影且不影响远景文字稳定；队友移动头顶名称已由精准名称遮罩自动防鬼影，无需为此开启本项）。",
              "Generate gentle global FSR auto-reactive mask for particles (moving teammate overhead nameplates are automatically de-ghosted even with this OFF)."));

        WorldTextFiltering = config.Bind("SuperResolution", "WorldTextFiltering", true,
            SomniumLocalization.WorldTextFilteringDescription(UseChinese));

        // Frame Generation
        FrameGenerationEnabled = config.Bind("FrameGeneration", "Enabled", true,
            P("关闭后立即停止补帧，重启游戏恢复原生输出。从原生输出开启帧生成需重启游戏。",
              "Turning off frame generation stops it immediately. Restart to restore native output or to enable frame generation from native output."));

        FrameGenUiMode = config.Bind("FrameGeneration", "UiMode", Core.FrameGenUiMode.HudLess,
            P("帧生成 UI 防重影模式：HudLess=传入无 HUD 纯世界画布，保护准星与界面清晰不拉扯（推荐）；BackbufferOnly=直接对最终画面插帧。",
              "Frame Generation UI handling: HudLess (feeds clean world buffer to keep crosshairs/HUD sharp, recommended) or BackbufferOnly."));

        FrameGenAsyncCompute = config.Bind("FrameGeneration", "AsyncCompute", SomniumSettings.DefaultFrameGenAsyncCompute,
            P("异步计算。让补帧与下一帧的渲染并行，可能提高帧率，也会增加显存占用。仅在帧生成开启时生效。",
              "Run Frame Generation alongside rendering the next frame. May increase FPS and uses more GPU memory. Requires Frame Generation."));

        FrameGenBypassInMenus = config.Bind("FrameGeneration", "BypassInMenus", true,
            P("在主菜单与加载界面自动旁路帧生成以防止界面闪烁。",
              "Automatically bypass Frame Generation in menus and loading screens."));

        FrameGenDebugView = config.Bind("FrameGeneration", "DebugView", FrameGenDebugViewMode.None,
            P("AMD 官方 FSR 3 帧生成调试视图（可用于实机验证插帧与步调）：None/TearLines/ResetIndicator/PacingOverlay/FullDebugView。",
              "AMD official FSR 3 Frame Generation debug overlay mode for verifying interpolation and pacing."));

        // Anti-Lag 2
        AntiLag2Enabled = config.Bind("AntiLag2", "Enabled", true,
            P("启用 AMD Radeon Anti-Lag 2 低延迟技术（在输入采样前精准限步，并与 FSR 3 帧生成联动；非 AMD 显卡自动静默降级）。",
              "Enable AMD Radeon Anti-Lag 2 low-latency pacing (cooperates with FSR 3 FG; safely ignored on non-AMD GPUs)."));

        AntiLag2MaxFps = config.Bind("AntiLag2", "MaxFps", 0,
            new ConfigDescription(
                P("Anti-Lag 2 内置低延迟帧率上限（0 = 不限帧）。建议在开启帧生成时设为显示器刷新率的一半略低（如 144Hz 设 68 或 0）。",
                  "Anti-Lag 2 integrated low-latency FPS cap (0 = unlimited)."),
                new AcceptableValueRange<int>(0, 1000)));

        // Diagnostics
        OverlayEnabled = config.Bind("Diagnostics", "OverlayEnabled", true,
            P("显示左上角 Somnium 实时状态与帧率浮窗（可按快捷键随时开关）。",
              "Show compact Somnium telemetry overlay."));

        OverlayToggleKey = config.Bind("Diagnostics", "OverlayToggleKey", Key.F10,
            P("切换状态浮窗显示/隐藏的快捷键（默认 F10）。",
              "Hotkey to toggle the telemetry overlay (default F10)."));

        VerboseLogging = config.Bind("Diagnostics", "VerboseLogging", false,
            P("输出详细诊断日志（排障时开启）。",
              "Enable verbose diagnostic logging."));

        // Hook SettingChanged for live updates
        config.SettingChanged += (_, _) => Changed?.Invoke();
    }

    public SomniumSettings ToSnapshot() => new()
    {
        Enabled = Enabled.Value,
        GameFrameRateLimit = GameFrameRateLimit.Value,
        ResolutionControl = ResolutionControl.Value,
        OutputMode = OutputMode.Value,
        CustomOutputWidth = CustomOutputWidth.Value,
        CustomOutputHeight = CustomOutputHeight.Value,
        SuperResolutionEnabled = SuperResolutionEnabled.Value,
        FsrProvider = FsrProvider.Value,
        QualityMode = QualityMode.Value,
        CustomScaleRatio = CustomScaleRatio.Value,
        SharpnessEnabled = SharpnessEnabled.Value,
        Sharpness = Sharpness.Value,
        AutoReactiveMaskEnabled = AutoReactiveMask.Value,
        WorldTextFilteringEnabled = WorldTextFiltering.Value,
        FrameGenerationEnabled = FrameGenerationEnabled.Value,
        FrameGenUiMode = FrameGenUiMode.Value,
        FrameGenAsyncCompute = FrameGenAsyncCompute.Value,
        FrameGenBypassInMenus = FrameGenBypassInMenus.Value,
        FrameGenDebugView = FrameGenDebugView.Value,
        AntiLag2Enabled = AntiLag2Enabled.Value,
        AntiLag2MaxFps = AntiLag2MaxFps.Value,
        OverlayEnabled = OverlayEnabled.Value,
        VerboseLogging = VerboseLogging.Value,
    };
}
