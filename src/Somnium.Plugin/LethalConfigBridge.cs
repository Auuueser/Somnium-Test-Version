using BepInEx.Bootstrap;
using BepInEx.Logging;
using Somnium.Core;

#if HAS_LETHAL_CONFIG
using LethalConfig;
using LethalConfig.ConfigItems;
using LethalConfig.ConfigItems.Options;
#endif

namespace Somnium.Plugin;

internal static class LethalConfigBridge
{
    public static void TryRegister(SomniumConfig cfg, ManualLogSource logger)
    {
#if HAS_LETHAL_CONFIG
        if (!Chainloader.PluginInfos.ContainsKey(SomniumConstants.LethalConfigGuid))
            return;

        RegisterInternal(cfg, logger);
#else
        _ = cfg;
        _ = logger;
#endif
    }

#if HAS_LETHAL_CONFIG
    private static void RegisterInternal(SomniumConfig cfg, ManualLogSource logger)
    {
        try
        {
            LethalConfigManager.SetModDescription(SomniumLocalization.ModDescription(cfg.UseChinese));

            // General
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.Enabled, false));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.GameFrameRateLimit, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<ResolutionControlMode>(cfg.ResolutionControl, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<OutputResolutionMode>(cfg.OutputMode, false));
            LethalConfigManager.AddConfigItem(new IntSliderConfigItem(cfg.CustomOutputWidth, new IntSliderOptions { Min = 640, Max = 7680, RequiresRestart = false }));
            LethalConfigManager.AddConfigItem(new IntSliderConfigItem(cfg.CustomOutputHeight, new IntSliderOptions { Min = 360, Max = 4320, RequiresRestart = false }));

            // Super Resolution
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.SuperResolutionEnabled, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<FsrProviderMode>(cfg.FsrProvider, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<UpscaleQualityMode>(cfg.QualityMode, false));
            LethalConfigManager.AddConfigItem(new FloatStepSliderConfigItem(cfg.CustomScaleRatio, new FloatStepSliderOptions { Min = 1.0f, Max = 3.0f, Step = 0.05f, RequiresRestart = false }));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.SharpnessEnabled, false));
            LethalConfigManager.AddConfigItem(new FloatStepSliderConfigItem(cfg.Sharpness, new FloatStepSliderOptions { Min = 0.0f, Max = 1.0f, Step = 0.05f, RequiresRestart = false }));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.AutoReactiveMask, false));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.WorldTextFiltering, false));

            // Frame Generation
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.FrameGenerationEnabled, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<FrameGenUiMode>(cfg.FrameGenUiMode, false));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.FrameGenAsyncCompute, false));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.FrameGenBypassInMenus, false));
            LethalConfigManager.AddConfigItem(new EnumDropDownConfigItem<FrameGenDebugViewMode>(cfg.FrameGenDebugView, false));

            // Anti-Lag 2
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.AntiLag2Enabled, false));
            LethalConfigManager.AddConfigItem(new IntSliderConfigItem(cfg.AntiLag2MaxFps, new IntSliderOptions { Min = 0, Max = 500, RequiresRestart = false }));

            // Diagnostics
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.OverlayEnabled, false));
            LethalConfigManager.AddConfigItem(new BoolCheckBoxConfigItem(cfg.VerboseLogging, false));

            logger.LogInfo("Registered Somnium live settings with LethalConfig.");
        }
        catch (System.Exception ex)
        {
            logger.LogWarning($"Optional LethalConfig registration skipped: {ex.Message}");
        }
    }
#endif
}
