using System;
using System.Runtime.InteropServices;

namespace Somnium.Core;

[Flags]
public enum SomniumStatusFlags : uint
{
    None = 0,
    ProxyActive = 1u << 0,
    D3D11On12Ready = 1u << 1,
    D3D12SwapChainReady = 1u << 2,
    FfxLoaderLoaded = 1u << 3,
    FsrUpscalerReady = 1u << 4,
    FsrFrameGenReady = 1u << 5,
    FsrFrameGenActive = 1u << 6,
    AntiLag2Supported = 1u << 7,
    AntiLag2Active = 1u << 8,
    AllowTearing = 1u << 9,
    FsrDeviceUnsupported = 1u << 10,
    UpscaleUnsupported = 1u << 11,
    FrameGenUnsupported = 1u << 12,
    UpscaleFallback = 1u << 13,
    // The profile deliberately started with native DX11 presentation.
    FrameGenDirectStart = 1u << 14,
}

[Flags]
public enum SomniumFrameFlags : uint
{
    None = 0,
    ResetHistory = 1u << 0,
    EnableSharpening = 1u << 1,
    EnableAutoReactive = 1u << 2,
    EnableFrameGeneration = 1u << 3,
    FrameGenHudLess = 1u << 4,
    FrameGenAsyncCompute = 1u << 5,
    EnableAntiLag2 = 1u << 6,
    DepthInverted = 1u << 7,
    DepthInfinite = 1u << 8,
    MotionVectorsJittered = 1u << 9,
    FgDebugTearLines = 1u << 10,
    FgDebugResetIndicator = 1u << 11,
    FgDebugPacing = 1u << 12,
    FgDebugView = 1u << 13,
    PreferFsr4 = 1u << 14,
    DeferCopyBack = 1u << 15,
}

/// <summary>
/// Per-frame dispatch payload passed from Unity render thread (C#) to Somnium.Native.dll (C++).
/// Must strictly match native/include/somnium_abi.h (SomniumFrameSubmission).
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public struct SomniumFrameSubmission
{
    public uint StructSize;
    public uint AbiVersion;
    public ulong FrameId;

    // Native ID3D11Texture2D* pointers obtained from Unity RenderTexture.GetNativeTexturePtr()
    public IntPtr ColorInputTexture;
    public IntPtr DepthInputTexture;
    public IntPtr MotionVectorTexture;
    public IntPtr OpaqueOnlyTexture;
    public IntPtr UpscaleOutputTexture;
    public IntPtr HudLessColorTexture;

    // Render & display dimensions
    public uint RenderWidth;
    public uint RenderHeight;
    public uint OutputWidth;
    public uint OutputHeight;

    // Camera & temporal parameters
    public float JitterOffsetX;
    public float JitterOffsetY;
    public float MotionVectorScaleX;
    public float MotionVectorScaleY;
    public float CameraNear;
    public float CameraFar;
    public float CameraFovVerticalRadians;
    public float FrameTimeDeltaMs;
    public float PreExposure;
    public float Sharpness;

    // World-space camera basis required by FSR 3.1.4+ / FrameGeneration PrepareV2
    public float CameraPosX;
    public float CameraPosY;
    public float CameraPosZ;
    public float CameraUpX;
    public float CameraUpY;
    public float CameraUpZ;
    public float CameraRightX;
    public float CameraRightY;
    public float CameraRightZ;
    public float CameraForwardX;
    public float CameraForwardY;
    public float CameraForwardZ;

    // Anti-Lag 2 frame cap (0 = unlimited)
    public uint AntiLag2MaxFps;

    // Bitmask of SomniumFrameFlags
    public uint Flags;
}

/// <summary>
/// Runtime status & telemetry snapshot populated by Somnium.Native.dll.
/// Must strictly match native/include/somnium_abi.h (SomniumRuntimeStatus).
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public struct SomniumRuntimeStatus
{
    public uint StructSize;
    public uint AbiVersion;
    public uint StatusFlags;
    public int LastErrorCode;

    public uint SwapChainWidth;
    public uint SwapChainHeight;
    public uint SwapChainFormat;
    public uint BackBufferCount;

    public ulong UpscaleDispatchCount;
    public ulong UpscaleFailureCount;
    public ulong FrameGenPrepareCount;
    public ulong RealPresentCount;
    public ulong InterpolatedPresentCount;
    public ulong AntiLag2UpdateCount;

    public float LastUpscaleGpuMs;
    public float EffectivePresentedFps;
    public uint FsrUpscalerVersionMajor;
    public uint FsrUpscalerVersionMinor;
    public uint FsrUpscalerVersionPatch;
    public uint FsrFrameGenVersionMajor;
    public uint FsrFrameGenVersionMinor;
    public uint FsrFrameGenVersionPatch;
}
