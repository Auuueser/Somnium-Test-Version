#include "somnium_internal.h"

#include <atomic>

namespace somnium {

namespace {

class SomniumSwapChainProxy final : public IDXGISwapChain4
{
public:
    SomniumSwapChainProxy(
        SomniumRuntime* runtime,
        ComPtr<IDXGISwapChain4> inner,
        const DXGI_SWAP_CHAIN_DESC1& desc,
        bool allowTearing)
        : runtime_(runtime)
        , inner_(std::move(inner))
        , desc_(desc)
        , allowTearing_(allowTearing)
    {
        InitCopyObjects();
        CreateBridgedBackBuffer(desc_.Width, desc_.Height, desc_.Format);
        runtime_->NotifySwapChainMetrics(desc_.Width, desc_.Height, desc_.Format, desc_.BufferCount, allowTearing_);
    }

    ~SomniumSwapChainProxy()
    {
        ReleaseBridgedBackBuffer();
        WaitCopyGpu();
        if (fenceEvent_)
            CloseHandle(fenceEvent_);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject)
            return E_POINTER;
        *ppvObject = nullptr;

        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain) ||
            riid == __uuidof(IDXGISwapChain1) ||
            riid == __uuidof(IDXGISwapChain2) ||
            riid == __uuidof(IDXGISwapChain3) ||
            riid == __uuidof(IDXGISwapChain4))
        {
            *ppvObject = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }
        return inner_->QueryInterface(riid, ppvObject);
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0)
            delete this;
        return c;
    }

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override
    {
        return inner_->SetPrivateData(Name, DataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override
    {
        return inner_->SetPrivateDataInterface(Name, pUnknown);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override
    {
        return inner_->GetPrivateData(Name, pDataSize, pData);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override
    {
        return inner_->GetParent(riid, ppParent);
    }

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override
    {
        if (runtime_ && runtime_->GetRealD3D11Device())
            return runtime_->GetRealD3D11Device()->QueryInterface(riid, ppDevice);
        return inner_->GetDevice(riid, ppDevice);
    }

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override
    {
        return PresentInternal(SyncInterval, Flags, nullptr);
    }

    HRESULT STDMETHODCALLTYPE GetBuffer(UINT /*Buffer*/, REFIID riid, void** ppSurface) override
    {
        if (!ppSurface)
            return E_POINTER;
        *ppSurface = nullptr;

        std::lock_guard<std::mutex> lock(mutex_);
        if (!unityBackBufferD3D11_)
        {
            if (!CreateBridgedBackBuffer(desc_.Width, desc_.Height, desc_.Format))
                return E_FAIL;
        }
        return unityBackBufferD3D11_->QueryInterface(riid, ppSurface);
    }

    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (runtime_)
            runtime_->FrameGen().OnBeforeResize();
        return inner_->SetFullscreenState(Fullscreen, pTarget);
    }

    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override
    {
        return inner_->GetFullscreenState(pFullscreen, ppTarget);
    }

    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override
    {
        return inner_->GetDesc(pDesc);
    }

    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (runtime_)
            runtime_->FrameGen().OnBeforeResize();

        ReleaseBridgedBackBuffer();
        WaitCopyGpu();

        UINT actualCount = BufferCount ? std::max(BufferCount, 3u) : desc_.BufferCount;
        UINT actualFlags = SwapChainFlags;
        if (allowTearing_)
            actualFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        HRESULT hr = inner_->ResizeBuffers(actualCount, Width, Height, NewFormat, actualFlags);
        if (FAILED(hr))
        {
            hr = inner_->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
        }

        if (SUCCEEDED(hr))
        {
            inner_->GetDesc1(&desc_);
            CreateBridgedBackBuffer(desc_.Width, desc_.Height, desc_.Format);
            if (runtime_)
                runtime_->NotifySwapChainMetrics(desc_.Width, desc_.Height, desc_.Format, desc_.BufferCount, allowTearing_);
            LogInfo("SwapChain resized to %ux%u (fmt=%u, buffers=%u).",
                desc_.Width, desc_.Height, static_cast<unsigned>(desc_.Format), desc_.BufferCount);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override
    {
        return inner_->ResizeTarget(pNewTargetParameters);
    }

    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override
    {
        return inner_->GetContainingOutput(ppOutput);
    }

    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override
    {
        return inner_->GetFrameStatistics(pStats);
    }

    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override
    {
        return inner_->GetLastPresentCount(pLastPresentCount);
    }

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override
    {
        return inner_->GetDesc1(pDesc);
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override
    {
        return inner_->GetFullscreenDesc(pDesc);
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override
    {
        return inner_->GetHwnd(pHwnd);
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override
    {
        return inner_->GetCoreWindow(refiid, ppUnk);
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters) override
    {
        return PresentInternal(SyncInterval, PresentFlags, pPresentParameters);
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return inner_->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override
    {
        return inner_->GetRestrictToOutput(ppRestrictToOutput);
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override
    {
        return inner_->SetBackgroundColor(pColor);
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override
    {
        return inner_->GetBackgroundColor(pColor);
    }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override { return inner_->SetRotation(Rotation); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override { return inner_->GetRotation(pRotation); }

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override { return inner_->SetSourceSize(Width, Height); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override { return inner_->GetSourceSize(pWidth, pHeight); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override { return inner_->SetMaximumFrameLatency(MaxLatency); }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override { return inner_->GetMaximumFrameLatency(pMaxLatency); }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return inner_->GetFrameLatencyWaitableObject(); }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override { return inner_->SetMatrixTransform(pMatrix); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override { return inner_->GetMatrixTransform(pMatrix); }

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return 0; } // Unity always renders to our persistent wrapped buffer 0
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport) override
    {
        return inner_->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override { return inner_->SetColorSpace1(ColorSpace); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(
        UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
        UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue) override
    {
        (void)pCreationNodeMask;
        (void)ppPresentQueue;
        return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
    }

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override
    {
        return inner_->SetHDRMetaData(Type, Size, pMetaData);
    }

private:
    void InitCopyObjects()
    {
        ID3D12Device* dev = runtime_ ? runtime_->GetD3D12Device() : nullptr;
        if (!dev)
            return;
        for (uint32_t i = 0; i < kCopyRingSize; ++i)
        {
            dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocs_[i]));
            copyFenceVals_[i] = 0;
        }
        if (cmdAllocs_[0])
        {
            dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocs_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_));
            if (cmdList_)
                cmdList_->Close();
        }
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void WaitCopyGpu()
    {
        ID3D12CommandQueue* queue = runtime_ ? runtime_->GetD3D12Queue() : nullptr;
        if (!queue || !fence_ || !fenceEvent_)
            return;
        const uint64_t val = ++fenceValue_;
        if (SUCCEEDED(queue->Signal(fence_.Get(), val)))
        {
            if (fence_->GetCompletedValue() < val)
            {
                fence_->SetEventOnCompletion(val, fenceEvent_);
                WaitForSingleObject(fenceEvent_, 2000);
            }
        }
    }

    bool CreateBridgedBackBuffer(uint32_t width, uint32_t height, DXGI_FORMAT format)
    {
        ID3D12Device* dev12 = runtime_ ? runtime_->GetD3D12Device() : nullptr;
        ID3D11On12Device* dev11On12 = runtime_ ? runtime_->GetD3D11On12Device() : nullptr;
        if (!dev12 || !dev11On12 || width == 0 || height == 0)
            return false;

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC resDesc{};
        resDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        resDesc.Width = width;
        resDesc.Height = height;
        resDesc.DepthOrArraySize = 1;
        resDesc.MipLevels = 1;
        resDesc.Format = format;
        resDesc.SampleDesc = { 1, 0 };
        resDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        resDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE clearVal{};
        clearVal.Format = format;
        clearVal.Color[0] = 0.0f;
        clearVal.Color[1] = 0.0f;
        clearVal.Color[2] = 0.0f;
        clearVal.Color[3] = 1.0f;

        HRESULT hr = dev12->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &resDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            &clearVal,
            IID_PPV_ARGS(&unityBackBufferD3D12_));
        if (FAILED(hr))
        {
            LogError("SwapChainProxy: CreateCommittedResource failed (%ux%u fmt=%u) hr=0x%08X",
                width, height, static_cast<unsigned>(format), static_cast<unsigned>(hr));
            return false;
        }

        D3D11_RESOURCE_FLAGS d11Flags{};
        d11Flags.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        hr = dev11On12->CreateWrappedResource(
            unityBackBufferD3D12_.Get(),
            &d11Flags,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            IID_PPV_ARGS(&unityBackBufferD3D11_));
        if (FAILED(hr))
        {
            LogError("SwapChainProxy: CreateWrappedResource failed hr=0x%08X", static_cast<unsigned>(hr));
            unityBackBufferD3D12_.Reset();
            return false;
        }

        // Leave acquired for Unity D3D11 to render immediately
        ID3D11Resource* res = unityBackBufferD3D11_.Get();
        dev11On12->AcquireWrappedResources(&res, 1);
        isWrappedAcquired_ = true;
        return true;
    }

    void ReleaseBridgedBackBuffer()
    {
        ID3D11On12Device* dev11On12 = runtime_ ? runtime_->GetD3D11On12Device() : nullptr;
        ID3D11DeviceContext* ctx11 = runtime_ ? runtime_->GetRealD3D11Context() : nullptr;
        if (dev11On12 && unityBackBufferD3D11_ && isWrappedAcquired_)
        {
            ID3D11Resource* res = unityBackBufferD3D11_.Get();
            dev11On12->ReleaseWrappedResources(&res, 1);
            isWrappedAcquired_ = false;
            if (ctx11)
                ctx11->Flush();
        }
        unityBackBufferD3D11_.Reset();
        unityBackBufferD3D12_.Reset();
    }

    HRESULT PresentInternal(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* presentParams)
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if ((flags & DXGI_PRESENT_TEST) != 0)
        {
            return inner_->Present(syncInterval, flags);
        }

        ID3D11DeviceContext* ctx11 = runtime_->GetRealD3D11Context();
        ID3D11On12Device* dev11On12 = runtime_->GetD3D11On12Device();
        ID3D12CommandQueue* queue = runtime_->GetD3D12Queue();

        if (ctx11 && dev11On12 && queue && unityBackBufferD3D11_ && unityBackBufferD3D12_ && cmdAllocs_[0] && cmdList_)
        {
            // Release Unity's wrapped backbuffer -> transitions unityBackBufferD3D12_ to COPY_SOURCE
            if (isWrappedAcquired_)
            {
                ID3D11Resource* res = unityBackBufferD3D11_.Get();
                dev11On12->ReleaseWrappedResources(&res, 1);
                isWrappedAcquired_ = false;
            }
            ctx11->Flush();

            const uint32_t slot = copySlot_;
            copySlot_ = (copySlot_ + 1) % kCopyRingSize;
            if (copyFenceVals_[slot] > 0 && fence_ && fence_->GetCompletedValue() < copyFenceVals_[slot])
            {
                fence_->SetEventOnCompletion(copyFenceVals_[slot], fenceEvent_);
                WaitForSingleObject(fenceEvent_, 2000);
            }

            // Copy Unity's finished backbuffer (World + HUD) into the active DX12/FG SwapChain backbuffer
            UINT bbIdx = inner_->GetCurrentBackBufferIndex();
            ComPtr<ID3D12Resource> scBackBuffer;
            if (SUCCEEDED(inner_->GetBuffer(bbIdx, IID_PPV_ARGS(&scBackBuffer))) && scBackBuffer)
            {
                cmdAllocs_[slot]->Reset();
                cmdList_->Reset(cmdAllocs_[slot].Get(), nullptr);

                D3D12_RESOURCE_BARRIER preBarrier{};
                preBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                preBarrier.Transition.pResource = scBackBuffer.Get();
                preBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                preBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                preBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                cmdList_->ResourceBarrier(1, &preBarrier);

                cmdList_->CopyResource(scBackBuffer.Get(), unityBackBufferD3D12_.Get());

                // Transition swapchain backbuffer back to PRESENT, AND transition unityBackBufferD3D12_
                // from COPY_SOURCE back to RENDER_TARGET so D3D11On12 AcquireWrappedResources(InState=RENDER_TARGET)
                // receives the exact required state (prevents AMD DCC 8x8 tile corruption & DWM desktop artifacts!).
                D3D12_RESOURCE_BARRIER postBarriers[2]{};
                postBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                postBarriers[0].Transition.pResource = scBackBuffer.Get();
                postBarriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                postBarriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                postBarriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

                postBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                postBarriers[1].Transition.pResource = unityBackBufferD3D12_.Get();
                postBarriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                postBarriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                postBarriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                cmdList_->ResourceBarrier(2, postBarriers);

                cmdList_->Close();
                ID3D12CommandList* lists[] = { cmdList_.Get() };
                queue->ExecuteCommandLists(1, lists);
            }
            else
            {
                cmdAllocs_[slot]->Reset();
                cmdList_->Reset(cmdAllocs_[slot].Get(), nullptr);
                D3D12_RESOURCE_BARRIER restoreBarrier{};
                restoreBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                restoreBarrier.Transition.pResource = unityBackBufferD3D12_.Get();
                restoreBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                restoreBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                restoreBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                cmdList_->ResourceBarrier(1, &restoreBarrier);
                cmdList_->Close();
                ID3D12CommandList* lists[] = { cmdList_.Get() };
                queue->ExecuteCommandLists(1, lists);
            }

            const uint64_t sigVal = ++fenceValue_;
            if (fence_ && SUCCEEDED(queue->Signal(fence_.Get(), sigVal)))
                copyFenceVals_[slot] = sigVal;
        }

        // Configure FSR 3 Frame Generation for this Present
        runtime_->FrameGen().ConfigureForPresent(inner_.Get(), desc_.Width, desc_.Height, desc_.Format);

        // AMD Anti-Lag 2: mark end of real frame rendering right before Present
        runtime_->AntiLag2().MarkEndOfFrameRendering();

        UINT presentFlags = flags;
        if (allowTearing_ && syncInterval == 0)
        {
            BOOL isFullscreen = FALSE;
            inner_->GetFullscreenState(&isFullscreen, nullptr);
            if (!isFullscreen)
                presentFlags |= DXGI_PRESENT_ALLOW_TEARING;
        }

        HRESULT hr = presentParams
            ? inner_->Present1(syncInterval, presentFlags, presentParams)
            : inner_->Present(syncInterval, presentFlags);

        runtime_->RecordPresentFps();

        // Re-acquire wrapped backbuffer -> transitions unityBackBufferD3D12_ back to RENDER_TARGET
        if (dev11On12 && unityBackBufferD3D11_ && !isWrappedAcquired_)
        {
            ID3D11Resource* res = unityBackBufferD3D11_.Get();
            dev11On12->AcquireWrappedResources(&res, 1);
            isWrappedAcquired_ = true;
        }

        return hr;
    }

    std::atomic<ULONG> refCount_{ 1 };
    std::mutex mutex_;
    SomniumRuntime* runtime_ = nullptr;
    ComPtr<IDXGISwapChain4> inner_;
    DXGI_SWAP_CHAIN_DESC1 desc_{};
    bool allowTearing_ = false;

    ComPtr<ID3D12Resource> unityBackBufferD3D12_;
    ComPtr<ID3D11Texture2D> unityBackBufferD3D11_;
    bool isWrappedAcquired_ = false;

    static constexpr uint32_t kCopyRingSize = 3;
    ComPtr<ID3D12CommandAllocator> cmdAllocs_[kCopyRingSize];
    uint64_t copyFenceVals_[kCopyRingSize]{};
    uint32_t copySlot_ = 0;
    ComPtr<ID3D12GraphicsCommandList> cmdList_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceValue_ = 0;
};

} // namespace

HRESULT CreateSomniumSwapChainProxy(
    SomniumRuntime* runtime,
    ComPtr<IDXGISwapChain4> innerSwapChain,
    const DXGI_SWAP_CHAIN_DESC1& desc,
    bool allowTearing,
    IDXGISwapChain4** outProxy)
{
    if (!outProxy || !runtime || !innerSwapChain)
        return E_INVALIDARG;

    *outProxy = new SomniumSwapChainProxy(runtime, std::move(innerSwapChain), desc, allowTearing);
    return S_OK;
}

} // namespace somnium
