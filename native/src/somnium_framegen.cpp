#include "somnium_internal.h"

#include <algorithm>
#include <cstdio>

namespace somnium {

namespace {
void ParseFgSemVer(const char* name, uint32_t& maj, uint32_t& min, uint32_t& pat)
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

bool FsrFrameGenEngine::Initialize(
    ID3D12Device* device,
    ID3D12CommandQueue* queue,
    const FfxFunctions* ffx,
    AntiLag2Controller* antiLag2)
{
    std::lock_guard<std::mutex> lock(mutex_);
    device_ = device;
    queue_ = queue;
    ffx_ = ffx;
    antiLag2_ = antiLag2;
    return EnsureCommandObjects();
}

bool FsrFrameGenEngine::EnsureCommandObjects()
{
    if (!device_ || !queue_)
        return false;
    if (cmdAllocators_[0] && cmdList_ && fence_ && fenceEvent_)
        return true;

    for (uint32_t i = 0; i < kFgRingSize; ++i)
    {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocators_[i]))))
            return false;
        slotFenceValues_[i] = 0;
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocators_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_))))
        return false;
    cmdList_->Close();

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
        return false;
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return fenceEvent_ != nullptr;
}

void FsrFrameGenEngine::WaitForGpuIdle()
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

bool FsrFrameGenEngine::CreateSwapChainForHwnd(
    IDXGIFactory* factory,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    ComPtr<IDXGISwapChain4>& outSwapChain)
{
    std::lock_guard<std::mutex> lock(mutex_);
    outSwapChain.Reset();

    if (!factory || !queue_ || !desc || !ffx_ || !ffx_->IsReady())
        return false;

    DXGI_SWAP_CHAIN_DESC1 localDesc = *desc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFs{};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFs = nullptr;
    if (fullscreenDesc)
    {
        localFs = *fullscreenDesc;
        pFs = &localFs;
    }

    IDXGISwapChain4* rawSwapChain = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 scDesc{};
    scDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    scDesc.swapchain = &rawSwapChain;
    scDesc.hwnd = hwnd;
    scDesc.desc = &localDesc;
    scDesc.fullscreenDesc = pFs;
    scDesc.dxgiFactory = factory;
    scDesc.gameQueue = queue_;

    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 verDesc{};
    verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    verDesc.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    scDesc.header.pNext = &verDesc.header;

    ffxReturnCode_t rc = ffx_->createContext(&fgSwapChainContext_, &scDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK)
    {
        scDesc.header.pNext = nullptr;
        rc = ffx_->createContext(&fgSwapChainContext_, &scDesc.header, nullptr);
    }

    if (rc != FFX_API_RETURN_OK || !fgSwapChainContext_ || !rawSwapChain)
    {
        LogWarn("FsrFrameGen: failed to create FSR 3 FG SwapChain (rc=%u). Falling back to standard DX12 SwapChain.", rc);
        fgSwapChainContext_ = nullptr;
        return false;
    }

    outSwapChain.Attach(rawSwapChain);
    LogInfo("FSR 3 Frame Generation SwapChain created (%ux%u, fmt=%u, buffers=%u).",
        localDesc.Width, localDesc.Height, static_cast<unsigned>(localDesc.Format), localDesc.BufferCount);
    return true;
}

bool FsrFrameGenEngine::EnsureFrameGenContext(
    uint32_t displayW,
    uint32_t displayH,
    uint32_t maxRenderW,
    uint32_t maxRenderH,
    DXGI_FORMAT backBufferFormat,
    DXGI_FORMAT hudLessFormat,
    bool asyncCompute,
    bool depthInverted,
    bool depthInfinite,
    bool mvJittered)
{
    if (!device_ || !ffx_ || !ffx_->IsReady() || !fgSwapChainContext_)
        return false;

    uint32_t flags = 0;
    if (asyncCompute)
        flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
    if (depthInverted)
        flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (depthInfinite)
        flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (mvJittered)
        flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

    if (fgContext_ &&
        displayW_ == displayW &&
        displayH_ == displayH &&
        maxRenderW_ >= maxRenderW &&
        maxRenderH_ >= maxRenderH &&
        backBufferFormat_ == backBufferFormat &&
        hudLessFormat_ == hudLessFormat &&
        fgCreateFlags_ == flags)
    {
        return true;
    }

    DestroyFrameGenContext();

    ffxCreateContextDescFrameGeneration fgDesc{};
    fgDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    fgDesc.flags = flags;
    fgDesc.displaySize = { displayW, displayH };
    fgDesc.maxRenderSize = { std::max(maxRenderW, displayW), std::max(maxRenderH, displayH) };
    fgDesc.backBufferFormat = ResolveFfxFormatForColor(backBufferFormat);

    ffxCreateBackendDX12Desc backendDesc{};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendDesc.device = device_;

    ffxCreateContextDescFrameGenerationVersion verDesc{};
    verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    verDesc.version = FFX_FRAMEGENERATION_VERSION;

    ffxCreateContextDescFrameGenerationHudless hudlessDesc{};
    hudlessDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hudlessDesc.hudlessBackBufferFormat = ResolveFfxFormatForColor(hudLessFormat);

    fgDesc.header.pNext = &backendDesc.header;
    backendDesc.header.pNext = &verDesc.header;
    if (hudLessFormat != DXGI_FORMAT_UNKNOWN && hudLessFormat != backBufferFormat)
    {
        verDesc.header.pNext = &hudlessDesc.header;
        hudlessDesc.header.pNext = nullptr;
    }
    else
    {
        verDesc.header.pNext = nullptr;
    }

    ffxReturnCode_t rc = ffx_->createContext(&fgContext_, &fgDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK)
    {
        // Retry without optional version/hudless chain
        backendDesc.header.pNext = nullptr;
        rc = ffx_->createContext(&fgContext_, &fgDesc.header, nullptr);
    }

    if (rc != FFX_API_RETURN_OK || !fgContext_)
    {
        LogError("FsrFrameGen: ffxCreateContext failed rc=%u (%ux%u, fmt=%u)",
            rc, displayW, displayH, static_cast<unsigned>(backBufferFormat));
        fgContext_ = nullptr;
        return false;
    }

    displayW_ = displayW;
    displayH_ = displayH;
    maxRenderW_ = fgDesc.maxRenderSize.width;
    maxRenderH_ = fgDesc.maxRenderSize.height;
    backBufferFormat_ = backBufferFormat;
    hudLessFormat_ = hudLessFormat;
    fgCreateFlags_ = flags;
    pendingReset_ = true;

    ffxQueryGetProviderVersion verQuery{};
    verQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (ffx_->query(&fgContext_, &verQuery.header) == FFX_API_RETURN_OK && verQuery.versionName)
    {
        ParseFgSemVer(verQuery.versionName, versionMajor_, versionMinor_, versionPatch_);
        LogInfo("FSR 3 FrameGen context created: provider='%s' (%ux%u, hudlessFmt=%u)",
            verQuery.versionName, displayW, displayH, static_cast<unsigned>(hudLessFormat));
    }
    else
    {
        LogInfo("FSR 3 FrameGen context created (%ux%u).", displayW, displayH);
    }

    return true;
}

void FsrFrameGenEngine::DestroyFrameGenContext()
{
    WaitForGpuIdle();
    if (fgSwapChainContext_ && ffx_ && ffx_->dispatch)
    {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
        waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        ffx_->dispatch(&fgSwapChainContext_, &waitDesc.header);
    }
    if (fgContext_ && ffx_ && ffx_->destroyContext)
    {
        ffx_->destroyContext(&fgContext_, nullptr);
        fgContext_ = nullptr;
    }
    activeGenerating_.store(false, std::memory_order_release);
}

void FsrFrameGenEngine::OnBeforeResize()
{
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyFrameGenContext();
    for (uint32_t i = 0; i < kFgRingSize; ++i)
        hudLessCopies_[i].Reset();
    hudLessCopyW_ = hudLessCopyH_ = 0;
    hudLessCopyFormat_ = DXGI_FORMAT_UNKNOWN;
    hasValidHudLessCopy_ = false;
    pendingReset_ = true;
}

void FsrFrameGenEngine::Shutdown()
{
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyFrameGenContext();

    if (fgSwapChainContext_ && ffx_ && ffx_->destroyContext)
    {
        ffx_->destroyContext(&fgSwapChainContext_, nullptr);
        fgSwapChainContext_ = nullptr;
    }

    for (uint32_t i = 0; i < kFgRingSize; ++i)
    {
        hudLessCopies_[i].Reset();
        cmdAllocators_[i].Reset();
        slotFenceValues_[i] = 0;
    }
    cmdList_.Reset();
    fence_.Reset();
    if (fenceEvent_)
    {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
}

void FsrFrameGenEngine::SetUserState(bool enabled, uint32_t debugFlags)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled != userEnabled_)
    {
        pendingReset_ = true;
    }
    userEnabled_ = enabled;
    userDebugFlags_ = debugFlags;
}

bool FsrFrameGenEngine::PrepareFrame(
    ID3D11DeviceContext* d3d11Ctx,
    ID3D11On12Device* d3d11On12,
    const SomniumFrameSubmission& sub)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fgSwapChainContext_ || !ffx_ || !ffx_->IsReady() || !d3d11Ctx || !d3d11On12)
        return false;

    frameRequestedFg_ = (sub.flags & SOMNIUM_FRAME_ENABLE_FRAME_GENERATION) != 0;
    frameRequestedHudLess_ = (sub.flags & SOMNIUM_FRAME_FG_HUDLESS) != 0;
    frameRequestedAsync_ = (sub.flags & SOMNIUM_FRAME_FG_ASYNC_COMPUTE) != 0;
    if (sub.flags & SOMNIUM_FRAME_RESET_HISTORY)
        pendingReset_ = true;

    if (!frameRequestedFg_ || !userEnabled_)
        return true;

    if (!sub.depthInputTexture || !sub.motionVectorTexture)
        return false;

    uint32_t scW = displayW_ ? displayW_ : sub.outputWidth;
    uint32_t scH = displayH_ ? displayH_ : sub.outputHeight;
    DXGI_FORMAT bbFmt = (backBufferFormat_ != DXGI_FORMAT_UNKNOWN) ? backBufferFormat_ : DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_FORMAT hlFmt = (frameRequestedHudLess_ && hasValidHudLessCopy_) ? hudLessCopyFormat_ : DXGI_FORMAT_UNKNOWN;

    if (!EnsureCommandObjects())
        return false;
    if (!EnsureFrameGenContext(
            scW, scH,
            sub.renderWidth, sub.renderHeight,
            bbFmt, hlFmt,
            frameRequestedAsync_,
            (sub.flags & SOMNIUM_FRAME_DEPTH_INVERTED) != 0,
            (sub.flags & SOMNIUM_FRAME_DEPTH_INFINITE) != 0,
            (sub.flags & SOMNIUM_FRAME_MV_JITTERED) != 0))
    {
        return false;
    }

    d3d11Ctx->Flush();

    ComPtr<ID3D12Resource> depthRes, mvRes;
    if (FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.depthInputTexture), depthRes)) ||
        FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, static_cast<ID3D11Resource*>(sub.motionVectorTexture), mvRes)))
    {
        return false;
    }

    // Use next monotonic FG frameID (matches the frameID that will be configured at Present)
    const uint64_t nextFrameId = fgFrameId_ + 1;

    FfxApiResource depthFfx = ffxApiGetResourceDX12(depthRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
    depthFfx.description.format = ResolveFfxFormatForDepth(depthRes->GetDesc().Format);

    FfxApiResource mvFfx = ffxApiGetResourceDX12(mvRes.Get(), FFX_API_RESOURCE_STATE_COMMON);
    mvFfx.description.format = ResolveFfxFormatForColor(mvRes->GetDesc().Format);

    const uint32_t slot = ringSlot_;
    ringSlot_ = (ringSlot_ + 1) % kFgRingSize;
    if (slotFenceValues_[slot] > 0 && fence_->GetCompletedValue() < slotFenceValues_[slot])
    {
        fence_->SetEventOnCompletion(slotFenceValues_[slot], fenceEvent_);
        WaitForSingleObject(fenceEvent_, 2000);
    }

    cmdAllocators_[slot]->Reset();
    cmdList_->Reset(cmdAllocators_[slot].Get(), nullptr);

    ffxDispatchDescFrameGenerationPrepareV2 prep{};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep.frameID = nextFrameId;
    prep.flags = 0;
    prep.commandList = cmdList_.Get();
    prep.renderSize = { sub.renderWidth, sub.renderHeight };
    prep.jitterOffset = { sub.jitterOffsetX, sub.jitterOffsetY };
    prep.motionVectorScale = { sub.motionVectorScaleX, sub.motionVectorScaleY };
    prep.frameTimeDelta = std::clamp(sub.frameTimeDeltaMs, 0.1f, 1000.0f);
    prep.reset = pendingReset_;
    prep.cameraNear = sub.cameraNear;
    prep.cameraFar = sub.cameraFar;
    prep.cameraFovAngleVertical = sub.cameraFovVerticalRadians;
    prep.viewSpaceToMetersFactor = 1.0f;
    prep.depth = depthFfx;
    prep.motionVectors = mvFfx;
    for (int i = 0; i < 3; ++i)
    {
        prep.cameraPosition[i] = sub.cameraPosition[i];
        prep.cameraUp[i] = sub.cameraUp[i];
        prep.cameraRight[i] = sub.cameraRight[i];
        prep.cameraForward[i] = sub.cameraForward[i];
    }

    ffxReturnCode_t rc = ffx_->dispatch(&fgContext_, &prep.header);
    if (rc == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE || rc == FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE)
    {
        // Fallback to legacy Prepare + PrepareCameraInfo for FSR 3.1.x providers
        #pragma warning(push)
        #pragma warning(disable: 4996)
        ffxDispatchDescFrameGenerationPrepare prepV1{};
        prepV1.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
        prepV1.frameID = nextFrameId;
        prepV1.flags = 0;
        prepV1.commandList = cmdList_.Get();
        prepV1.renderSize = { sub.renderWidth, sub.renderHeight };
        prepV1.jitterOffset = { sub.jitterOffsetX, sub.jitterOffsetY };
        prepV1.motionVectorScale = { sub.motionVectorScaleX, sub.motionVectorScaleY };
        prepV1.frameTimeDelta = std::clamp(sub.frameTimeDeltaMs, 0.1f, 1000.0f);
        prepV1.unused_reset = pendingReset_;
        prepV1.cameraNear = sub.cameraNear;
        prepV1.cameraFar = sub.cameraFar;
        prepV1.cameraFovAngleVertical = sub.cameraFovVerticalRadians;
        prepV1.viewSpaceToMetersFactor = 1.0f;
        prepV1.depth = depthFfx;
        prepV1.motionVectors = mvFfx;

        ffxDispatchDescFrameGenerationPrepareCameraInfo camInfo{};
        camInfo.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
        for (int i = 0; i < 3; ++i)
        {
            camInfo.cameraPosition[i] = sub.cameraPosition[i];
            camInfo.cameraUp[i] = sub.cameraUp[i];
            camInfo.cameraRight[i] = sub.cameraRight[i];
            camInfo.cameraForward[i] = sub.cameraForward[i];
        }
        prepV1.header.pNext = &camInfo.header;
        rc = ffx_->dispatch(&fgContext_, &prepV1.header);
        #pragma warning(pop)
        LogInfo("FsrFrameGen::PrepareFrame: fallback PrepareV1+CameraInfo returned rc=%u", rc);
    }
    cmdList_->Close();

    if (rc == FFX_API_RETURN_OK)
    {
        ID3D12CommandList* lists[] = { cmdList_.Get() };
        queue_->ExecuteCommandLists(1, lists);
    }

    const uint64_t signalVal = ++fenceValue_;
    HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
    slotFenceValues_[slot] = SUCCEEDED(sigHr) ? signalVal : 0;

    if (rc == FFX_API_RETURN_OK)
    {
        lastPreparedUnityFrameId_ = sub.frameId;
        presentsSinceLastPrepare_ = 0;
        prepareCount_.fetch_add(1, std::memory_order_relaxed);
    }

    ComPtr<ID3D11On12Device2> dev2;
    if (SUCCEEDED(d3d11On12->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2)
    {
        ID3D12Fence* fences[1] = { fence_.Get() };
        UINT64 values[1] = { signalVal };
        if (SUCCEEDED(sigHr))
        {
            dev2->ReturnUnderlyingResource(static_cast<ID3D11Resource*>(sub.depthInputTexture), 1, values, fences);
            dev2->ReturnUnderlyingResource(static_cast<ID3D11Resource*>(sub.motionVectorTexture), 1, values, fences);
        }
        else
        {
            dev2->ReturnUnderlyingResource(static_cast<ID3D11Resource*>(sub.depthInputTexture), 0, nullptr, nullptr);
            dev2->ReturnUnderlyingResource(static_cast<ID3D11Resource*>(sub.motionVectorTexture), 0, nullptr, nullptr);
        }
    }

    return rc == FFX_API_RETURN_OK;
}

void FsrFrameGenEngine::SubmitHudLessColor(
    ID3D11DeviceContext* d3d11Ctx,
    ID3D11On12Device* d3d11On12,
    uint64_t frameId,
    ID3D11Texture2D* hudLessTex,
    uint32_t width,
    uint32_t height)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device_ || !queue_ || !d3d11Ctx || !d3d11On12 || !hudLessTex || !EnsureCommandObjects())
        return;

    d3d11Ctx->Flush();
    ComPtr<ID3D12Resource> srcRes;
    if (FAILED(UnwrapD3D11ResourceToD3D12(d3d11On12, hudLessTex, srcRes)) || !srcRes)
        return;

    D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
    if (!hudLessCopies_[0] || hudLessCopyW_ != width || hudLessCopyH_ != height || hudLessCopyFormat_ != srcDesc.Format)
    {
        WaitForGpuIdle();
        for (uint32_t i = 0; i < kFgRingSize; ++i)
            hudLessCopies_[i].Reset();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dstDesc{};
        dstDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dstDesc.Width = width;
        dstDesc.Height = height;
        dstDesc.DepthOrArraySize = 1;
        dstDesc.MipLevels = 1;
        dstDesc.Format = srcDesc.Format;
        dstDesc.SampleDesc = { 1, 0 };
        dstDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dstDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        for (uint32_t i = 0; i < kFgRingSize; ++i)
        {
            if (FAILED(device_->CreateCommittedResource(
                    &heapProps,
                    D3D12_HEAP_FLAG_NONE,
                    &dstDesc,
                    D3D12_RESOURCE_STATE_COMMON,
                    nullptr,
                    IID_PPV_ARGS(&hudLessCopies_[i]))))
            {
                hasValidHudLessCopy_ = false;
                return;
            }
        }
        hudLessCopyW_ = width;
        hudLessCopyH_ = height;
        hudLessCopyFormat_ = srcDesc.Format;
        hudLessWriteSlot_ = 0;
        hudLessLatestSlot_ = 0;
    }

    const uint32_t copySlot = hudLessWriteSlot_;
    hudLessWriteSlot_ = (hudLessWriteSlot_ + 1) % kFgRingSize;
    ID3D12Resource* dstHudLess = hudLessCopies_[copySlot].Get();

    const uint32_t cmdSlot = ringSlot_;
    ringSlot_ = (ringSlot_ + 1) % kFgRingSize;
    if (slotFenceValues_[cmdSlot] > 0 && fence_->GetCompletedValue() < slotFenceValues_[cmdSlot])
    {
        fence_->SetEventOnCompletion(slotFenceValues_[cmdSlot], fenceEvent_);
        WaitForSingleObject(fenceEvent_, 2000);
    }

    cmdAllocators_[cmdSlot]->Reset();
    cmdList_->Reset(cmdAllocators_[cmdSlot].Get(), nullptr);

    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = srcRes.Get();
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = dstHudLess;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(2, barriers);

    cmdList_->CopyResource(dstHudLess, srcRes.Get());

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cmdList_->ResourceBarrier(2, barriers);

    cmdList_->Close();
    ID3D12CommandList* lists[] = { cmdList_.Get() };
    queue_->ExecuteCommandLists(1, lists);

    const uint64_t signalVal = ++fenceValue_;
    HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
    slotFenceValues_[cmdSlot] = SUCCEEDED(sigHr) ? signalVal : 0;

    ComPtr<ID3D11On12Device2> dev2;
    if (SUCCEEDED(d3d11On12->QueryInterface(IID_PPV_ARGS(&dev2))) && dev2)
    {
        ID3D12Fence* fences[1] = { fence_.Get() };
        UINT64 values[1] = { signalVal };
        if (SUCCEEDED(sigHr))
            dev2->ReturnUnderlyingResource(hudLessTex, 1, values, fences);
        else
            dev2->ReturnUnderlyingResource(hudLessTex, 0, nullptr, nullptr);
    }

    hudLessLatestSlot_ = copySlot;
    lastHudLessUnityFrameId_ = frameId;
    hasValidHudLessCopy_ = true;
}

ffxReturnCode_t FsrFrameGenEngine::PresentCallback(ffxCallbackDescFrameGenerationPresent* params, void* userCtx)
{
    auto* self = static_cast<FsrFrameGenEngine*>(userCtx);
    if (!self || !params)
        return FFX_API_RETURN_OK;

    if (self->antiLag2_)
    {
        self->antiLag2_->SetFrameGenFrameType(params->isGeneratedFrame);
    }

    if (params->isGeneratedFrame)
        self->interpolatedPresentCount_.fetch_add(1, std::memory_order_relaxed);
    else
        self->realPresentCount_.fetch_add(1, std::memory_order_relaxed);

    // Copy currentBackBuffer (real or interpolated) into outputSwapChainBuffer
    auto* cmd = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
    auto* src = static_cast<ID3D12Resource*>(params->currentBackBuffer.resource);
    auto* dst = static_cast<ID3D12Resource*>(params->outputSwapChainBuffer.resource);
    if (cmd && src && dst && src != dst)
    {
        auto toD3D12State = [](uint32_t s) -> D3D12_RESOURCE_STATES {
            switch (s)
            {
            case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            case FFX_API_RESOURCE_STATE_COMPUTE_READ:     return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            case FFX_API_RESOURCE_STATE_PIXEL_READ:       return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            case FFX_API_RESOURCE_STATE_COPY_SRC:         return D3D12_RESOURCE_STATE_COPY_SOURCE;
            case FFX_API_RESOURCE_STATE_COPY_DEST:        return D3D12_RESOURCE_STATE_COPY_DEST;
            case FFX_API_RESOURCE_STATE_GENERIC_READ:     return D3D12_RESOURCE_STATE_GENERIC_READ;
            case FFX_API_RESOURCE_STATE_RENDER_TARGET:    return D3D12_RESOURCE_STATE_RENDER_TARGET;
            case FFX_API_RESOURCE_STATE_PRESENT:          return D3D12_RESOURCE_STATE_PRESENT;
            default:                                      return D3D12_RESOURCE_STATE_COMMON;
            }
        };

        const D3D12_RESOURCE_STATES srcState = toD3D12State(params->currentBackBuffer.state);
        const D3D12_RESOURCE_STATES dstState = toD3D12State(params->outputSwapChainBuffer.state);

        D3D12_RESOURCE_BARRIER pre[2]{};
        UINT preCount = 0;
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[preCount].Transition = { src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
            ++preCount;
        }
        if (dstState != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[preCount].Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, dstState, D3D12_RESOURCE_STATE_COPY_DEST };
            ++preCount;
        }
        if (preCount > 0)
            cmd->ResourceBarrier(preCount, pre);

        cmd->CopyResource(dst, src);

        D3D12_RESOURCE_BARRIER post[2]{};
        UINT postCount = 0;
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            post[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post[postCount].Transition = { src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState };
            ++postCount;
        }
        if (dstState != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            post[postCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post[postCount].Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, dstState };
            ++postCount;
        }
        if (postCount > 0)
            cmd->ResourceBarrier(postCount, post);
    }

    return FFX_API_RETURN_OK;
}

ffxReturnCode_t FsrFrameGenEngine::FrameGenDispatchCallback(ffxDispatchDescFrameGeneration* params, void* userCtx)
{
    auto* self = static_cast<FsrFrameGenEngine*>(userCtx);
    if (!self || !params || !self->ffx_ || !self->ffx_->dispatch || !self->fgContext_)
        return FFX_API_RETURN_ERROR;

    params->reset = self->pendingReset_;
    params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    params->minMaxLuminance[0] = 0.0f;
    params->minMaxLuminance[1] = 1000.0f;

    ffxReturnCode_t rc = self->ffx_->dispatch(&self->fgContext_, &params->header);
    if (rc != FFX_API_RETURN_OK)
        LogWarn("FsrFrameGen::FrameGenDispatchCallback: dispatch returned rc=%u", rc);
    self->pendingReset_ = false;
    return rc;
}

void FsrFrameGenEngine::ConfigureForPresent(
    IDXGISwapChain4* swapChain,
    uint32_t displayW,
    uint32_t displayH,
    DXGI_FORMAT backBufferFormat)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fgSwapChainContext_ || !ffx_ || !ffx_->configure || !swapChain)
    {
        realPresentCount_.fetch_add(1, std::memory_order_relaxed);
        activeGenerating_.store(false, std::memory_order_release);
        return;
    }

    // Track swapchain geometry for context creation
    if (displayW_ == 0 || displayH_ == 0 || backBufferFormat_ == DXGI_FORMAT_UNKNOWN)
    {
        displayW_ = displayW;
        displayH_ = displayH;
        backBufferFormat_ = backBufferFormat;
    }

    // Advance monotonic FG frame ID by exactly 1
    ++fgFrameId_;

    // Enable FG only when user requested it AND gameplay actively prepared Depth+MV within the last 2 presents
    const bool enableNow =
        userEnabled_ &&
        frameRequestedFg_ &&
        fgContext_ != nullptr &&
        presentsSinceLastPrepare_ <= 2;

    ++presentsSinceLastPrepare_;

    if (!fgContext_)
    {
        realPresentCount_.fetch_add(1, std::memory_order_relaxed);
        activeGenerating_.store(false, std::memory_order_release);
        return;
    }

    uint32_t dispatchFlags = 0;
    if (userDebugFlags_ & SOMNIUM_FRAME_FG_DEBUG_TEAR_LINES)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES;
    if (userDebugFlags_ & SOMNIUM_FRAME_FG_DEBUG_RESET_INDICATOR)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS;
    if (userDebugFlags_ & SOMNIUM_FRAME_FG_DEBUG_PACING)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES;
    if (userDebugFlags_ & SOMNIUM_FRAME_FG_DEBUG_VIEW)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;

    FfxApiResource hudLessFfx{};
    ID3D12Resource* latestHudLess = hudLessCopies_[hudLessLatestSlot_].Get();
    const uint32_t resolvedHudLessFmt = ResolveFfxFormatForColor(hudLessCopyFormat_);
    const uint32_t resolvedBbFmt = ResolveFfxFormatForColor(backBufferFormat);
    const bool hudLessFormatCompatible =
        hasValidHudLessCopy_ &&
        latestHudLess != nullptr &&
        hudLessCopyW_ == displayW &&
        hudLessCopyH_ == displayH &&
        (resolvedHudLessFmt == resolvedBbFmt || hudLessCopyFormat_ == hudLessFormat_);

    if (enableNow && frameRequestedHudLess_ && hudLessFormatCompatible)
    {
        hudLessFfx = ffxApiGetResourceDX12(latestHudLess, FFX_API_RESOURCE_STATE_COMMON);
        hudLessFfx.description.format = resolvedHudLessFmt;
    }

    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = swapChain;
    cfg.presentCallback = nullptr;
    cfg.presentCallbackUserContext = nullptr;
    cfg.frameGenerationCallback = &FrameGenDispatchCallback;
    cfg.frameGenerationCallbackUserContext = this;
    cfg.frameGenerationEnabled = enableNow;
    cfg.allowAsyncWorkloads = false;
    cfg.HUDLessColor = hudLessFfx;
    cfg.flags = dispatchFlags;
    cfg.onlyPresentGenerated = false;
    cfg.generationRect = { 0, 0, static_cast<int32_t>(displayW), static_cast<int32_t>(displayH) };
    cfg.frameID = fgFrameId_;

    ffxReturnCode_t rc = ffx_->configure(&fgContext_, &cfg.header);
    if (fgFrameId_ <= 3)
        LogInfo("FsrFrameGen::ConfigureForPresent: frameId=%llu enable=%d hudLess=%d rc=%u",
            static_cast<unsigned long long>(fgFrameId_), enableNow ? 1 : 0, hudLessFfx.resource ? 1 : 0, rc);
    const bool activeNow = enableNow && rc == FFX_API_RETURN_OK;
    activeGenerating_.store(activeNow, std::memory_order_release);

    realPresentCount_.fetch_add(1, std::memory_order_relaxed);
    if (activeNow)
    {
        interpolatedPresentCount_.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace somnium
