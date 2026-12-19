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
    AntiLag2Controller* antiLag2,
    bool radeonSidecar)
{
    std::lock_guard<std::mutex> lock(mutex_);
    device_ = device;
    queue_ = queue;
    ffx_ = ffx;
    antiLag2_ = antiLag2;
    radeonPacing_ = radeonSidecar;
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
    if (FAILED(cmdList_->Close())) return false;

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
        return false;
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return fenceEvent_ != nullptr;
}

bool FsrFrameGenEngine::WaitForGpuIdle()
{
    return WaitForQueue(queue_, fence_.Get(), fenceEvent_, fenceValue_, __FUNCTION__);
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
        unsupported_.store(NoCompatibleProvider(rc));
        LogWarn("FsrFrameGen: failed to create FSR 3 FG SwapChain (rc=%u). Falling back to standard DX12 SwapChain.", rc);
        fgSwapChainContext_ = nullptr;
        return false;
    }

    unsupported_.store(false);
    outSwapChain.Attach(rawSwapChain);
    fgSwapChainRaw_ = rawSwapChain;
    pacingWindow_ = {};
    activePacing_ = FramePacing::Default;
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

    const bool allowAsync = asyncCompute && SomniumRuntime::Instance().IsSidecarMode();
    uint32_t flags = 0;
    if (allowAsync)
        flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
    if (depthInverted)
        flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (depthInfinite)
        flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (mvJittered)
        flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (SomniumRuntime::Instance().IsD3D12DebugEnabled())
        flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;

    // Normalize HUD-less format using resolved FFX surface format so R8G8B8A8_TYPELESS (27) matches
    // R8G8B8A8_UNORM (28) without tearing down & recreating fgContext_ on Frame 2!
    const uint32_t resolvedBbFfxFmt = ResolveFfxFormatForColor(backBufferFormat);
    const uint32_t resolvedHlFfxFmt = (hudLessFormat != DXGI_FORMAT_UNKNOWN)
        ? ResolveFfxFormatForColor(hudLessFormat)
        : FFX_API_SURFACE_FORMAT_UNKNOWN;
    const uint32_t effectiveHlFfxFmt =
        (resolvedHlFfxFmt != FFX_API_SURFACE_FORMAT_UNKNOWN && resolvedHlFfxFmt != resolvedBbFfxFmt)
        ? resolvedHlFfxFmt
        : FFX_API_SURFACE_FORMAT_UNKNOWN;

    if (fgContext_ &&
        displayW_ == displayW &&
        displayH_ == displayH &&
        maxRenderW_ >= maxRenderW &&
        maxRenderH_ >= maxRenderH &&
        backBufferFormat_ == backBufferFormat &&
        hudLessFfxFormat_ == effectiveHlFfxFmt &&
        fgCreateFlags_ == flags)
    {
        return true;
    }

    if (!DestroyFrameGenContext()) return false;

    ffxCreateContextDescFrameGeneration fgDesc{};
    fgDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    fgDesc.flags = flags;
    fgDesc.displaySize = { displayW, displayH };
    fgDesc.maxRenderSize = { std::max(maxRenderW, displayW), std::max(maxRenderH, displayH) };
    fgDesc.backBufferFormat = resolvedBbFfxFmt;

    ffxCreateBackendDX12Desc backendDesc{};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendDesc.device = device_;

    ffxCreateContextDescFrameGenerationVersion verDesc{};
    verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    verDesc.version = FFX_FRAMEGENERATION_VERSION;

    ffxCreateContextDescFrameGenerationHudless hudlessDesc{};
    hudlessDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hudlessDesc.hudlessBackBufferFormat = effectiveHlFfxFmt;

    fgDesc.header.pNext = &backendDesc.header;
    backendDesc.header.pNext = &verDesc.header;
    if (effectiveHlFfxFmt != FFX_API_SURFACE_FORMAT_UNKNOWN)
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
        unsupported_.store(NoCompatibleProvider(rc));
        LogError("FsrFrameGen: ffxCreateContext failed rc=%u (%ux%u, fmt=%u)",
            rc, displayW, displayH, static_cast<unsigned>(backBufferFormat));
        fgContext_ = nullptr;
        return false;
    }

    unsupported_.store(false);
    displayW_ = displayW;
    displayH_ = displayH;
    maxRenderW_ = fgDesc.maxRenderSize.width;
    maxRenderH_ = fgDesc.maxRenderSize.height;
    backBufferFormat_ = backBufferFormat;
    hudLessFfxFormat_ = effectiveHlFfxFmt;
    fgCreateFlags_ = flags;
    pendingReset_.store(true, std::memory_order_release);

    ffxQueryGetProviderVersion verQuery{};
    verQuery.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (ffx_->query(&fgContext_, &verQuery.header) == FFX_API_RETURN_OK && verQuery.versionName)
    {
        ParseFgSemVer(verQuery.versionName, versionMajor_, versionMinor_, versionPatch_);
        LogInfo("FSR 3 FrameGen context created: provider='%s' (%ux%u, bbFfxFmt=%u, hudlessFfxFmt=%u)",
            verQuery.versionName, displayW, displayH, resolvedBbFfxFmt, effectiveHlFfxFmt);
    }
    else
    {
        LogInfo("FSR 3 FrameGen context created (%ux%u).", displayW, displayH);
    }

    return true;
}

bool FsrFrameGenEngine::DestroyFrameGenContext()
{
    if (fgContext_ && fgSwapChainRaw_ && ffx_ && ffx_->configure)
    {
        // Explicitly disable FG and detach callbacks/HUD-less resource from FrameInterpolationSwapChain
        // BEFORE waiting for presents and destroying fgContext_ (prevents dangling callbacks/resources across ResizeBuffers!).
        ffxConfigureDescFrameGeneration disableCfg{};
        disableCfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        disableCfg.swapChain = fgSwapChainRaw_;
        disableCfg.presentCallback = nullptr;
        disableCfg.presentCallbackUserContext = nullptr;
        disableCfg.frameGenerationCallback = nullptr;
        disableCfg.frameGenerationCallbackUserContext = nullptr;
        disableCfg.frameGenerationEnabled = false;
        disableCfg.allowAsyncWorkloads = false;
        disableCfg.HUDLessColor = {};
        disableCfg.flags = 0;
        disableCfg.onlyPresentGenerated = false;
        disableCfg.generationRect = { 0, 0, static_cast<int32_t>(displayW_), static_cast<int32_t>(displayH_) };
        disableCfg.frameID = ++fgFrameId_;
        ffx_->configure(&fgContext_, &disableCfg.header);
    }
    if (!WaitForGpuIdle()) return false;
    if (fgSwapChainContext_ && ffx_ && ffx_->dispatch)
    {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
        waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        if (!CheckGpu(ffx_->dispatch(&fgSwapChainContext_, &waitDesc.header) == FFX_API_RETURN_OK, __FUNCTION__)) return false;
    }
    if (fgContext_ && ffx_ && ffx_->destroyContext)
    {
        ffx_->destroyContext(&fgContext_, nullptr);
        fgContext_ = nullptr;
    }
    activeGenerating_.store(false, std::memory_order_release);
    return true;
}

bool FsrFrameGenEngine::ResetSwapChain(bool release)
{
    std::lock_guard<std::mutex> lock(mutex_);
#ifdef SOMNIUM_TEST_SLOW_DRAIN
    if (!release && IsActivelyGenerating()) Sleep(5000);
#endif
    if (release && !fgSwapChainContext_) return true;
    if (!DestroyFrameGenContext()) return false;
    UpdateFramePacing(false);
    for (uint32_t i = 0; i < kFgRingSize; ++i)
        hudLessCopies_[i].Reset();
    hudLessCopyW_ = hudLessCopyH_ = 0;
    hudLessCopyFormat_ = DXGI_FORMAT_UNKNOWN;
    externalHudLessRes_ = nullptr;
    externalHudLessW_ = externalHudLessH_ = 0;
    externalHudLessFormat_ = DXGI_FORMAT_UNKNOWN;
    hudLessFfxFormat_ = 0;
    displayW_ = displayH_ = 0;
    hasValidHudLessCopy_ = false;
    preparedFgFrameId_ = 0;
    wasEnabledLastPresent_ = false;
    pendingReset_.store(true, std::memory_order_release);
    return !release || DestroySwapChainContext();
}

bool FsrFrameGenEngine::DestroySwapChainContext()
{
    if (fgSwapChainContext_)
    {
        if (!ffx_ || !ffx_->destroyContext ||
            ffx_->destroyContext(&fgSwapChainContext_, nullptr) != FFX_API_RETURN_OK)
            return false;
        fgSwapChainContext_ = nullptr;
    }
    fgSwapChainRaw_ = nullptr;
    return true;
}

bool FsrFrameGenEngine::Shutdown()
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return false;
    if (!DestroyFrameGenContext() || !DestroySwapChainContext()) return false;

    for (uint32_t i = 0; i < kFgRingSize; ++i)
    {
        hudLessCopies_[i].Reset();
        cmdAllocators_[i].Reset();
        slotFenceValues_[i] = 0;
    }
    externalHudLessRes_ = nullptr;
    externalHudLessW_ = externalHudLessH_ = 0;
    externalHudLessFormat_ = DXGI_FORMAT_UNKNOWN;
    cmdList_.Reset();
    fence_.Reset();
    if (fenceEvent_)
    {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    return true;
}

void FsrFrameGenEngine::SetUserState(bool enabled, uint32_t debugFlags)
{
    if (userEnabled_.exchange(enabled) != enabled)
    {
        pendingReset_.store(true, std::memory_order_release);
    }
    userDebugFlags_ = debugFlags;
}

bool FsrFrameGenEngine::BeginPrepareFrame(const SomniumFrameSubmission& sub, uint64_t& outTargetFgFrameId)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    outTargetFgFrameId = 0;
    // A display change may still be draining SDK work after its timeout.
    if (!lock) return false;

    if (!fgSwapChainContext_ || !ffx_ || !ffx_->IsReady())
        return false;

    frameRequestedFg_ = (sub.flags & SOMNIUM_FRAME_ENABLE_FRAME_GENERATION) != 0;
    frameRequestedHudLess_ = (sub.flags & SOMNIUM_FRAME_FG_HUDLESS) != 0;
    frameRequestedAsync_ = (sub.flags & SOMNIUM_FRAME_FG_ASYNC_COMPUTE) != 0;
    frameDeltaMs_ = sub.frameTimeDeltaMs;
    if (sub.flags & SOMNIUM_FRAME_RESET_HISTORY)
        pendingReset_.store(true, std::memory_order_release);

    if (!frameRequestedFg_ || !userEnabled_)
        return false;

    if (!sub.depthInputTexture || !sub.motionVectorTexture)
        return false;

    const uint64_t nextFrameId = fgFrameId_ + 1;
    // Enforce 1:1 PrepareV2 <-> Present pairing (never dispatch two Prepares for the same FG frameID)
    if (preparedFgFrameId_ == nextFrameId)
        return false;

    uint32_t scW = displayW_ ? displayW_ : sub.outputWidth;
    uint32_t scH = displayH_ ? displayH_ : sub.outputHeight;
    DXGI_FORMAT bbFmt = (backBufferFormat_ != DXGI_FORMAT_UNKNOWN) ? backBufferFormat_ : DXGI_FORMAT_R8G8B8A8_UNORM;
    const DXGI_FORMAT activeHlFmt = externalHudLessRes_ ? externalHudLessFormat_ : hudLessCopyFormat_;
    DXGI_FORMAT hlFmt = (frameRequestedHudLess_ && hasValidHudLessCopy_) ? activeHlFmt : DXGI_FORMAT_UNKNOWN;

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

    outTargetFgFrameId = nextFrameId;
    return true;
}

bool FsrFrameGenEngine::RecordPrepareFrame(
    ID3D12GraphicsCommandList* cmdList,
    const SomniumFrameSubmission& sub,
    uint64_t targetFgFrameId,
    ID3D12Resource* depthRes,
    ID3D12Resource* mvRes)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return false;
    if (!cmdList || !fgContext_ || !ffx_ || !ffx_->dispatch || !depthRes || !mvRes || targetFgFrameId == 0)
        return false;

    FfxApiResource depthFfx = MakeDepthFfxResource(depthRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    FfxApiResource mvFfx = MakeColorFfxResource(mvRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const bool resetNow = pendingReset_.load(std::memory_order_acquire);

    ffxDispatchDescFrameGenerationPrepareV2 prep{};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep.frameID = targetFgFrameId;
    prep.flags = 0;
    prep.commandList = cmdList;
    prep.renderSize = { sub.renderWidth, sub.renderHeight };
    prep.jitterOffset = { sub.jitterOffsetX, sub.jitterOffsetY };
    prep.motionVectorScale = { sub.motionVectorScaleX, sub.motionVectorScaleY };
    prep.frameTimeDelta = std::clamp(sub.frameTimeDeltaMs, 0.1f, 1000.0f);
    prep.reset = resetNow;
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
        // Fallback to legacy Prepare + PrepareCameraInfo for older FSR 3.1.x providers
        #pragma warning(push)
        #pragma warning(disable: 4996)
        ffxDispatchDescFrameGenerationPrepare prepV1{};
        prepV1.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
        prepV1.frameID = targetFgFrameId;
        prepV1.flags = 0;
        prepV1.commandList = cmdList;
        prepV1.renderSize = { sub.renderWidth, sub.renderHeight };
        prepV1.jitterOffset = { sub.jitterOffsetX, sub.jitterOffsetY };
        prepV1.motionVectorScale = { sub.motionVectorScaleX, sub.motionVectorScaleY };
        prepV1.frameTimeDelta = std::clamp(sub.frameTimeDeltaMs, 0.1f, 1000.0f);
        prepV1.unused_reset = resetNow;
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
        LogInfo("FsrFrameGen::RecordPrepareFrame: fallback PrepareV1+CameraInfo returned rc=%u", rc);
    }

    if (rc != FFX_API_RETURN_OK)
    {
        LogWarn("FsrFrameGen::RecordPrepareFrame: dispatch returned rc=%u (frameID=%llu)",
            rc, static_cast<unsigned long long>(targetFgFrameId));
        return false;
    }

    return true;
}

void FsrFrameGenEngine::EndPrepareFrame(uint64_t unityFrameId, uint64_t targetFgFrameId, bool succeeded)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return;
    if (succeeded && targetFgFrameId > 0)
    {
        preparedFgFrameId_ = targetFgFrameId;
        lastPreparedUnityFrameId_ = unityFrameId;
        prepareCount_.fetch_add(1, std::memory_order_relaxed);
    }
}

void FsrFrameGenEngine::SubmitHudLessColor(
    ID3D11DeviceContext* d3d11Ctx,
    ID3D11On12Device* d3d11On12,
    uint64_t frameId,
    ID3D11Texture2D* hudLessTex,
    uint32_t width,
    uint32_t height)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return;
    if (!device_ || !queue_ || !d3d11Ctx || !d3d11On12 || !hudLessTex || width == 0 || height == 0 || !EnsureCommandObjects())
        return;

    ComPtr<ID3D11On12Device2> dev2;
    if (FAILED(d3d11On12->QueryInterface(IID_PPV_ARGS(&dev2))) || !dev2)
        return;

    // Flush BEFORE unwrap (submit Unity's Blit into hudLessTex), unwrap, then Flush AFTER unwrap (submit D3D11On12 -> COMMON barrier)
    d3d11Ctx->Flush();
    ComPtr<ID3D12Resource> srcRes;
    if (FAILED(dev2->UnwrapUnderlyingResource(hudLessTex, queue_, IID_PPV_ARGS(&srcRes))) || !srcRes)
        return;

    d3d11Ctx->Flush();

    // Guarantee hudLessTex is ALWAYS returned to D3D11On12 even on early failure
    bool returned = false;
    auto returnResource = [&](ID3D12Fence* fence, uint64_t val) {
        if (returned)
            return;
        returned = true;
        if (fence && val > 0)
        {
            ID3D12Fence* fences[1] = { fence };
            UINT64 values[1] = { val };
            dev2->ReturnUnderlyingResource(hudLessTex, 1, values, fences);
        }
        else
        {
            dev2->ReturnUnderlyingResource(hudLessTex, 0, nullptr, nullptr);
        }
    };

    D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
    const uint32_t copyW = std::min<uint32_t>(width, static_cast<uint32_t>(srcDesc.Width));
    const uint32_t copyH = std::min<uint32_t>(height, srcDesc.Height);
    if (copyW == 0 || copyH == 0)
    {
        returnResource(nullptr, 0);
        return;
    }

    const DXGI_FORMAT concreteFormat = ResolveConcreteDxgiFormatForCopy(srcDesc.Format);
    if (!loggedFirstHudLessDesc_)
    {
        loggedFirstHudLessDesc_ = true;
        LogInfo("  Unwrapped hudLess: %llux%u arr=%u mips=%u fmt=%u -> concreteFmt=%u flags=0x%X (req=%ux%u)",
            static_cast<unsigned long long>(srcDesc.Width), srcDesc.Height,
            srcDesc.DepthOrArraySize, srcDesc.MipLevels,
            static_cast<unsigned>(srcDesc.Format), static_cast<unsigned>(concreteFormat),
            static_cast<unsigned>(srcDesc.Flags), width, height);
    }
    if (!hudLessCopies_[0] || hudLessCopyW_ != copyW || hudLessCopyH_ != copyH || hudLessCopyFormat_ != concreteFormat)
    {
        if (!WaitForGpuIdle()) { returnResource(nullptr, 0); return; }
        if (fgSwapChainContext_ && ffx_ && ffx_->dispatch)
        {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
            waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            if (!CheckGpu(ffx_->dispatch(&fgSwapChainContext_, &waitDesc.header) == FFX_API_RETURN_OK, __FUNCTION__)) { returnResource(nullptr, 0); return; }
        }
        for (uint32_t i = 0; i < kFgRingSize; ++i)
            hudLessCopies_[i].Reset();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dstDesc{};
        dstDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dstDesc.Width = copyW;
        dstDesc.Height = copyH;
        dstDesc.DepthOrArraySize = 1;
        dstDesc.MipLevels = 1;
        dstDesc.Format = concreteFormat;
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
                returnResource(nullptr, 0);
                return;
            }
        }
        hudLessCopyW_ = copyW;
        hudLessCopyH_ = copyH;
        hudLessCopyFormat_ = concreteFormat;
        hudLessWriteSlot_ = 0;
        hudLessLatestSlot_ = 0;
    }

    const uint32_t copySlot = hudLessWriteSlot_;
    hudLessWriteSlot_ = (hudLessWriteSlot_ + 1) % kFgRingSize;
    ID3D12Resource* dstHudLess = hudLessCopies_[copySlot].Get();

    const uint32_t cmdSlot = ringSlot_;
    ringSlot_ = (ringSlot_ + 1) % kFgRingSize;
    if (!CheckGpu(FenceReached(fence_.Get(), fenceEvent_, slotFenceValues_[cmdSlot]) &&
        SUCCEEDED(cmdAllocators_[cmdSlot]->Reset()) &&
        SUCCEEDED(cmdList_->Reset(cmdAllocators_[cmdSlot].Get(), nullptr)), __FUNCTION__))
        { returnResource(nullptr, 0); return; }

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

    // Copy subresource 0 region so typeless / Tex2DArray / oversized backing sources never violate CopyResource rules
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = dstHudLess;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = srcRes.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    D3D12_BOX srcBox{ 0, 0, 0, copyW, copyH, 1 };
    cmdList_->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &srcBox);

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cmdList_->ResourceBarrier(2, barriers);

    if (!CheckGpu(SUCCEEDED(cmdList_->Close()), __FUNCTION__))
    {
        returnResource(nullptr, 0);
        return;
    }
    ID3D12CommandList* lists[] = { cmdList_.Get() };
    queue_->ExecuteCommandLists(1, lists);

    const uint64_t signalVal = ++fenceValue_;
    HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
    slotFenceValues_[cmdSlot] = SUCCEEDED(sigHr) ? signalVal : UINT64_MAX;
    // Never tell D3D11 to wait on a signal the queue rejected.
    if (FAILED(sigHr)) WaitForGpuIdle();
    returnResource(SUCCEEDED(sigHr) ? fence_.Get() : nullptr, signalVal);
    if (!CheckGpu(SUCCEEDED(sigHr) && (!SomniumRuntime::Instance().IsSyncGpuForced() ||
        FenceReached(fence_.Get(), fenceEvent_, signalVal)), __FUNCTION__))
        return;

    hudLessLatestSlot_ = copySlot;
    lastHudLessUnityFrameId_ = frameId;
    hasValidHudLessCopy_ = true;
}

bool FsrFrameGenEngine::SubmitHudLessColorFromD3D12(
    uint64_t frameId,
    ID3D12Resource* srcRes,
    uint32_t width,
    uint32_t height)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return false;
    if (!device_ || !queue_ || !srcRes || width == 0 || height == 0 || !EnsureCommandObjects())
        return false;

    D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
    const uint32_t copyW = std::min<uint32_t>(width, static_cast<uint32_t>(srcDesc.Width));
    const uint32_t copyH = std::min<uint32_t>(height, srcDesc.Height);
    if (copyW == 0 || copyH == 0)
        return false;

    const DXGI_FORMAT concreteFormat = ResolveConcreteDxgiFormatForCopy(srcDesc.Format);
    if (!loggedFirstHudLessDesc_)
    {
        loggedFirstHudLessDesc_ = true;
        LogInfo("  Sidecar hudLess: %llux%u arr=%u mips=%u fmt=%u -> concreteFmt=%u flags=0x%X (req=%ux%u)",
            static_cast<unsigned long long>(srcDesc.Width), srcDesc.Height,
            srcDesc.DepthOrArraySize, srcDesc.MipLevels,
            static_cast<unsigned>(srcDesc.Format), static_cast<unsigned>(concreteFormat),
            static_cast<unsigned>(srcDesc.Flags), width, height);
    }

    if (!hudLessCopies_[0] || hudLessCopyW_ != copyW || hudLessCopyH_ != copyH || hudLessCopyFormat_ != concreteFormat)
    {
        if (!WaitForGpuIdle()) return false;
        if (fgSwapChainContext_ && ffx_ && ffx_->dispatch)
        {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
            waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            if (!CheckGpu(ffx_->dispatch(&fgSwapChainContext_, &waitDesc.header) == FFX_API_RETURN_OK, __FUNCTION__)) return false;
        }
        for (uint32_t i = 0; i < kFgRingSize; ++i)
            hudLessCopies_[i].Reset();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dstDesc{};
        dstDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dstDesc.Width = copyW;
        dstDesc.Height = copyH;
        dstDesc.DepthOrArraySize = 1;
        dstDesc.MipLevels = 1;
        dstDesc.Format = concreteFormat;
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
                return false;
            }
        }
        hudLessCopyW_ = copyW;
        hudLessCopyH_ = copyH;
        hudLessCopyFormat_ = concreteFormat;
        hudLessWriteSlot_ = 0;
        hudLessLatestSlot_ = 0;
    }

    const uint32_t copySlot = hudLessWriteSlot_;
    hudLessWriteSlot_ = (hudLessWriteSlot_ + 1) % kFgRingSize;
    ID3D12Resource* dstHudLess = hudLessCopies_[copySlot].Get();

    const uint32_t cmdSlot = ringSlot_;
    ringSlot_ = (ringSlot_ + 1) % kFgRingSize;
    if (!CheckGpu(FenceReached(fence_.Get(), fenceEvent_, slotFenceValues_[cmdSlot]) &&
        SUCCEEDED(cmdAllocators_[cmdSlot]->Reset()) &&
        SUCCEEDED(cmdList_->Reset(cmdAllocators_[cmdSlot].Get(), nullptr)), __FUNCTION__))
        return false;

    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = srcRes;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = dstHudLess;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList_->ResourceBarrier(2, barriers);

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = dstHudLess;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = srcRes;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    D3D12_BOX srcBox{ 0, 0, 0, copyW, copyH, 1 };
    cmdList_->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &srcBox);

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cmdList_->ResourceBarrier(2, barriers);

    if (!CheckGpu(SUCCEEDED(cmdList_->Close()), __FUNCTION__)) return false;
    ID3D12CommandList* lists[] = { cmdList_.Get() };
    queue_->ExecuteCommandLists(1, lists);

    const uint64_t signalVal = ++fenceValue_;
    HRESULT sigHr = queue_->Signal(fence_.Get(), signalVal);
    slotFenceValues_[cmdSlot] = SUCCEEDED(sigHr) ? signalVal : UINT64_MAX;
    if (!CheckGpu(SUCCEEDED(sigHr) && (!SomniumRuntime::Instance().IsSyncGpuForced() ||
        FenceReached(fence_.Get(), fenceEvent_, signalVal)), __FUNCTION__))
        return false;

    hudLessLatestSlot_ = copySlot;
    lastHudLessUnityFrameId_ = frameId;
    hasValidHudLessCopy_ = true;
    return true;
}

bool FsrFrameGenEngine::RegisterExternalHudLessResource(
    uint64_t frameId,
    ID3D12Resource* res12,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT concreteFormat)
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return false;
    if (!res12 || width == 0 || height == 0)
        return false;

    if (!loggedFirstHudLessDesc_)
    {
        loggedFirstHudLessDesc_ = true;
        D3D12_RESOURCE_DESC srcDesc = res12->GetDesc();
        LogInfo("  Sidecar zero-copy hudLess: %llux%u arr=%u mips=%u fmt=%u -> concreteFmt=%u (req=%ux%u)",
            static_cast<unsigned long long>(srcDesc.Width), srcDesc.Height,
            srcDesc.DepthOrArraySize, srcDesc.MipLevels,
            static_cast<unsigned>(srcDesc.Format), static_cast<unsigned>(concreteFormat),
            width, height);
    }

    externalHudLessRes_ = res12;
    externalHudLessW_ = width;
    externalHudLessH_ = height;
    externalHudLessFormat_ = concreteFormat;
    lastHudLessUnityFrameId_ = frameId;
    hasValidHudLessCopy_ = true;
    return true;
}

bool FsrFrameGenEngine::ClearExternalHudLessResource()
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock) return false;
    if (!externalHudLessRes_)
        return true;

    if (!WaitForGpuIdle()) return false;
    if (fgSwapChainContext_ && ffx_ && ffx_->dispatch)
    {
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
        waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
        if (!CheckGpu(ffx_->dispatch(&fgSwapChainContext_, &waitDesc.header) == FFX_API_RETURN_OK, __FUNCTION__)) return false;
    }
    externalHudLessRes_ = nullptr;
    externalHudLessW_ = 0;
    externalHudLessH_ = 0;
    externalHudLessFormat_ = DXGI_FORMAT_UNKNOWN;
    hasValidHudLessCopy_ = (hudLessCopies_[hudLessLatestSlot_] != nullptr);
    return true;
}

namespace {
D3D12_RESOURCE_STATES FfxStateToD3D12State(uint32_t ffxState)
{
    switch (ffxState)
    {
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS:
        return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case FFX_API_RESOURCE_STATE_COMPUTE_READ:
        return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_READ:
        return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ:
        return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_COPY_SRC:
        return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case FFX_API_RESOURCE_STATE_COPY_DEST:
        return D3D12_RESOURCE_STATE_COPY_DEST;
    case FFX_API_RESOURCE_STATE_GENERIC_READ:
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    case FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT:
        return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    case FFX_API_RESOURCE_STATE_PRESENT:
        return D3D12_RESOURCE_STATE_PRESENT;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET:
        return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT:
        return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case FFX_API_RESOURCE_STATE_COMMON:
    default:
        return D3D12_RESOURCE_STATE_COMMON;
    }
}
} // namespace

ffxReturnCode_t FsrFrameGenEngine::PresentCallback(ffxCallbackDescFrameGenerationPresent* params, void* userCtx)
{
    auto* self = static_cast<FsrFrameGenEngine*>(userCtx);
    if (!self || !params)
        return FFX_API_RETURN_OK;

    if (self->antiLag2_)
    {
        self->antiLag2_->SetFrameGenFrameType(params->isGeneratedFrame);
    }

    auto* cmdList = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
    auto* srcRes = static_cast<ID3D12Resource*>(params->currentBackBuffer.resource);
    auto* dstRes = static_cast<ID3D12Resource*>(params->outputSwapChainBuffer.resource);
    if (cmdList && srcRes && dstRes && srcRes != dstRes)
    {
        const D3D12_RESOURCE_STATES srcOrig = FfxStateToD3D12State(params->currentBackBuffer.state);
        const D3D12_RESOURCE_STATES dstOrig = FfxStateToD3D12State(params->outputSwapChainBuffer.state);

        D3D12_RESOURCE_BARRIER pre[2]{};
        UINT preCount = 0;
        if (srcOrig != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[preCount].Transition.pResource = srcRes;
            pre[preCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre[preCount].Transition.StateBefore = srcOrig;
            pre[preCount].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ++preCount;
        }
        if (dstOrig != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[preCount].Transition.pResource = dstRes;
            pre[preCount].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre[preCount].Transition.StateBefore = dstOrig;
            pre[preCount].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            ++preCount;
        }
        if (preCount > 0)
            cmdList->ResourceBarrier(preCount, pre);

        cmdList->CopyResource(dstRes, srcRes);

        if (preCount > 0)
        {
            D3D12_RESOURCE_BARRIER post[2]{};
            for (UINT i = 0; i < preCount; ++i)
            {
                post[i] = pre[i];
                std::swap(post[i].Transition.StateBefore, post[i].Transition.StateAfter);
            }
            cmdList->ResourceBarrier(preCount, post);
        }
    }
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t FsrFrameGenEngine::FrameGenDispatchCallback(ffxDispatchDescFrameGeneration* params, void* userCtx)
{
    auto* self = static_cast<FsrFrameGenEngine*>(userCtx);
    if (!self || !params || !self->ffx_ || !self->ffx_->dispatch || !self->fgContext_)
        return FFX_API_RETURN_ERROR;

    params->reset = self->pendingReset_.exchange(false, std::memory_order_acq_rel);
    params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    params->minMaxLuminance[0] = 0.0f;
    params->minMaxLuminance[1] = 1000.0f;

    ffxReturnCode_t rc = self->ffx_->dispatch(&self->fgContext_, &params->header);
    if (rc == FFX_API_RETURN_OK)
    {
        self->interpolatedPresentCount_.fetch_add(params->numGeneratedFrames, std::memory_order_relaxed);
    }
    else
    {
        LogWarn("FsrFrameGen::FrameGenDispatchCallback: dispatch returned rc=%u", rc);
    }
    return rc;
}

// At high frame rates, the default early wakeup can cause unevenly spaced
// presents on Radeon. Retain a variance correction or a small positive margin
// so pacing can still accelerate as the scene gets lighter.
// Use the SDK defaults during warmup, at lower rates and when FG is bypassed.
void FsrFrameGenEngine::UpdateFramePacing(bool generating)
{
    if (!radeonPacing_ || !fgSwapChainContext_ || !ffx_ || !ffx_->configure) return;
    const bool wasRecovering = pacingWindow_.Recovering();
    auto mode = pacingWindow_.Observe(generating, frameRequestedAsync_, frameDeltaMs_);
    if (mode == activePacing_) return;

    static FfxApiSwapchainFramePacingTuning defaults{0.1f, 0.1f, false, 2, false};
    // Keep a small margin during recovery. A larger one recovers the
    // average faster but makes the interval between presents less even.
    static FfxApiSwapchainFramePacingTuning serial{0.003f, 0.012f, false, 2, false};
    static FfxApiSwapchainFramePacingTuning steadySerial{0.0f, 0.002f, false, 2, false};
    static FfxApiSwapchainFramePacingTuning async{0.007f, 0.0f, false, 2, false};
    ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 tuning{};
    tuning.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
    tuning.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
    switch (mode)
    {
    case FramePacing::Default:      tuning.ptr = &defaults; break;
    case FramePacing::Serial:       tuning.ptr = &serial; break;
    case FramePacing::SteadySerial: tuning.ptr = &steadySerial; break;
    case FramePacing::Async:        tuning.ptr = &async; break;
    }
    const auto rc = ffx_->configure(&fgSwapChainContext_, &tuning.header);
    if (rc != FFX_API_RETURN_OK)
    {
        LogWarn("Optional Radeon frame pacing unavailable (rc=%u).", rc);
        radeonPacing_ = false;
        return;
    }
    // LogInfo flushes synchronously. Keep transient hitch recovery off the
    // presentation path's disk I/O; configuration errors are still reported.
    if (!wasRecovering && !pacingWindow_.Recovering() &&
        (mode == FramePacing::Default || mode == FramePacing::Async ||
         activePacing_ == FramePacing::Default || activePacing_ == FramePacing::Async))
        LogInfo("Radeon frame pacing: %s.", mode == FramePacing::Default ? "default" :
            (mode == FramePacing::Async ? "high FPS async" : "high FPS serial"));
    activePacing_ = mode;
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
        activeGenerating_.store(false, std::memory_order_release);
        return;
    }

    // Track swapchain geometry for context creation
    fgSwapChainRaw_ = swapChain;
    if (displayW_ == 0 || displayH_ == 0 || backBufferFormat_ == DXGI_FORMAT_UNKNOWN)
    {
        displayW_ = displayW;
        displayH_ = displayH;
        backBufferFormat_ = backBufferFormat;
    }

    // Advance monotonic FG frame ID by exactly 1
    ++fgFrameId_;

    // Enable FG ONLY when PrepareV2 actually succeeded for THIS exact fgFrameId_!
    // Never feed a missing/stale frameID into FG interpolation (prevents corrupted optical flow / black blocks).
    const bool preparedForThisFrame = (preparedFgFrameId_ == fgFrameId_);
    const bool enableNow =
        SomniumRuntime::Instance().RenderError() == 0 &&
        userEnabled_ &&
        frameRequestedFg_ &&
        fgContext_ != nullptr &&
        preparedForThisFrame;

    UpdateFramePacing(enableNow);
    const bool prevEnabled = wasEnabledLastPresent_;
    if (!enableNow && prevEnabled)
    {
        pendingReset_.store(true, std::memory_order_release);
    }
    wasEnabledLastPresent_ = enableNow;

    if (!fgContext_)
    {
        activeGenerating_.store(false, std::memory_order_release);
        return;
    }

    uint32_t dispatchFlags = 0;
    const auto debugFlags = userDebugFlags_.load();
    if (debugFlags & SOMNIUM_FRAME_FG_DEBUG_TEAR_LINES)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES;
    if (debugFlags & SOMNIUM_FRAME_FG_DEBUG_RESET_INDICATOR)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS;
    if (debugFlags & SOMNIUM_FRAME_FG_DEBUG_PACING)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES;
    if (debugFlags & SOMNIUM_FRAME_FG_DEBUG_VIEW)
        dispatchFlags |= FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;

    FfxApiResource hudLessFfx{};
    ID3D12Resource* latestHudLess = externalHudLessRes_ ? externalHudLessRes_ : hudLessCopies_[hudLessLatestSlot_].Get();
    const uint32_t hlW = externalHudLessRes_ ? externalHudLessW_ : hudLessCopyW_;
    const uint32_t hlH = externalHudLessRes_ ? externalHudLessH_ : hudLessCopyH_;
    const DXGI_FORMAT hlFmt = externalHudLessRes_ ? externalHudLessFormat_ : hudLessCopyFormat_;
    const uint32_t resolvedHudLessFmt = ResolveFfxFormatForColor(hlFmt);
    const uint32_t resolvedBbFmt = ResolveFfxFormatForColor(backBufferFormat);
    const bool hudLessFormatCompatible =
        hasValidHudLessCopy_ &&
        latestHudLess != nullptr &&
        hlW == displayW &&
        hlH == displayH &&
        (resolvedHudLessFmt == resolvedBbFmt || (hudLessFfxFormat_ != 0 && resolvedHudLessFmt == hudLessFfxFormat_));

    if (enableNow && frameRequestedHudLess_ && SomniumRuntime::Instance().IsHudLessEnabled() && hudLessFormatCompatible)
    {
        hudLessFfx = MakeColorFfxResource(latestHudLess, FFX_API_RESOURCE_STATE_COMMON);
    }

    const bool usePresentCallback = enableNow && antiLag2_ && antiLag2_->IsActive();

    const bool allowAsyncNow = enableNow && frameRequestedAsync_ && ((fgCreateFlags_ & FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) != 0);

    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = swapChain;
    cfg.presentCallback = usePresentCallback ? &PresentCallback : nullptr;
    cfg.presentCallbackUserContext = usePresentCallback ? this : nullptr;
    cfg.frameGenerationCallback = &FrameGenDispatchCallback;
    cfg.frameGenerationCallbackUserContext = this;
    cfg.frameGenerationEnabled = enableNow;
    cfg.allowAsyncWorkloads = allowAsyncNow;
    cfg.HUDLessColor = hudLessFfx;
    cfg.flags = dispatchFlags;
    cfg.onlyPresentGenerated = false;
    cfg.generationRect = { 0, 0, static_cast<int32_t>(displayW), static_cast<int32_t>(displayH) };
    cfg.frameID = fgFrameId_;

    ffxReturnCode_t rc = ffx_->configure(&fgContext_, &cfg.header);
    if ((enableNow && activeConfigureLogCount_ < 5) || (enableNow != prevEnabled) || rc != FFX_API_RETURN_OK)
    {
        if (enableNow && activeConfigureLogCount_ < 5)
            ++activeConfigureLogCount_;
        LogInfo("FsrFrameGen::ConfigureForPresent: frameId=%llu enable=%d hudLess=%d rc=%u",
            static_cast<unsigned long long>(fgFrameId_), enableNow ? 1 : 0, hudLessFfx.resource ? 1 : 0, rc);
    }
    const bool activeNow = enableNow && rc == FFX_API_RETURN_OK;
    activeGenerating_.store(activeNow, std::memory_order_release);

}

} // namespace somnium
