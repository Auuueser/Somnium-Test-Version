#include "somnium_internal.h"

namespace {

std::atomic<uint64_t> lastUpscaleFrameId{0};
uint64_t pendingUpscaleFrameId = 0; // accessed only by ordered Unity render events

void __stdcall SomniumUnityRenderEvent(int32_t eventId, void* data)
{
    if (eventId == SOMNIUM_EVENT_DISPATCH_UPSCALE && data)
    {
        auto* submission = static_cast<const SomniumFrameSubmission*>(data);
        auto& runtime = somnium::SomniumRuntime::Instance();
        const int32_t result = runtime.SubmitFrame(submission);
        pendingUpscaleFrameId = 0;
        if (result < 0)
            runtime.ReportRenderFailure(result);
        else if (submission->upscaleOutputTexture)
        {
            if (submission->flags & SOMNIUM_FRAME_DEFER_COPYBACK)
                pendingUpscaleFrameId = submission->frameId;
            else
                lastUpscaleFrameId.store(submission->frameId);
        }
    }
    else if (eventId == SOMNIUM_EVENT_PREPARE_FRAMEGEN && data)
    {
        auto* submission = static_cast<const SomniumFrameSubmission*>(data);
        if (submission->hudLessColorTexture)
        {
            const int32_t result = somnium::SomniumRuntime::Instance().SubmitHudLessColor(
                submission->frameId,
                submission->hudLessColorTexture,
                submission->outputWidth,
                submission->outputHeight);
            if (result < 0) somnium::SomniumRuntime::Instance().ReportRenderFailure(result);
        }
    }
    else if (eventId == SOMNIUM_EVENT_FINISH_UPSCALE)
    {
        auto& runtime = somnium::SomniumRuntime::Instance();
        if (runtime.FinishUpscale() == 0 && !runtime.RenderError() && pendingUpscaleFrameId)
            lastUpscaleFrameId.store(pendingUpscaleFrameId);
        pendingUpscaleFrameId = 0;
    }
    else if (eventId == SOMNIUM_EVENT_SHUTDOWN_RESOURCES)
    {
        somnium::SomniumRuntime::Instance().SetFrameGenerationState(0, 0);
    }
}

} // namespace

extern "C" {

SOMNIUM_API int32_t __cdecl Somnium_GetRenderHealth(uint64_t* frameId)
{
    if (!frameId) return -1;
    *frameId = lastUpscaleFrameId.load();
    return somnium::SomniumRuntime::Instance().RenderError();
}

SOMNIUM_API int32_t __cdecl Somnium_GetRuntimeStatus(SomniumRuntimeStatus* outStatus)
{
    return somnium::SomniumRuntime::Instance().GetRuntimeStatus(outStatus);
}

SOMNIUM_API int32_t __cdecl Somnium_GetJitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth, int32_t* outPhaseCount)
{
    return somnium::SomniumRuntime::Instance().GetJitterPhaseCount(renderWidth, displayWidth, outPhaseCount);
}

SOMNIUM_API int32_t __cdecl Somnium_GetJitterOffset(int32_t index, int32_t phaseCount, float* outJitterX, float* outJitterY)
{
    return somnium::SomniumRuntime::Instance().GetJitterOffset(index, phaseCount, outJitterX, outJitterY);
}

SOMNIUM_API int32_t __cdecl Somnium_SubmitFrame(const SomniumFrameSubmission* submission)
{
    return somnium::SomniumRuntime::Instance().SubmitFrame(submission);
}

SOMNIUM_API int32_t __cdecl Somnium_SubmitHudLessColor(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height)
{
    return somnium::SomniumRuntime::Instance().SubmitHudLessColor(frameId, hudLessD3D11Texture, width, height);
}

SOMNIUM_API int32_t __cdecl Somnium_AntiLag2Update(int32_t enabled, uint32_t maxFps)
{
    return somnium::SomniumRuntime::Instance().AntiLag2Update(enabled, maxFps);
}

SOMNIUM_API int32_t __cdecl Somnium_SetFrameGenerationState(int32_t enabled, uint32_t debugFlags)
{
    return somnium::SomniumRuntime::Instance().SetFrameGenerationState(enabled, debugFlags);
}

SOMNIUM_API int32_t __cdecl Somnium_SetNameplateRects(const uint32_t* rects4xN, uint32_t count)
{
    return somnium::SomniumRuntime::Instance().SetNameplateRects(rects4xN, count);
}

SOMNIUM_API int32_t __cdecl Somnium_GetLastMessage(char* buffer, uint32_t bufferSize)
{
    return somnium::CopyLastMessage(buffer, bufferSize);
}

SOMNIUM_API SomniumRenderEventAndDataFunc __cdecl Somnium_GetRenderEventAndDataFunc(void)
{
    return &SomniumUnityRenderEvent;
}

// Entrypoints invoked by the thin d3d11.dll proxy shim
SOMNIUM_API HRESULT WINAPI SomniumProxy_D3D11CreateDevice(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext)
{
    return somnium::SomniumRuntime::Instance().HandleD3D11CreateDevice(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
        ppDevice, pFeatureLevel, ppImmediateContext);
}

SOMNIUM_API HRESULT WINAPI SomniumProxy_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext)
{
    return somnium::SomniumRuntime::Instance().HandleD3D11CreateDeviceAndSwapChain(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
        pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
}

SOMNIUM_API void WINAPI SomniumProxy_Shutdown(void)
{
    somnium::SomniumRuntime::Instance().Shutdown();
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE /*hinstDLL*/, DWORD fdwReason, LPVOID /*lpvReserved*/)
{
    if (fdwReason == DLL_PROCESS_DETACH)
    {
        // Let OS reclaim GPU handles safely on abrupt process termination
    }
    return TRUE;
}
