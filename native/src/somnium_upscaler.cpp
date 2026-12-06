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
    return EnsureCommandObjects();
}

bool FsrUpscalerEngine::EnsureCommandObjects()
{
    if (!device_ || !queue_)
        return false;
    if (cmdAllocators_[0] && cmdList_ && fence_ && fenceEvent_)
        return true;

    for (uint32_t i = 0; i < kFrameRingSize; ++i)
    {
        HRESULT hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocators_[i]));
        if (FAILED(hr))
        {
            LogError("FsrUpscaler: CreateCommandAllocator[%u] failed hr=0x%08X", i, static_cast<unsigned>(hr));
            return false;
        }
        slotFenceValues_[i] = 0;
    }

    HRESULT hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocators_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_));
    if (FAILED(hr))
    {
        LogError("FsrUpscaler: CreateCommandList failed hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }
    cmdList_->Close();

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr))
    {
        LogError("FsrUpscaler: CreateFence failed hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }

    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return fenceEvent_ != nullptr;
}

void FsrUpscalerEngine::WaitForGpuIdle()
{
    if (!queue_ || !fence_ || !fenceEvent_)
        return;

    const uint64_t val = ++fenceValue_;
    if (SUCCEEDED(queue_->Signal(fence_.Get(), val)))
    {
        if (fence_->GetCompletedValue() < val)
        {
            fence_->SetEventOnCompletion(val, fenceEvent_);
            WaitForSingleObject(fenceEvent_, 2000);
        }
    }
}

void FsrUpscalerEngine::Shutdown()
{
    std::lock_guard<std::mutex> lock(mutex_);
    WaitForGpuIdle();

    if (context_ && ffx_ && ffx_->destroyContext)
    {
        ffx_->destroyContext(&context_, nullptr);
        context_ = nullptr;
    }

    reactiveMask_.Reset();
    reactiveW_ = reactiveH_ = 0;

    cmdList_.Reset();
    for (uint32_t i = 0; i < kFrameRingSize; ++i)
    {
        cmdAllocators_[i].Reset();
        slotFenceValues_[i] = 0;
    }
    fence_.Reset();
    if (fenceEvent_)
    {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    ctxMaxRenderW_ = ctxMaxRenderH_ = ctxMaxOutW_ = ctxMaxOutH_ = ctxFlags_ = 0;
}

bool FsrUpscalerEngine::EnsureContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t maxOutW, uint32_t maxOutH, uint32_t flags)
{
    if (!device_ || !ffx_ || !ffx_->IsReady())
        return false;

    if (context_ &&
        ctxMaxRenderW_ >= maxRenderW &&
        ctxMaxRenderH_ >= maxRenderH &&
        ctxMaxOutW_ == maxOutW &&
        ctxMaxOutH_ == maxOutH &&
        ctxFlags_ == flags)
    {
        return true;
    }

    WaitForGpuIdle();
    if (context_)
    {
        ffx_->destroyContext(&context_, nullptr);
        context_ = nullptr;
    }

    // Always size context up to display resolution with DYNAMIC_RESOLUTION so quality/ESC transitions never tear down the context
    const uint32_t allocMaxRenderW = std::max(maxRenderW, maxOutW);
    const uint32_t allocMaxRenderH = std::max(maxRenderH, maxOutH);
    const uint32_t effectiveFlags = flags | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;

    // Enumerate available upscaler providers and pin the latest FSR 3.1.x provider
    // (avoids running RDNA4-only FSR 4.x ML FP8 shaders on RDNA3 / non-RDNA4 GPUs, which causes black 8x8 tile corruption & TDR!)
    uint64_t selectedVersionId = 0;
    const char* selectedVersionName = nullptr;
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
                uint32_t bestMinor = 0, bestPatch = 0;
                for (uint64_t i = 0; i < count; ++i)
                {
                    LogInfo("  Available FSR Upscaler provider[%llu]: '%s' (id=0x%llX)",
                        static_cast<unsigned long long>(i),
                        names[i] ? names[i] : "<null>",
                        static_cast<unsigned long long>(ids[i]));
                    uint32_t maj = 0, min = 0, pat = 0;
                    ParseSemVer(names[i], maj, min, pat);
                    if (maj == 3 && (selectedVersionId == 0 || min > bestMinor || (min == bestMinor && pat >= bestPatch)))
                    {
                        bestMinor = min;
                        bestPatch = pat;
                        selectedVersionId = ids[i];
                        selectedVersionName = names[i];
                    }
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

    ffxOverrideVersion overrideDesc{};
    overrideDesc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    overrideDesc.versionId = selectedVersionId;

    upscaleDesc.header.pNext = &backendDesc.header;
    if (selectedVersionId != 0)
    {
        backendDesc.header.pNext = &overrideDesc.header;
        overrideDesc.header.pNext = nullptr;
        LogInfo("Pinning FSR Upscaler to FSR 3.x provider '%s' (id=0x%llX).",
            selectedVersionName ? selectedVersionName : "3.x",
            static_cast<unsigned long long>(selectedVersionId));
    }
    else
    {
        backendDesc.header.pNext = nullptr;
    }

    ffxReturnCode_t rc = ffx_->createContext(&context_, &upscaleDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK && selectedVersionId != 0)
    {
        backendDesc.header.pNext = nullptr;
        rc = ffx_->createContext(&context_, &upscaleDesc.header, nullptr);
    }

    if (rc != FFX_API_RETURN_OK || !context_)
    {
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

    ffxQueryGetProviderVersion verQuery{};
    verQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (ffx_->query(&context_, &verQuery.header) == FFX_API_RETURN_OK && verQuery.versionName)
    {
        ParseSemVer(verQuery.versionName, versionMajor_, versionMinor_, versionPatch_);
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

    reactiveMask_.Reset();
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
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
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

bool FsrUpscalerEngine::Dispatch(
    ID3D11DeviceContext* d3d11Ctx,
    ID3D11On12Device* d3d11On12,
    const SomniumFrameSubmission& sub,
    float& outGpuMs)
{
    outGpuMs = 0.0f;
    std::lock_guard<std::mutex> lock(mutex_);

    if (!d3d11Ctx || !d3d11On12 || !device_ || !queue_ || !ffx_ || !ffx_->IsReady())
        return false;

    if (!sub.colorInputTexture || !sub.depthInputTexture || !sub.motionVectorTexture || !sub.upscaleOutputTexture)
        return false;

    uint32_t createFlags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (sub.flags & SOMNIUM_FRAME_DEPTH_INVERTED)
        createFlags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (sub.flags & SOMNIUM_FRAME_DEPTH_INFINITE)
        createFlags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    if (sub.flags & SOMNIUM_FRAME_MV_JITTERED)
        createFlags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

    if (!EnsureCommandObjects())
        return false;
    if (!EnsureContext(sub.renderWidth, sub.renderHeight, sub.outputWidth, sub.outputHeight, createFlags))
        return false;

    // Flush D3D11 commands so Unity's HDRP writes into color/depth/MV are visible on D3D12
    d3d11Ctx->Flush();

    ComPtr<ID3D12Resource> colorRes, depthRes, mvRes, outputRes, opaqueRes;
    if (FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.colorInputTexture), colorRes)) ||
        FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.depthInputTexture), depthRes)) ||
        FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.motionVectorTexture), mvRes)) ||
        FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.upscaleOutputTexture), outputRes)))
    {
        LogError("FsrUpscaler: failed to unwrap one or more Unity D3D11 textures to D3D12.");
        return false;
    }

    bool useAutoReactive = (sub.flags & SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE) && sub.opaqueOnlyTexture != nullptr;
    if (useAutoReactive)
    {
        if (FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.opaqueOnlyTexture), opaqueRes)) ||
            !EnsureReactiveMask(sub.renderWidth, sub.renderHeight))
        {
            useAutoReactive = false;
        }
    }

    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    // Wait ONLY if this ring slot from 3 frames ago is still executing on the GPU (no per-frame CPU stall!)
    const uint32_t slot = ringSlot_;
    ringSlot_ = (ringSlot_ + 1) % kFrameRingSize;
    if (slotFenceValues_[slot] > 0 && fence_->GetCompletedValue() < slotFenceValues_[slot])
    {
        fence_->SetEventOnCompletion(slotFenceValues_[slot], fenceEvent_);
        WaitForSingleObject(fenceEvent_, 2000);
    }

    cmdAllocators_[slot]->Reset();
    cmdList_->Reset(cmdAllocators_[slot].Get(), nullptr);

    // Build FfxApiResource wrappers with typeless-safe formats
    auto makeColorResource = [](ID3D12Resource* r, uint32_t state, uint32_t extraUsage = 0) {
        FfxApiResource res = ffxApiGetResourceDX12(r, state, extraUsage);
        if (r)
        {
            D3D12_RESOURCE_DESC d = r->GetDesc();
            res.description.format = ResolveFfxFormatForColor(d.Format);
        }
        return res;
    };
    auto makeDepthResource = [](ID3D12Resource* r, uint32_t state) {
        FfxApiResource res = ffxApiGetResourceDX12(r, state, 0);
        if (r)
        {
            D3D12_RESOURCE_DESC d = r->GetDesc();
            res.description.format = ResolveFfxFormatForDepth(d.Format);
        }
        return res;
    };

    FfxApiResource colorFfx = makeColorResource(colorRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
    FfxApiResource depthFfx = makeDepthResource(depthRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
    FfxApiResource mvFfx = makeColorResource(mvRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
    FfxApiResource outputFfx = makeColorResource(outputRes.Get(), FFX_API_RESOURCE_STATE_COMMON, FFX_API_RESOURCE_USAGE_UAV);

    FfxApiResource reactiveFfx{};
    if (useAutoReactive && opaqueRes && reactiveMask_)
    {
        FfxApiResource opaqueFfx = makeColorResource(opaqueRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
        reactiveFfx = ffxApiGetResourceDX12(reactiveMask_.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);

        ffxDispatchDescUpscaleGenerateReactiveMask reactDesc{};
        reactDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
        reactDesc.commandList = cmdList_.Get();
        reactDesc.colorOpaqueOnly = opaqueFfx;
        reactDesc.colorPreUpscale = colorFfx;
        reactDesc.outReactive = reactiveFfx;
        reactDesc.renderSize = { sub.renderWidth, sub.renderHeight };
        reactDesc.scale = 1.0f;
        reactDesc.cutoffThreshold = 0.2f;
        reactDesc.binaryValue = 0.9f;
        reactDesc.flags =
            FFX_UPSCALE_AUTOREACTIVEFLAGS_APPLY_TONEMAP |
            FFX_UPSCALE_AUTOREACTIVEFLAGS_APPLY_THRESHOLD |
            FFX_UPSCALE_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;

        ffxReturnCode_t reactRc = ffx_->dispatch(&context_, &reactDesc.header);
        if (reactRc != FFX_API_RETURN_OK)
        {
            reactiveFfx = {};
        }
    }

    ffxDispatchDescUpscale dispatchDesc{};
    dispatchDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatchDesc.commandList = cmdList_.Get();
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
    if (rc != FFX_API_RETURN_OK)
    {
        cmdList_->Close();
        LogError("FsrUpscaler: ffxDispatch failed rc=%u", rc);
        return false;
    }

    // Ensure all UAV writes to output are flushed before returning resources to D3D11On12
    D3D12_RESOURCE_BARRIER uavBarrier{};
    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavBarrier.UAV.pResource = outputRes.Get();
    cmdList_->ResourceBarrier(1, &uavBarrier);

    cmdList_->Close();
    ID3D12CommandList* lists[] = { cmdList_.Get() };
    queue_->ExecuteCommandLists(1, lists);

    // Signal GPU fence asynchronously — NO synchronous CPU WaitForSingleObject here!
    // D3D11On12 ReturnUnderlyingResource synchronizes D3D11 work to this GPU fence directly on the queue.
    const uint64_t signalVal = ++fenceValue_;
    HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
    slotFenceValues_[slot] = SUCCEEDED(sigHr) ? signalVal : 0;

    ComPtr<ID3D11On12Device2> dev2;
    if (SUCCEEDED(d3d11On12->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2)
    {
        ID3D11Resource* returnRes[5] = {
            static_cast<ID3D11Resource*>(sub.colorInputTexture),
            static_cast<ID3D11Resource*>(sub.depthInputTexture),
            static_cast<ID3D11Resource*>(sub.motionVectorTexture),
            static_cast<ID3D11Resource*>(sub.upscaleOutputTexture),
            useAutoReactive ? static_cast<ID3D11Resource*>(sub.opaqueOnlyTexture) : nullptr
        };
        UINT count = useAutoReactive ? 5u : 4u;
        ID3D12Fence* fences[1] = { fence_.Get() };
        UINT64 values[1] = { signalVal };
        for (UINT i = 0; i < count; ++i)
        {
            if (returnRes[i])
            {
                if (SUCCEEDED(sigHr))
                    dev2->ReturnUnderlyingResource(returnRes[i], 1, values, fences);
                else
                    dev2->ReturnUnderlyingResource(returnRes[i], 0, nullptr, nullptr);
            }
        }
    }

    QueryPerformanceCounter(&t1);
    outGpuMs = static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart));
    return true;
}

} // namespace somnium
