#include "somnium_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace somnium {

namespace {
void FfxMessageCallback(uint32_t type, const wchar_t* message)
{
    if (!message)
        return;
    char utf8[512]{};
    WideCharToMultiByte(CP_UTF8, 0, message, -1, utf8, static_cast<int>(sizeof(utf8)), nullptr, nullptr);
    if (type == FFX_API_MESSAGE_TYPE_ERROR)
        LogError("[FFX] %s", utf8);
    else
        LogWarn("[FFX] %s", utf8);
}

void ParseSemVer(const char* name, uint32_t& maj, uint32_t& min, uint32_t& pat)
{
    maj = min = pat = 0;
    if (!name)
        return;
    unsigned a = 0, b = 0, c = 0;
    for (const char* p = name; *p; ++p)
    {
        if (*p >= '0' && *p <= '9')
        {
            if (std::sscanf(p, "%u.%u.%u", &a, &b, &c) >= 2)
            {
                maj = a;
                min = b;
                pat = c;
                return;
            }
        }
    }
}
} // namespace

uint32_t ResolveFfxFormatForColor(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
    default:
        return ffxApiGetSurfaceFormatDX12(fmt);
    }
}

uint32_t ResolveFfxFormatForDepth(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return FFX_API_SURFACE_FORMAT_R32_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return FFX_API_SURFACE_FORMAT_R16_UNORM;
    default:
        return ffxApiGetSurfaceFormatDX12(fmt);
    }
}

DXGI_FORMAT ResolveConcreteDxgiFormatForCopy(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

FfxApiResource MakeColorFfxResource(ID3D12Resource* r, uint32_t state, uint32_t extraUsage)
{
    FfxApiResource res = ffxApiGetResourceDX12(r, state, extraUsage);
    if (r)
    {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        res.description.format = ResolveFfxFormatForColor(d.Format);
    }
    return res;
}

FfxApiResource MakeDepthFfxResource(ID3D12Resource* r, uint32_t state)
{
    FfxApiResource res = ffxApiGetResourceDX12(r, state, 0);
    if (r)
    {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        res.description.format = ResolveFfxFormatForDepth(d.Format);
    }
    return res;
}

HRESULT UnwrapD3D11ResourceToD3D12(
    ID3D11On12Device* d3d11On12,
    ID3D11Resource* d3d11Res,
    ComPtr<ID3D12Resource>& outD3D12Res)
{
    outD3D12Res.Reset();
    if (!d3d11On12 || !d3d11Res)
        return E_INVALIDARG;

    ComPtr<ID3D11On12Device2> dev2;
    HRESULT hr = d3d11On12->QueryInterface(IID_PPV_ARGS(&dev2));
    if (FAILED(hr) || !dev2)
        return E_NOINTERFACE;

    return dev2->UnwrapUnderlyingResource(d3d11Res, SomniumRuntime::Instance().GetD3D12Queue(), IID_PPV_ARGS(&outD3D12Res));
}

bool FsrUpscalerEngine::Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, const FfxFunctions* ffx)
{
    std::lock_guard<std::mutex> lock(mutex_);
    device_ = device;
    queue_ = queue;
    ffx_ = ffx;
    return EnsureFence();
}

bool FsrUpscalerEngine::EnsureFence()
{
    if (!device_ || !queue_)
        return false;
    if (fence_ && fenceEvent_)
        return true;

    HRESULT hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr))
    {
        LogError("FsrUpscaler: CreateFence failed hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }

    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return fenceEvent_ != nullptr;
}

bool FsrUpscalerEngine::WaitForGpuIdle()
{
    return WaitForQueue(queue_, fence_.Get(), fenceEvent_, fenceValue_, __FUNCTION__);
}

bool FsrUpscalerEngine::Shutdown()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!WaitForGpuIdle()) return false;

    if (context_ && ffx_ && ffx_->destroyContext)
    {
        ffx_->destroyContext(&context_, nullptr);
        context_ = nullptr;
    }

    reactiveMask_.Reset();
    reactiveW_ = reactiveH_ = 0;

    fence_.Reset();
    if (fenceEvent_)
    {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    ctxMaxRenderW_ = ctxMaxRenderH_ = ctxMaxOutW_ = ctxMaxOutH_ = ctxFlags_ = 0;
    ctxPreferFsr4_ = false;
    return true;
}

bool FsrUpscalerEngine::EnsureContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t maxOutW, uint32_t maxOutH, uint32_t flags, bool preferFsr4)
{
    if (!device_ || !ffx_ || !ffx_->IsReady())
        return false;

    if (context_ &&
        ctxMaxRenderW_ >= maxRenderW &&
        ctxMaxRenderH_ >= maxRenderH &&
        ctxMaxOutW_ == maxOutW &&
        ctxMaxOutH_ == maxOutH &&
        ctxFlags_ == flags &&
        ctxPreferFsr4_ == preferFsr4)
    {
        return true;
    }

    if (!WaitForGpuIdle()) return false;
    if (context_)
    {
        ffx_->destroyContext(&context_, nullptr);
        context_ = nullptr;
    }

    // Always size context up to display resolution with DYNAMIC_RESOLUTION so quality/ESC transitions never tear down the context
    const uint32_t allocMaxRenderW = std::max(maxRenderW, maxOutW);
    const uint32_t allocMaxRenderH = std::max(maxRenderH, maxOutH);
    uint32_t effectiveFlags = flags | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    if (SomniumRuntime::Instance().IsD3D12DebugEnabled())
        effectiveFlags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;

    compatibilityFlags_.store(0);
    versionMajor_ = versionMinor_ = versionPatch_ = 0;
    // Enumerate available upscaler providers.
    // Pin latest FSR 3.1.x by default; allow opting into AMD's newest ML provider (e.g. FSR 4.1.2 in SDK 2.4.0+,
    // verified working on RDNA3 RX 7900 XTX via Dx11Sidecar) via SOMNIUM_FRAME_PREFER_FSR4 or SOMNIUM_PREFER_FSR4=1.

    uint64_t selectedVersionId = 0;
    const char* selectedVersionName = nullptr;
    uint64_t fsr3FallbackId = 0;
    const char* fsr3FallbackName = nullptr;
    if (ffx_->query)
    {
        uint64_t count = 0;
        ffxQueryDescGetVersions qCount{};
        qCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        qCount.device = device_;
        qCount.outputCount = &count;
        if (ffx_->query(nullptr, &qCount.header) == FFX_API_RETURN_OK && count > 0 && count <= 32)
        {
            uint64_t ids[32]{};
            const char* names[32]{};
            ffxQueryDescGetVersions qList = qCount;
            qList.versionIds = ids;
            qList.versionNames = names;
            if (ffx_->query(nullptr, &qList.header) == FFX_API_RETURN_OK)
            {
                uint32_t bestMaj = 0, bestMin = 0, bestPat = 0;
                uint32_t best3Min = 0, best3Pat = 0;
                for (uint64_t i = 0; i < count; ++i)
                {
                    LogInfo("  Available FSR Upscaler provider[%llu]: '%s' (id=0x%llX)",
                        static_cast<unsigned long long>(i),
                        names[i] ? names[i] : "<null>",
                        static_cast<unsigned long long>(ids[i]));
                    uint32_t maj = 0, min = 0, pat = 0;
                    ParseSemVer(names[i], maj, min, pat);
                    if (maj == 3 && (fsr3FallbackId == 0 || min > best3Min || (min == best3Min && pat >= best3Pat)))
                    {
                        best3Min = min;
                        best3Pat = pat;
                        fsr3FallbackId = ids[i];
                        fsr3FallbackName = names[i];
                    }
                    if (preferFsr4 && (selectedVersionId == 0 || maj > bestMaj ||
                        (maj == bestMaj && min > bestMin) ||
                        (maj == bestMaj && min == bestMin && pat >= bestPat)))
                    {
                        bestMaj = maj;
                        bestMin = min;
                        bestPat = pat;
                        selectedVersionId = ids[i];
                        selectedVersionName = names[i];
                    }
                }
                if (!preferFsr4 && fsr3FallbackId != 0)
                {
                    selectedVersionId = fsr3FallbackId;
                    selectedVersionName = fsr3FallbackName;
                }
            }
        }
    }

    ffxCreateContextDescUpscale upscaleDesc{};
    upscaleDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    upscaleDesc.flags = effectiveFlags;
    upscaleDesc.maxRenderSize = { allocMaxRenderW, allocMaxRenderH };
    upscaleDesc.maxUpscaleSize = { maxOutW, maxOutH };
    upscaleDesc.fpMessage = &FfxMessageCallback;

    ffxCreateBackendDX12Desc backendDesc{};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendDesc.device = device_;

    ffxCreateContextDescUpscaleVersion verDesc{};
    verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    verDesc.version = FFX_UPSCALER_VERSION;

    ffxOverrideVersion overrideDesc{};
    overrideDesc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    overrideDesc.versionId = selectedVersionId;

    upscaleDesc.header.pNext = &backendDesc.header;
    backendDesc.header.pNext = &verDesc.header;
    if (selectedVersionId != 0)
    {
        verDesc.header.pNext = &overrideDesc.header;
        overrideDesc.header.pNext = nullptr;
        LogInfo("Selecting FSR Upscaler provider '%s' (id=0x%llX).",
            selectedVersionName ? selectedVersionName : "auto",
            static_cast<unsigned long long>(selectedVersionId));
    }
    else
    {
        verDesc.header.pNext = nullptr;
    }

    ffxReturnCode_t rc = ffx_->createContext(&context_, &upscaleDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK && fsr3FallbackId != 0 && fsr3FallbackId != selectedVersionId)
    {
        LogWarn("FsrUpscaler: provider '%s' failed (rc=%u), falling back to FSR 3.x '%s'.",
            selectedVersionName ? selectedVersionName : "auto", rc,
            fsr3FallbackName ? fsr3FallbackName : "3.x");
        overrideDesc.versionId = fsr3FallbackId;
        verDesc.header.pNext = &overrideDesc.header;
        rc = ffx_->createContext(&context_, &upscaleDesc.header, nullptr);
    }
    if (rc != FFX_API_RETURN_OK && selectedVersionId != 0)
    {
        backendDesc.header.pNext = nullptr;
        rc = ffx_->createContext(&context_, &upscaleDesc.header, nullptr);
    }

    if (rc != FFX_API_RETURN_OK || !context_)
    {
        if (NoCompatibleProvider(rc))
            compatibilityFlags_.store(SOMNIUM_STATUS_UPSCALE_UNSUPPORTED);
        LogError("FsrUpscaler: ffxCreateContext failed rc=%u (%ux%u -> %ux%u, flags=0x%X)",
            rc, allocMaxRenderW, allocMaxRenderH, maxOutW, maxOutH, effectiveFlags);
        context_ = nullptr;
        return false;
    }

    ctxMaxRenderW_ = allocMaxRenderW;
    ctxMaxRenderH_ = allocMaxRenderH;
    ctxMaxOutW_ = maxOutW;
    ctxMaxOutH_ = maxOutH;
    ctxFlags_ = flags;
    ctxPreferFsr4_ = preferFsr4;

    ffxQueryGetProviderVersion verQuery{};
    verQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (ffx_->query(&context_, &verQuery.header) == FFX_API_RETURN_OK && verQuery.versionName)
    {
        ParseSemVer(verQuery.versionName, versionMajor_, versionMinor_, versionPatch_);
        // Publish only the confirmed outcome of this request, never a menu preference.
        if (versionMajor_ > 0 && versionMajor_ < (preferFsr4 ? 4u : 3u))
            compatibilityFlags_.store(SOMNIUM_STATUS_UPSCALE_FALLBACK);
        LogInfo("FSR Upscaler context created: provider='%s' (id=0x%llX) %ux%u -> %ux%u",
            verQuery.versionName, static_cast<unsigned long long>(verQuery.versionId),
            maxRenderW, maxRenderH, maxOutW, maxOutH);
    }
    else
    {
        LogInfo("FSR Upscaler context created: %ux%u -> %ux%u", maxRenderW, maxRenderH, maxOutW, maxOutH);
    }

    return true;
}

bool FsrUpscalerEngine::EnsureReactiveMask(uint32_t width, uint32_t height)
{
    if (reactiveMask_ && reactiveW_ == width && reactiveH_ == height)
        return true;

    // Drain GPU before freeing an in-flight reactive mask texture (prevents use-after-free on quality/res changes)
    if (reactiveMask_)
    {
        if (!WaitForGpuIdle()) return false;
        reactiveMask_.Reset();
        reactiveW_ = reactiveH_ = 0;
    }

    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc = { 1, 0 };
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    HRESULT hr = device_->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&reactiveMask_));

    if (FAILED(hr))
    {
        LogWarn("FsrUpscaler: failed to allocate R8 auto-reactive mask (%ux%u), hr=0x%08X",
            width, height, static_cast<unsigned>(hr));
        return false;
    }

    reactiveW_ = width;
    reactiveH_ = height;
    return true;
}

bool FsrUpscalerEngine::GetJitterPhaseCount(uint32_t renderW, uint32_t displayW, int32_t& outPhases)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ffx_ || !ffx_->query || !context_)
        return false;

    ffxQueryDescUpscaleGetJitterPhaseCount desc{};
    desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    desc.renderWidth = renderW;
    desc.displayWidth = displayW;
    desc.pOutPhaseCount = &outPhases;
    return ffx_->query(&context_, &desc.header) == FFX_API_RETURN_OK;
}

bool FsrUpscalerEngine::GetJitterOffset(int32_t index, int32_t phaseCount, float& outX, float& outY)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ffx_ || !ffx_->query || !context_)
        return false;

    ffxQueryDescUpscaleGetJitterOffset desc{};
    desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    desc.index = index;
    desc.phaseCount = phaseCount;
    desc.pOutX = &outX;
    desc.pOutY = &outY;
    return ffx_->query(&context_, &desc.header) == FFX_API_RETURN_OK;
}

bool FsrUpscalerEngine::PrepareForDispatch(const SomniumFrameSubmission& sub, bool wantAutoReactive)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device_ || !queue_ || !ffx_ || !ffx_->IsReady())
        return false;

    uint32_t createFlags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (sub.flags & SOMNIUM_FRAME_DEPTH_INVERTED)
        createFlags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (sub.flags & SOMNIUM_FRAME_DEPTH_INFINITE)
        createFlags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    if (sub.flags & SOMNIUM_FRAME_MV_JITTERED)
        createFlags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

    static const bool envPreferFsr4 = []() {
        wchar_t buf[8]{};
        return GetEnvironmentVariableW(L"SOMNIUM_PREFER_FSR4", buf, 8) > 0 && buf[0] == L'1';
    }();
    const bool preferFsr4 = envPreferFsr4 || ((sub.flags & SOMNIUM_FRAME_PREFER_FSR4) != 0);

    if (!EnsureFence())
        return false;
    if (!EnsureContext(sub.renderWidth, sub.renderHeight, sub.outputWidth, sub.outputHeight, createFlags, preferFsr4))
        return false;

    if (wantAutoReactive)
    {
        EnsureReactiveMask(sub.renderWidth, sub.renderHeight);
    }
    return true;
}

bool FsrUpscalerEngine::RecordDispatch(
    ID3D12GraphicsCommandList* cmdList,
    const SomniumFrameSubmission& sub,
    ID3D12Resource* colorRes,
    ID3D12Resource* depthRes,
    ID3D12Resource* mvRes,
    ID3D12Resource* outputRes,
    ID3D12Resource* opaqueRes,
    ID3D12Resource* prebuiltReactiveRes)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cmdList || !context_ || !ffx_ || !ffx_->dispatch)
        return false;
    if (!colorRes || !depthRes || !mvRes || !outputRes)
        return false;

    // Caller has explicitly transitioned inputs to NON_PIXEL_SHADER_RESOURCE and output to UNORDERED_ACCESS
    // (matching proven LCFSR RX 7900 XTX barrier contract).
    FfxApiResource colorFfx = MakeColorFfxResource(colorRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    FfxApiResource depthFfx = MakeDepthFfxResource(depthRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    FfxApiResource mvFfx = MakeColorFfxResource(mvRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    FfxApiResource outputFfx = MakeColorFfxResource(outputRes, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);

    FfxApiResource reactiveFfx{};
    bool reactiveTransitionedToRead = false;
    if (prebuiltReactiveRes != nullptr)
    {
        reactiveFfx = ffxApiGetResourceDX12(prebuiltReactiveRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        reactiveFfx.description.format = FFX_API_SURFACE_FORMAT_R8_UNORM;
    }
    else
    {
        const bool useAutoReactive =
            ((sub.flags & SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE) != 0) &&
            opaqueRes != nullptr &&
            reactiveMask_ != nullptr &&
            reactiveW_ == sub.renderWidth &&
            reactiveH_ == sub.renderHeight;

        if (useAutoReactive)
        {
            D3D12_RESOURCE_BARRIER reactToUav{};
            reactToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            reactToUav.Transition.pResource = reactiveMask_.Get();
            reactToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            reactToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            reactToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            cmdList->ResourceBarrier(1, &reactToUav);

            FfxApiResource opaqueFfx = MakeColorFfxResource(opaqueRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            FfxApiResource reactOutFfx = ffxApiGetResourceDX12(reactiveMask_.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
            reactOutFfx.description.format = FFX_API_SURFACE_FORMAT_R8_UNORM;

            ffxDispatchDescUpscaleGenerateReactiveMask reactDesc{};
            reactDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
            reactDesc.commandList = cmdList;
            reactDesc.colorOpaqueOnly = opaqueFfx;
            reactDesc.colorPreUpscale = colorFfx;
            reactDesc.outReactive = reactOutFfx;
            reactDesc.renderSize = { sub.renderWidth, sub.renderHeight };
            // Gentle non-binary auto-reactive mask: preserves rock-solid temporal AA on static ship
            // monitor text and distant thin lines (moving teammate nameplates use targeted reactive mask).
            reactDesc.scale = 0.25f;
            reactDesc.cutoffThreshold = 0.35f;
            reactDesc.binaryValue = 0.25f;
            reactDesc.flags =
                FFX_UPSCALE_AUTOREACTIVEFLAGS_APPLY_TONEMAP |
                FFX_UPSCALE_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;

            ffxReturnCode_t reactRc = ffx_->dispatch(&context_, &reactDesc.header);
            if (reactRc == FFX_API_RETURN_OK)
            {
                D3D12_RESOURCE_BARRIER reactToSrv{};
                reactToSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                reactToSrv.Transition.pResource = reactiveMask_.Get();
                reactToSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                reactToSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                reactToSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                cmdList->ResourceBarrier(1, &reactToSrv);

                reactiveFfx = ffxApiGetResourceDX12(reactiveMask_.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                reactiveFfx.description.format = FFX_API_SURFACE_FORMAT_R8_UNORM;
                reactiveTransitionedToRead = true;
            }
            else
            {
                D3D12_RESOURCE_BARRIER reactToCommon{};
                reactToCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                reactToCommon.Transition.pResource = reactiveMask_.Get();
                reactToCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                reactToCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                reactToCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                cmdList->ResourceBarrier(1, &reactToCommon);
                reactiveFfx = {};
            }
        }
    }

    ffxDispatchDescUpscale dispatchDesc{};
    dispatchDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatchDesc.commandList = cmdList;
    dispatchDesc.color = colorFfx;
    dispatchDesc.depth = depthFfx;
    dispatchDesc.motionVectors = mvFfx;
    dispatchDesc.exposure = {};
    dispatchDesc.reactive = reactiveFfx;
    dispatchDesc.transparencyAndComposition = {};
    dispatchDesc.output = outputFfx;
    dispatchDesc.jitterOffset = { sub.jitterOffsetX, sub.jitterOffsetY };
    dispatchDesc.motionVectorScale = { sub.motionVectorScaleX, sub.motionVectorScaleY };
    dispatchDesc.renderSize = { sub.renderWidth, sub.renderHeight };
    dispatchDesc.upscaleSize = { sub.outputWidth, sub.outputHeight };
    dispatchDesc.enableSharpening = (sub.flags & SOMNIUM_FRAME_ENABLE_SHARPENING) != 0;
    dispatchDesc.sharpness = std::clamp(sub.sharpness, 0.0f, 1.0f);
    dispatchDesc.frameTimeDelta = std::clamp(sub.frameTimeDeltaMs, 0.1f, 1000.0f);
    dispatchDesc.preExposure = (sub.preExposure > 0.0001f) ? sub.preExposure : 1.0f;
    dispatchDesc.reset = (sub.flags & SOMNIUM_FRAME_RESET_HISTORY) != 0;
    dispatchDesc.cameraNear = sub.cameraNear;
    dispatchDesc.cameraFar = sub.cameraFar;
    dispatchDesc.cameraFovAngleVertical = sub.cameraFovVerticalRadians;
    dispatchDesc.viewSpaceToMetersFactor = 1.0f;
    dispatchDesc.flags = 0;

    ffxReturnCode_t rc = ffx_->dispatch(&context_, &dispatchDesc.header);

    if (reactiveTransitionedToRead)
    {
        D3D12_RESOURCE_BARRIER reactToCommon{};
        reactToCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        reactToCommon.Transition.pResource = reactiveMask_.Get();
        reactToCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        reactToCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        reactToCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmdList->ResourceBarrier(1, &reactToCommon);
    }

    if (rc != FFX_API_RETURN_OK)
    {
        LogError("FsrUpscaler: ffxDispatch failed rc=%u", rc);
        return false;
    }

    return true;
}

} // namespace somnium
