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
    private SomniumConfig? _config;
    private NativeBridge? _native;
    private SomniumResolutionController? _resController;
    private SomniumHdrpPipeline? _pipeline;
    private SomniumOverlay? _overlay;
    private SomniumFrameDriver? _driver;

    private void Awake()
    {
        string pluginDir = Path.GetDirectoryName(Info.Location) ?? Paths.PluginPath;
        _config = new SomniumConfig(Config);
        LethalConfigBridge.TryRegister(_config, Logger);

        _native = new NativeBridge(Logger, pluginDir);
        _resController = new SomniumResolutionController(Logger);
        _pipeline = new SomniumHdrpPipeline(Logger, _native, _resController);
        _pipeline.Install(_config.ToSnapshot());

        _overlay = new SomniumOverlay(_native, _pipeline, _config);

        _config.Changed += () => _pipeline?.UpdateSettings(_config.ToSnapshot());

        var driverHost = new GameObject("Somnium_EarlyFrameDriver");
        DontDestroyOnLoad(driverHost);
        driverHost.hideFlags = HideFlags.HideAndDontSave;
        _driver = driverHost.AddComponent<SomniumFrameDriver>();
        _driver.Bind(_pipeline, _overlay);

        Logger.LogInfo($"{SomniumConstants.PluginName} {SomniumConstants.PluginVersion} loaded.");
    }

    private void OnDestroy()
    {
        _pipeline?.Dispose();
        _native?.Dispose();
        if (_driver != null)
        {
            Destroy(_driver.gameObject);
            _driver = null;
        }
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

    public void Bind(SomniumHdrpPipeline pipeline, SomniumOverlay overlay)
    {
        _pipeline = pipeline;
        _overlay = overlay;
    }

    private void Update()
    {
        _pipeline?.OnEarlyFrameUpdate();
        _overlay?.OnUpdate();
    }

    private void OnGUI()
    {
        _overlay?.OnGui();
    }
}
