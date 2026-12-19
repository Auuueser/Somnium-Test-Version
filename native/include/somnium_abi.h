#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SOMNIUM_ABI_VERSION 1u

typedef enum SomniumStatusFlags : uint32_t
{
    SOMNIUM_STATUS_NONE                   = 0u,
    SOMNIUM_STATUS_PROXY_ACTIVE           = 1u << 0,
    SOMNIUM_STATUS_D3D11ON12_READY        = 1u << 1,
    SOMNIUM_STATUS_D3D12_SWAPCHAIN_READY  = 1u << 2,
    SOMNIUM_STATUS_FFX_LOADER_LOADED      = 1u << 3,
    SOMNIUM_STATUS_FSR_UPSCALER_READY     = 1u << 4,
    SOMNIUM_STATUS_FSR_FRAMEGEN_READY     = 1u << 5,
    SOMNIUM_STATUS_FSR_FRAMEGEN_ACTIVE    = 1u << 6,
    SOMNIUM_STATUS_ANTILAG2_SUPPORTED     = 1u << 7,
    SOMNIUM_STATUS_ANTILAG2_ACTIVE        = 1u << 8,
    SOMNIUM_STATUS_ALLOW_TEARING          = 1u << 9,
    SOMNIUM_STATUS_FSR_DEVICE_UNSUPPORTED = 1u << 10,
    SOMNIUM_STATUS_UPSCALE_UNSUPPORTED    = 1u << 11,
    SOMNIUM_STATUS_FG_UNSUPPORTED         = 1u << 12,
    SOMNIUM_STATUS_UPSCALE_FALLBACK       = 1u << 13,
    SOMNIUM_STATUS_FG_DIRECT_START        = 1u << 14
} SomniumStatusFlags;

typedef enum SomniumFrameFlags : uint32_t
{
    SOMNIUM_FRAME_NONE                     = 0u,
    SOMNIUM_FRAME_RESET_HISTORY            = 1u << 0,
    SOMNIUM_FRAME_ENABLE_SHARPENING        = 1u << 1,
    SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE     = 1u << 2,
    SOMNIUM_FRAME_ENABLE_FRAME_GENERATION  = 1u << 3,
    SOMNIUM_FRAME_FG_HUDLESS               = 1u << 4,
    SOMNIUM_FRAME_FG_ASYNC_COMPUTE         = 1u << 5,
    SOMNIUM_FRAME_ENABLE_ANTILAG2          = 1u << 6,
    SOMNIUM_FRAME_DEPTH_INVERTED           = 1u << 7,
    SOMNIUM_FRAME_DEPTH_INFINITE           = 1u << 8,
    SOMNIUM_FRAME_MV_JITTERED              = 1u << 9,
    SOMNIUM_FRAME_FG_DEBUG_TEAR_LINES      = 1u << 10,
    SOMNIUM_FRAME_FG_DEBUG_RESET_INDICATOR = 1u << 11,
    SOMNIUM_FRAME_FG_DEBUG_PACING          = 1u << 12,
    SOMNIUM_FRAME_FG_DEBUG_VIEW            = 1u << 13,
    SOMNIUM_FRAME_PREFER_FSR4              = 1u << 14,
    SOMNIUM_FRAME_DEFER_COPYBACK           = 1u << 15
} SomniumFrameFlags;

typedef enum SomniumRenderEventId : int32_t
{
    SOMNIUM_EVENT_DISPATCH_UPSCALE   = 0x534F0001, // 'SO' + 1: run FSR 3.1 SR + optional FG prepare
    SOMNIUM_EVENT_PREPARE_FRAMEGEN   = 0x534F0002, // 'SO' + 2: attach HUD-less color after HDRP UberPost
    SOMNIUM_EVENT_SHUTDOWN_RESOURCES = 0x534F0003,
    SOMNIUM_EVENT_FINISH_UPSCALE     = 0x534F0004  // 'SO' + 4: complete deferred DX11 wait + output copyback
} SomniumRenderEventId;

typedef struct SomniumFrameSubmission
{
    uint32_t structSize;
    uint32_t abiVersion;
    uint64_t frameId;

    void* colorInputTexture;
    void* depthInputTexture;
    void* motionVectorTexture;
    void* opaqueOnlyTexture;
    void* upscaleOutputTexture;
    void* hudLessColorTexture;

    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t outputWidth;
    uint32_t outputHeight;

    float jitterOffsetX;
    float jitterOffsetY;
    float motionVectorScaleX;
    float motionVectorScaleY;
    float cameraNear;
    float cameraFar;
    float cameraFovVerticalRadians;
    float frameTimeDeltaMs;
    float preExposure;
    float sharpness;

    float cameraPosition[3];
    float cameraUp[3];
    float cameraRight[3];
    float cameraForward[3];

    uint32_t antiLag2MaxFps;
    uint32_t flags;
} SomniumFrameSubmission;

typedef struct SomniumRuntimeStatus
{
    uint32_t structSize;
    uint32_t abiVersion;
    uint32_t statusFlags;
    int32_t  lastErrorCode;

    uint32_t swapChainWidth;
    uint32_t swapChainHeight;
    uint32_t swapChainFormat;
    uint32_t backBufferCount;

    uint64_t upscaleDispatchCount;
    uint64_t upscaleFailureCount;
    uint64_t frameGenPrepareCount;
    uint64_t realPresentCount;
    uint64_t interpolatedPresentCount;
    uint64_t antiLag2UpdateCount;

    float lastUpscaleGpuMs;
    float effectivePresentedFps;
    uint32_t fsrUpscalerVersionMajor;
    uint32_t fsrUpscalerVersionMinor;
    uint32_t fsrUpscalerVersionPatch;
    uint32_t fsrFrameGenVersionMajor;
    uint32_t fsrFrameGenVersionMinor;
    uint32_t fsrFrameGenVersionPatch;
} SomniumRuntimeStatus;

#ifdef __cplusplus
static_assert(sizeof(SomniumFrameSubmission) == 176, "SomniumFrameSubmission ABI size mismatch");
static_assert(sizeof(SomniumRuntimeStatus) == 112, "SomniumRuntimeStatus ABI size mismatch");
#endif

#if defined(SOMNIUM_NATIVE_EXPORTS)
  #define SOMNIUM_API __declspec(dllexport)
#else
  #define SOMNIUM_API __declspec(dllimport)
#endif

typedef void (__stdcall *SomniumRenderEventAndDataFunc)(int32_t eventId, void* data);

// Last successfully submitted Unity upscale and sticky render error, read without blocking the render thread.
SOMNIUM_API int32_t __cdecl Somnium_GetRenderHealth(uint64_t* lastUpscaleFrameId);
SOMNIUM_API int32_t __cdecl Somnium_GetRuntimeStatus(SomniumRuntimeStatus* outStatus);
SOMNIUM_API int32_t __cdecl Somnium_GetJitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth, int32_t* outPhaseCount);
SOMNIUM_API int32_t __cdecl Somnium_GetJitterOffset(int32_t index, int32_t phaseCount, float* outJitterX, float* outJitterY);
SOMNIUM_API int32_t __cdecl Somnium_SubmitFrame(const SomniumFrameSubmission* submission);
SOMNIUM_API int32_t __cdecl Somnium_SubmitHudLessColor(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height);
SOMNIUM_API int32_t __cdecl Somnium_AntiLag2Update(int32_t enabled, uint32_t maxFps);
SOMNIUM_API int32_t __cdecl Somnium_SetFrameGenerationState(int32_t enabled, uint32_t debugFlags);
SOMNIUM_API int32_t __cdecl Somnium_SetNameplateRects(const uint32_t* rects4xN, uint32_t count);
SOMNIUM_API int32_t __cdecl Somnium_GetLastMessage(char* buffer, uint32_t bufferSize);
SOMNIUM_API SomniumRenderEventAndDataFunc __cdecl Somnium_GetRenderEventAndDataFunc(void);

#ifdef __cplusplus
}
#endif
