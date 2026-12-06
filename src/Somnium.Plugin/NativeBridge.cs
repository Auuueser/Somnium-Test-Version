using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using BepInEx.Logging;
using Somnium.Core;

namespace Somnium.Plugin;

internal sealed class NativeBridge : IDisposable
{
    // Each gameplay frame stages 2 payloads (BeforePostProcess Upscale+FG + AfterPostProcess HUD-Less),
    // and Unity's multithreaded renderer can have 2-3 frames in flight. 16 slots prevents ring overwrite races.
    private const int SubmissionRingSize = 16;

    private readonly ManualLogSource _logger;
    private readonly IntPtr[] _submissionBuffers = new IntPtr[SubmissionRingSize];
    private int _ringIndex;
    private IntPtr _renderEventFunc;
    private bool _nativeAvailable;
    private bool _disposed;

    public bool IsNativeLoaded => _nativeAvailable;
    public IntPtr RenderEventFunc => _renderEventFunc;

    public NativeBridge(ManualLogSource logger, string pluginDirectory)
    {
        _logger = logger;
        for (int i = 0; i < SubmissionRingSize; i++)
        {
            _submissionBuffers[i] = Marshal.AllocHGlobal(Marshal.SizeOf<SomniumFrameSubmission>());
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

    public bool TryGetRuntimeStatus(out SomniumRuntimeStatus status)
    {
        status = default;
        if (!_nativeAvailable)
            return false;

        try
        {
            return Somnium_GetRuntimeStatus(out status) == 0;
        }
        catch
        {
            return false;
        }
    }

    public int GetJitterPhaseCount(int renderWidth, int displayWidth)
    {
        if (_nativeAvailable && renderWidth > 0 && displayWidth > 0)
        {
            try
            {
                if (Somnium_GetJitterPhaseCount((uint)renderWidth, (uint)displayWidth, out int phases) == 0 && phases >= 8)
                    return phases;
            }
            catch
            {
                // Fallback below
            }
        }
        return FrameStateTracker.ComputeRecommendedJitterPhaseCount(renderWidth, displayWidth);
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

    public IntPtr StageSubmission(in SomniumFrameSubmission submission)
    {
        int slot = _ringIndex;
        _ringIndex = (_ringIndex + 1) % SubmissionRingSize;
        IntPtr ptr = _submissionBuffers[slot];
        Marshal.StructureToPtr(submission, ptr, fDeleteOld: false);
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
        try
        {
            Somnium_SetFrameGenerationState(enabled ? 1 : 0, (uint)debugFlags);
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

    private const uint LoadLibrarySearchDllLoadDir = 0x00000100;
    private const uint LoadLibrarySearchDefaultDirs = 0x00001000;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr GetModuleHandleW(string lpModuleName);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string lpLibFileName, IntPtr hFile, uint dwFlags);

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

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern int Somnium_GetLastMessage(StringBuilder buffer, uint bufferSize);

    [DllImport(SomniumConstants.NativeDllName, CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr Somnium_GetRenderEventAndDataFunc();
}
