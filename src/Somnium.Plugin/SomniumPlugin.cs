using System.IO;
using BepInEx;
using Somnium.Core;
using UnityEngine;

namespace Somnium.Plugin;

[BepInPlugin(SomniumConstants.PluginGuid, SomniumConstants.PluginName, SomniumConstants.PluginVersion)]
[BepInDependency(SomniumConstants.LethalConfigGuid, BepInDependency.DependencyFlags.SoftDependency)]
[BepInDependency(SomniumConstants.FixCameraResolutionsGuid, BepInDependency.DependencyFlags.SoftDependency)]
[BepInDependency(SomniumConstants.HdLethalCompanyGuid, BepInDependency.DependencyFlags.SoftDependency)]
public sealed class SomniumPlugin : BaseUnityPlugin
{
    // Keep static ownership so HideManagerGameObject=false destroying BepInEx_Manager on first scene load
    // NEVER disposes Somnium's live pipeline, overlay, or native bridge!
    private static SomniumConfig? s_config;
    private static NativeBridge? s_native;
    private static SomniumResolutionController? s_resController;
    private static SomniumHdrpPipeline? s_pipeline;
    private static SomniumOverlay? s_overlay;
    private static SomniumFrameDriver? s_driver;
    private static bool s_initialized;

    private void Awake()
    {
        if (s_initialized)
            return;
        s_initialized = true;

        string pluginDir = Path.GetDirectoryName(Info.Location) ?? Paths.PluginPath;
        s_config = new SomniumConfig(Config);
        LethalConfigBridge.TryRegister(s_config, Logger);

        s_native = new NativeBridge(Logger, pluginDir);
        s_native.EnsureFrameGenerationComponent(s_config.Enabled.Value, s_config.FrameGenerationEnabled.Value);
        s_resController = new SomniumResolutionController(Logger);
        s_pipeline = new SomniumHdrpPipeline(Logger, s_native, s_resController);
        s_pipeline.Install(s_config.ToSnapshot());

        s_overlay = new SomniumOverlay(s_native, s_pipeline, s_config);

        s_config.Changed += () =>
        {
            s_native?.EnsureFrameGenerationComponent(s_config.Enabled.Value, s_config.FrameGenerationEnabled.Value);
            s_pipeline?.UpdateSettings(s_config.ToSnapshot());
        };

        var driverHost = new GameObject("Somnium_EarlyFrameDriver");
        DontDestroyOnLoad(driverHost);
        driverHost.hideFlags = HideFlags.HideAndDontSave;
        s_driver = driverHost.AddComponent<SomniumFrameDriver>();
        s_driver.Bind(s_pipeline, s_overlay, s_config);

        Application.quitting += ShutdownRuntime;

        Logger.LogInfo($"{SomniumConstants.PluginName} {SomniumConstants.PluginVersion} loaded and bound to Application lifecycle.");
    }

    private static void ShutdownRuntime()
    {
        Application.quitting -= ShutdownRuntime;
        s_overlay?.Dispose();
        s_overlay = null;
        s_pipeline?.Dispose();
        s_pipeline = null;
        s_native?.Dispose();
        s_native = null;
        if (s_driver != null)
        {
            Destroy(s_driver.gameObject);
            s_driver = null;
        }
        s_initialized = false;
    }
}

/// <summary>
/// Executes at earliest possible MonoBehaviour Update priority (-10000) so AMD Anti-Lag 2 Update()
/// paces the CPU right before game input polling.
/// </summary>
[DefaultExecutionOrder(-10000)]
internal sealed class SomniumFrameDriver : MonoBehaviour
{
    private SomniumHdrpPipeline? _pipeline;
    private SomniumOverlay? _overlay;

    private SomniumQuickMenu? _menu;

    public void Bind(SomniumHdrpPipeline pipeline, SomniumOverlay overlay, SomniumConfig config)
    {
        useGUILayout = false;
        _pipeline = pipeline;
        _overlay = overlay;
        _menu = new SomniumQuickMenu(config, pipeline);
    }

    private void Update()
    {
        _pipeline?.OnEarlyFrameUpdate();
        _overlay?.OnUpdate();
    }

    private void LateUpdate()
    {
        _pipeline?.OnLateFrameUpdate();
        _menu?.Tick();
    }

    private void OnDestroy() => _menu?.Dispose();

    private void OnGUI()
    {
        _overlay?.OnGui();
    }
}
