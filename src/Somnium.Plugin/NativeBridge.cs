using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using BepInEx;
using BepInEx.Logging;
using Somnium.Core;

namespace Somnium.Plugin;

internal sealed class NativeBridge : IDisposable
{
    // Each gameplay frame stages 2 payloads (BeforePostProcess Upscale+FG + AfterPostProcess HUD-Less),
    // and Unity's multithreaded renderer can have 2-3 frames in flight. 16 slots prevents ring overwrite races.
    private const int SubmissionRingSize = 16;

    private readonly ManualLogSource _logger;
    private readonly string _pluginDirectory;
    private bool _profileChecked;
    private bool _registered;
    private readonly IntPtr[] _submissionBuffers = new IntPtr[SubmissionRingSize];
    private int _ringIndex;
    private IntPtr _renderEventFunc;
    private bool _nativeAvailable;
    private bool _isD3D11On12Active;
    private bool _disposed;

    // Lightweight caches to avoid redundant per-frame P/Invoke + native mutex calls
    private int _cachedJitterRenderW;
    private int _cachedJitterDisplayW;
    private int _cachedJitterPhases;
    private bool _hasLastFgState;
    private bool _lastFgEnabled;
    private SomniumFrameFlags _lastFgDebugFlags;
    private bool _hadNameplateRects;

    public bool IsNativeLoaded => _nativeAvailable;
    public ProxySetup Setup { get; private set; }
    public SomniumStatusFlags StatusFlags { get; private set; }
    public bool IsD3D11On12Active => _isD3D11On12Active;
    public IntPtr RenderEventFunc => _renderEventFunc;

    public unsafe NativeBridge(ManualLogSource logger, string pluginDirectory)
    {
        _logger = logger;
        _pluginDirectory = pluginDirectory;
        for (int i = 0; i < SubmissionRingSize; i++)
        {
            _submissionBuffers[i] = Marshal.AllocHGlobal(sizeof(SomniumFrameSubmission));
        }

        TryInitializeNative(pluginDirectory);
    }

    private void TryInitializeNative(string pluginDirectory)
    {
        try
        {
            // If d3d11.dll proxy already loaded Somnium.Native.dll, reuse that exact module!
            IntPtr existing = GetModuleHandleW(SomniumConstants.NativeDllName);
            if (existing == IntPtr.Zero)
            {
                string candidate = Path.Combine(pluginDirectory, "native", SomniumConstants.NativeDllName);
                if (!File.Exists(candidate))
                    candidate = Path.Combine(pluginDirectory, SomniumConstants.NativeDllName);

                if (File.Exists(candidate))
                {
                    existing = LoadLibraryExW(candidate, IntPtr.Zero, LoadLibrarySearchDllLoadDir | LoadLibrarySearchDefaultDirs);
                }
            }

            if (existing == IntPtr.Zero)
            {
                _logger.LogWarning("Somnium.Native.dll is not loaded. Deploy native binaries and d3d11.dll proxy for FSR 3 + Anti-Lag 2.");
                _nativeAvailable = false;
                return;
            }

            _renderEventFunc = Somnium_GetRenderEventAndDataFunc();
            _nativeAvailable = _renderEventFunc != IntPtr.Zero;

            if (TryGetRuntimeStatus(out SomniumRuntimeStatus status))
            {
                var flags = (SomniumStatusFlags)status.StatusFlags;
                _isD3D11On12Active = flags.HasFlag(SomniumStatusFlags.D3D11On12Ready);
                _logger.LogInfo(
                    $"Somnium.Native connected (ABI v{status.AbiVersion}): " +
                    $"Proxy={flags.HasFlag(SomniumStatusFlags.ProxyActive)}, " +
                    $"D3D11On12={flags.HasFlag(SomniumStatusFlags.D3D11On12Ready)}, " +
                    $"DX12SwapChain={status.SwapChainWidth}x{status.SwapChainHeight}, " +
                    $"FFX={flags.HasFlag(SomniumStatusFlags.FfxLoaderLoaded)}, " +
                    $"FGSwapChain={flags.HasFlag(SomniumStatusFlags.FsrFrameGenReady)}, " +
                    $"AntiLag2={flags.HasFlag(SomniumStatusFlags.AntiLag2Supported)}.");
            }
        }
        catch (Exception ex)
        {
            _nativeAvailable = false;
            _logger.LogError($"Failed to initialize Somnium.Native bridge: {ex.Message}");
        }
    }

    public int ReadRenderHealth(out ulong submitted)
    {
        submitted = 0;
        if (!_nativeAvailable) return -1;
        try
        {
            return Somnium_GetRenderHealth(out submitted);
        }
        catch (Exception ex)
        {
            _logger.LogError($"Somnium.Native cannot report render health: {ex.Message}");
            return -1;
        }
    }

    // Only query a loaded, matching proxy. Do not load another DLL for diagnostics.
    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate IntPtr StartupStatus(out uint error);

    private static string InactiveReason(string target)
    {
        var module = GetModuleHandleW(target);
        if (module == IntPtr.Zero) return "matching d3d11.dll on disk but not loaded by the game";
        var address = GetProcAddress(module, "SomniumProxy_GetStartupStatus");
        if (address == IntPtr.Zero) return "startup status unavailable";
        var query = Marshal.GetDelegateForFunctionPointer<StartupStatus>(address);
        var reason = Marshal.PtrToStringAnsi(query(out var error));
        return error == 0 ? reason ?? "unknown startup issue" : $"{reason} (Win32={error})";
    }

    private void LogSetupIssue(string reason, string? operation = null)
    {
        var target = Path.Combine(Paths.GameRootPath, "d3d11.dll");
        _logger.LogWarning($"[Somnium.FG.Setup] {operation ?? Setup.ToString()}: {reason}. " +
            $"Profile plugins='{Paths.PluginPath}', Somnium='{_pluginDirectory}', component='{target}', " +
            $"proxyActive={(StatusFlags & SomniumStatusFlags.ProxyActive) != 0}.");
    }

    public void EnsureFrameGenerationComponent(bool enabled, bool generation)
    {
        if (Setup != ProxySetup.None || _profileChecked ||
            !Environment.Is64BitProcess || !RuntimeInformation.IsOSPlatform(OSPlatform.Windows) ||
            Environment.GetEnvironmentVariable("SOMNIUM_DISABLE") == "1" ||
            Environment.GetEnvironmentVariable("SOMNIUM_DISABLE_SWAPCHAIN_PROXY") == "1")
            return;

        string operation = "profile registration";
        try
        {
            var assembly = typeof(SomniumPlugin).Assembly;
            string executable = BepInEx.Paths.ExecutablePath;
            string plugin = Path.Combine(_pluginDirectory, "Somnium.dll");
            bool active = (StatusFlags & SomniumStatusFlags.ProxyActive) != 0;
            if (active && (!enabled || !generation))
            {
                if (_registered) return;
                _registered = true;
                using var current = assembly.GetManifestResourceStream("Somnium.Proxy.d3d11.dll");
                if (current != null) ProxyInstaller.RegisterProfile(executable, plugin, current);
                return;
            }
            if (!active && !ProxyInstaller.Requested(enabled, generation, StatusFlags)) return;
            operation = "validation";
            using var bundled = assembly.GetManifestResourceStream("Somnium.Proxy.d3d11.dll");
            using var manifest = assembly.GetManifestResourceStream("Somnium.runtime");
            using var cleanup = assembly.GetManifestResourceStream("Somnium.Uninstall.ps1");
            string? reason = null;
            if (bundled == null || cleanup == null) reason = "missing embedded component";
            else if (!ProxyInstaller.VerifyRuntime(Path.Combine(_pluginDirectory, "native"), manifest, out var detail))
                reason = detail;
            else if (!TryGetRuntimeStatus(out var status)) reason = "native runtime status unavailable";
            else if (!ProxyInstaller.RuntimeReady(status))
                reason = $"runtime not ready (ABI={status.AbiVersion}, flags={status.StatusFlags}, error={status.LastErrorCode})";
            if (reason != null)
            {
                Setup = ProxySetup.Incomplete;
                LogSetupIssue(reason);
                return;
            }
            if (!active && !ProxyInstaller.Requested(enabled, generation, StatusFlags)) return;
            operation = "installation or upgrade";
            Setup = ProxyInstaller.Install(executable, bundled, plugin, cleanup, out var issue);
            if (Setup == ProxySetup.Failed || Setup == ProxySetup.Conflict)
            {
                LogSetupIssue(issue);
                return;
            }
            if (issue.Length != 0) LogSetupIssue(issue, "Repair");
            if (Setup == ProxySetup.Installed || Setup == ProxySetup.Updated) return;
            if (active && Setup == ProxySetup.AlreadyPresent)
            {
                Setup = ProxySetup.None;
                _profileChecked = true;
            }
            else if (Setup == ProxySetup.AlreadyPresent)
                LogSetupIssue(InactiveReason(Path.Combine(Paths.GameRootPath, "d3d11.dll")));
        }
        catch (Exception ex)
        {
            if (operation != "profile registration") Setup = ProxySetup.Failed;
            LogSetupIssue($"{operation} failed ({ex.GetType().Name}, 0x{ex.HResult:X8}): {ex.Message}", "Failed");
        }
    }

    public bool TryGetRuntimeStatus(out SomniumRuntimeStatus status)
    {
        status = default;
        if (!_nativeAvailable)
            return false;

        try
        {
            if (Somnium_GetRuntimeStatus(out status) != 0) return false;
            StatusFlags = (SomniumStatusFlags)status.StatusFlags;
            return true;
        }
        catch
        {
            return false;
        }
    }

    public int GetJitterPhaseCount(int renderWidth, int displayWidth)
    {
        if (renderWidth > 0 && displayWidth > 0 &&
            renderWidth == _cachedJitterRenderW &&
            displayWidth == _cachedJitterDisplayW &&
            _cachedJitterPhases >= 8)
        {
            return _cachedJitterPhases;
        }

        int phases = FrameStateTracker.ComputeRecommendedJitterPhaseCount(renderWidth, displayWidth);
        if (_nativeAvailable && renderWidth > 0 && displayWidth > 0)
        {
            try
            {
                if (Somnium_GetJitterPhaseCount((uint)renderWidth, (uint)displayWidth, out int nativePhases) == 0 && nativePhases >= 8)
                    phases = nativePhases;
            }
            catch
            {
                // Fallback above
            }
        }
        _cachedJitterRenderW = renderWidth;
        _cachedJitterDisplayW = displayWidth;
        _cachedJitterPhases = phases;
        return phases;
    }

    public void GetJitterOffset(int index, int phaseCount, out float jitterX, out float jitterY)
    {
        if (_nativeAvailable)
        {
            try
            {
                if (Somnium_GetJitterOffset(index, phaseCount, out jitterX, out jitterY) == 0)
                    return;
            }
            catch
            {
                // Fallback below
            }
        }
        FrameStateTracker.ComputeHaltonJitter(index, phaseCount, out jitterX, out jitterY);
    }

    public unsafe IntPtr StageSubmission(in SomniumFrameSubmission submission)
    {
        if (_disposed) throw new ObjectDisposedException(nameof(NativeBridge));
        int slot = _ringIndex;
        _ringIndex = (_ringIndex + 1) % SubmissionRingSize;
        IntPtr ptr = _submissionBuffers[slot];
        // Sequential, unmanaged ABI. Copy directly into the existing ring so
        // Mono doesn't box a frame payload for each upscale and HUD callback.
        *(SomniumFrameSubmission*)ptr = submission;
        return ptr;
    }

    public void AntiLag2Update(bool enabled, uint maxFps)
    {
        if (!_nativeAvailable)
            return;
        try
        {
            Somnium_AntiLag2Update(enabled ? 1 : 0, maxFps);
        }
        catch
        {
            // Non-fatal
        }
    }

    public void SetFrameGenerationState(bool enabled, SomniumFrameFlags debugFlags)
    {
        if (!_nativeAvailable)
            return;
        if (_hasLastFgState && _lastFgEnabled == enabled && _lastFgDebugFlags == debugFlags)
            return;

        try
        {
            Somnium_SetFrameGenerationState(enabled ? 1 : 0, (uint)debugFlags);
            _hasLastFgState = true;
            _lastFgEnabled = enabled;
            _lastFgDebugFlags = debugFlags;
        }
        catch
        {
            // Non-fatal
        }
    }

    public void SetNameplateRects(uint[] rects4xN, uint count)
    {
        if (!_nativeAvailable)
            return;
        if (count == 0 && !_hadNameplateRects)
            return;

        try
        {
            Somnium_SetNameplateRects(count > 0 ? rects4xN : null, count);
            _hadNameplateRects = count > 0;
        }
        catch
        {
            // Non-fatal
        }
    }

    public string GetLastMessage()
    {
        if (!_nativeAvailable)
            return "Native library not loaded";

        try
        {
            var sb = new StringBuilder(512);
            int len = Somnium_GetLastMessage(sb, (uint)sb.Capacity);
            return len > 0 ? sb.ToString() : string.Empty;
        }
        catch
        {
            return string.Empty;
        }
    }

    public void Dispose()
    {
        if (_disposed)
            return;
        _disposed = true;

        SetFrameGenerationState(false, SomniumFrameFlags.None);
        AntiLag2Update(false, 0);

        for (int i = 0; i < _submissionBuffers.Length; i++)
        {
            if (_submissionBuffers[i] != IntPtr.Zero)
            {
                Marshal.FreeHGlobal(_submissionBuffers[i]);
                _submissionBuffers[i] = IntPtr.Zero;
            }
        }
    }

    public const int EventDispatchUpscale = 0x534F0001;
    public const int EventPrepareFrameGen = 0x534F0002;
    public const int EventShutdownResources = 0x534F0003;
    public const int EventFinishUpscale = 0x534F0004;

    private const uint LoadLibrarySearchDllLoadDir = 0x00000100;
    private const uint LoadLibrarySearchDefaultDirs = 0x00001000;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr GetModuleHandleW(string lpModuleName);

    [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Ansi)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string lpLibFileName, IntPtr hFile, uint dwFlags);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_GetRenderHealth(out ulong submitted);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_GetRuntimeStatus(out SomniumRuntimeStatus outStatus);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_GetJitterPhaseCount(uint renderWidth, uint displayWidth, out int outPhaseCount);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_GetJitterOffset(int index, int phaseCount, out float outJitterX, out float outJitterY);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_AntiLag2Update(int enabled, uint maxFps);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_SetFrameGenerationState(int enabled, uint debugFlags);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern int Somnium_SetNameplateRects(uint[]? rects4xN, uint count);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern int Somnium_GetLastMessage(StringBuilder buffer, uint bufferSize);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr Somnium_GetRenderEventAndDataFunc();
}
