#include "somnium_internal.h"

#include <d3d11_4.h>
#include <algorithm>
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
        , isSidecarNativeDx11_(runtime && runtime->GetD3D11On12Device() == nullptr)
    {
        InitCopyObjects();
        if (!cmdList_ || !fence_ || !fenceEvent_ ||
            (isSidecarNativeDx11_ && (!ctx11_4_ || !readyFence_.Valid() || !doneFence_.Valid())))
            return;
        for (const auto& allocator : cmdAllocs_)
            if (!allocator) return;
        if (!CreateBridgedBackBuffer(desc_.Width, desc_.Height, desc_.Format))
            return;
        if (isSidecarNativeDx11_ && runtime_->FrameGen().IsSwapChainWrapped())
            InitRadeonDx11SwapChain();
        ready_ = true;
        runtime_->NotifySwapChainMetrics(desc_.Width, desc_.Height, desc_.Format, desc_.BufferCount, allowTearing_);
        LogInfo("SomniumSwapChainProxy active (%s mode, %ux%u, fmt=%u, buffers=%u, allowTearing=%d).",
            isSidecarNativeDx11_ ? "Native DX11 + Sidecar DX12" : "D3D11On12",
            desc_.Width, desc_.Height, static_cast<unsigned>(desc_.Format),
            desc_.BufferCount, allowTearing_ ? 1 : 0);
    }

    bool IsReady() const { return ready_; }

    ~SomniumSwapChainProxy()
    {
        ReleaseBridgedBackBuffer();
        if (pendingDrain_) CloseHandle(pendingDrain_);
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
        ULONG c = runtime_->DropSwapChainReference(refCount_);
        // Keep in-flight buffers alive on a stalled device rather than freeing them.
        if (c == 0 && WaitCopyGpu())
        {
            auto* runtime = runtime_;
            // Detach callbacks while the underlying chain is still alive.
            if (!runtime->FrameGen().OnSwapChainRelease())
                return 0;
            delete this;
            runtime->ReleasePrimarySwapChain();
        }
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

        if (servicingWindow_) return DXGI_ERROR_WAS_STILL_DRAWING;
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
        if (servicingWindow_) return DXGI_ERROR_WAS_STILL_DRAWING;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!PrepareDisplayChange())
            return DXGI_ERROR_WAS_STILL_DRAWING;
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
        if (servicingWindow_) return DXGI_ERROR_WAS_STILL_DRAWING;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!PrepareDisplayChange())
            return DXGI_ERROR_WAS_STILL_DRAWING;

        ReleaseBridgedBackBuffer();

        UINT actualCount = BufferCount ? std::max(BufferCount, 3u) : desc_.BufferCount;
        UINT actualFlags = SwapChainFlags & ~(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        if (allowTearing_)
            actualFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        DXGI_FORMAT actualFormat = NewFormat;
        if (actualFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
            actualFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        else if (actualFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
            actualFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

        HRESULT hr = inner_->ResizeBuffers(actualCount, Width, Height, actualFormat, actualFlags);
        if (FAILED(hr))
        {
            hr = inner_->ResizeBuffers(BufferCount, Width, Height, actualFormat,
                SwapChainFlags & ~(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
        }

        if (SUCCEEDED(hr))
        {
            inner_->GetDesc1(&desc_);
            allowTearing_ = (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
            if (!CreateBridgedBackBuffer(desc_.Width, desc_.Height, desc_.Format))
            {
                runtime_->ReportRenderFailure(-5);
                return E_FAIL;
            }
            if (runtime_)
                runtime_->NotifySwapChainMetrics(desc_.Width, desc_.Height, desc_.Format, desc_.BufferCount, allowTearing_);
            LogInfo("SwapChain resized to %ux%u (fmt=%u, buffers=%u, tearing=%d).",
                desc_.Width, desc_.Height, static_cast<unsigned>(desc_.Format), desc_.BufferCount, allowTearing_ ? 1 : 0);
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
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return 0; }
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
    // In exclusive mode the SDK's last Present can synchronously message
    // Unity's window. Don't block that window thread inside the SDK drain.
    inline static thread_local bool servicingWindow_ = false;

    static DWORD WINAPI DrainFrameGeneration(void* context)
    {
        auto* self = static_cast<SomniumSwapChainProxy*>(context);
        const bool ok = self->runtime_->FrameGen().OnBeforeResize();
        if (!ok) self->runtime_->ReportRenderFailure(-6);
        self->Release(); // May be the last reference if the caller timed out.
        return ok ? 1 : 0;
    }

    // A slow driver may outlive a resize request. Keep the chain alive and
    // reject overlapping work until the worker has actually finished.
    bool FinishPendingDrain()
    {
        if (!pendingDrain_) return true;
        if (WaitForSingleObject(pendingDrain_, 0) != WAIT_OBJECT_0) return false;
        DWORD status = 0;
        bool ok = GetExitCodeThread(pendingDrain_, &status) && status == 1;
        CloseHandle(pendingDrain_);
        pendingDrain_ = nullptr;
        if (!ok) runtime_->ReportRenderFailure(-6);
        return ok;
    }

    bool PrepareDisplayChange()
    {
        if (!FinishPendingDrain() || !WaitCopyGpu()) return false;
        auto& fg = runtime_->FrameGen();
        HWND hwnd = nullptr;
        if (!fg.IsActivelyGenerating() || FAILED(inner_->GetHwnd(&hwnd)) || !hwnd ||
            GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
            return fg.OnBeforeResize();

        // The worker owns the proxy until the SDK finishes, including after
        // a timeout. Its final Release tears down the chain and frees the claim.
        AddRef();
        pendingDrain_ = CreateThread(nullptr, 0, DrainFrameGeneration, this, 0, nullptr);
        if (!pendingDrain_)
        {
            Release();
            return false;
        }
        servicingWindow_ = true;
        const auto start = GetTickCount64();
        constexpr DWORD timeoutMs = 4000;
        for (ULONGLONG elapsed = 0; elapsed < timeoutMs; elapsed = GetTickCount64() - start)
        {
            DWORD result = MsgWaitForMultipleObjectsEx(1, &pendingDrain_,
                timeoutMs - static_cast<DWORD>(elapsed), QS_SENDMESSAGE, 0);
            if (result != WAIT_OBJECT_0 + 1) break;
            // Service sent messages only. Leave queued input to Unity.
            MSG msg{};
            PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        servicingWindow_ = false;
        if (FinishPendingDrain()) return true;
        LogWarn("Frame generation still busy during a display change.");
        return false;
    }

    // With only a DX12 swap chain, the RX 7900 XTX renders Unity's DX11 work
    // considerably more slowly. Keeping a small composition chain on the actual
    // DX11 device restores throughput. It has no window or visual, is never
    // presented, and stays independent of the game's resize and frame counters.
    void InitRadeonDx11SwapChain()
    {
        ComPtr<IDXGIDevice> device;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        if (FAILED(dev11_5_.As(&device)) || FAILED(device->GetAdapter(&adapter)) ||
            FAILED(adapter->GetDesc(&desc)) || desc.VendorId != 0x1002)
            return;

        wchar_t disabled[2]{};
        if (GetEnvironmentVariableW(L"SOMNIUM_DISABLE_RADEON_DX11_CHAIN", disabled, 2) == 1 && disabled[0] == L'1')
            return;

        ComPtr<IDXGIFactory2> factory;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
            return;

        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = d.Height = 4;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        const HRESULT hr = factory->CreateSwapChainForComposition(
            dev11_5_.Get(), &d, nullptr, &radeonDx11Chain_);
        if (FAILED(hr))
            LogWarn("Optional Radeon DX11 composition chain unavailable (hr=0x%08X).", static_cast<unsigned>(hr));
        else
            LogInfo("Radeon DX11 composition chain ready (no presentation).");
    }

    void InitCopyObjects()
    {
        ID3D12Device* dev12 = runtime_ ? runtime_->GetD3D12Device() : nullptr;
        if (!dev12)
            return;

        for (uint32_t i = 0; i < kCopyRingSize; ++i)
        {
            dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocs_[i]));
            copyFenceVals_[i] = 0;
        }
        if (cmdAllocs_[0])
        {
            dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocs_[0].Get(), nullptr, IID_PPV_ARGS(&cmdList_));
            if (cmdList_ && FAILED(cmdList_->Close()))
                cmdList_.Reset();
        }
        dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        if (isSidecarNativeDx11_)
        {
            ID3D11Device* dev11 = runtime_->GetRealD3D11Device();
            ID3D11DeviceContext* ctx11 = runtime_->GetRealD3D11Context();
            if (dev11 && ctx11 &&
                SUCCEEDED(dev11->QueryInterface(IID_PPV_ARGS(&dev11_5_))) && dev11_5_ &&
                SUCCEEDED(ctx11->QueryInterface(IID_PPV_ARGS(&ctx11_4_))) && ctx11_4_)
            {
                if (!readyFence_.Create(dev12, dev11_5_.Get()) ||
                    !doneFence_.Create(dev12, dev11_5_.Get()))
                {
                    LogError("SwapChainProxy: failed to create shared backbuffer GPU fence for Native DX11 sidecar.");
                }
            }
        }
    }

    bool WaitCopyGpu()
    {
        auto* queue = runtime_ ? runtime_->GetD3D12Queue() : nullptr;
        return WaitForQueue(queue, fence_.Get(), fenceEvent_, fenceValue_, __FUNCTION__);
    }

    bool FinishCopy(ID3D12CommandQueue* queue, uint32_t slot)
    {
        const uint64_t value = ++fenceValue_;
        copyFenceVals_[slot] = UINT64_MAX;
        if (!CheckGpu(SUCCEEDED(queue->Signal(fence_.Get(), value)), __FUNCTION__))
            return false;
        copyFenceVals_[slot] = value;
        return !runtime_->IsSyncGpuForced() ||
            CheckGpu(FenceReached(fence_.Get(), fenceEvent_, value), __FUNCTION__);
    }

    bool CreateBridgedBackBuffer(uint32_t width, uint32_t height, DXGI_FORMAT format)
    {
        ID3D12Device* dev12 = runtime_ ? runtime_->GetD3D12Device() : nullptr;
        if (!dev12 || width == 0 || height == 0)
            return false;

        if (isSidecarNativeDx11_)
        {
            if (!dev11_5_)
                return false;

            // Persistent native D3D11 offscreen backbuffer returned by GetBuffer(0).
            // CRITICAL: Real DXGI SwapChain backbuffers allow Unity HDRP (Linear color space) to create BOTH
            // R8G8B8A8_UNORM and R8G8B8A8_UNORM_SRGB RTVs! A plain native D3D11 R8G8B8A8_UNORM texture rejects
            // sRGB RTV creation with E_INVALIDARG (causing a black screen). Using *_TYPELESS fixes sRGB RTVs
            // while remaining 100% CopyResource-compatible with concrete sharedBackBuffer11_ (R8G8B8A8_UNORM).
            DXGI_FORMAT unityBbFmt = format;
            if (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                unityBbFmt = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            else if (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                unityBbFmt = DXGI_FORMAT_B8G8R8A8_TYPELESS;

            D3D11_TEXTURE2D_DESC bbDesc{};
            bbDesc.Width = width;
            bbDesc.Height = height;
            bbDesc.MipLevels = 1;
            bbDesc.ArraySize = 1;
            bbDesc.Format = unityBbFmt;
            bbDesc.SampleDesc = { 1, 0 };
            bbDesc.Usage = D3D11_USAGE_DEFAULT;
            bbDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

            HRESULT hr = dev11_5_->CreateTexture2D(&bbDesc, nullptr, &unityBackBufferD3D11_);
            if (FAILED(hr) || !unityBackBufferD3D11_)
            {
                LogError("SwapChainProxy: CreateTexture2D(unityBackBuffer, %ux%u fmt=%u) failed hr=0x%08X",
                    width, height, static_cast<unsigned>(unityBbFmt), static_cast<unsigned>(hr));
                return false;
            }

            // Double-buffered NT shared backbuffers (concrete UNORM format required by DX12 OpenSharedHandle)
            D3D11_TEXTURE2D_DESC sharedDesc = bbDesc;
            sharedDesc.Format = format;
            sharedDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

            for (uint32_t i = 0; i < kSharedBackBufferCount; ++i)
            {
                hr = dev11_5_->CreateTexture2D(&sharedDesc, nullptr, &sharedBackBuffer11_[i]);
                if (FAILED(hr) || !sharedBackBuffer11_[i])
                {
                    LogError("SwapChainProxy: CreateTexture2D(sharedBackBuffer[%u]) failed hr=0x%08X", i, static_cast<unsigned>(hr));
                    ReleaseBridgedBackBuffer();
                    return false;
                }

                ComPtr<IDXGIResource1> dxgiRes;
                HANDLE hShared = nullptr;
                hr = sharedBackBuffer11_[i].As(&dxgiRes);
                if (SUCCEEDED(hr) && dxgiRes)
                    hr = dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &hShared);
                if (FAILED(hr) || !hShared)
                {
                    LogError("SwapChainProxy: CreateSharedHandle(sharedBackBuffer[%u]) failed hr=0x%08X", i, static_cast<unsigned>(hr));
                    ReleaseBridgedBackBuffer();
                    return false;
                }

                hr = dev12->OpenSharedHandle(hShared, IID_PPV_ARGS(&sharedBackBuffer12_[i]));
                CloseHandle(hShared);
                if (FAILED(hr) || !sharedBackBuffer12_[i])
                {
                    LogError("SwapChainProxy: OpenSharedHandle(sharedBackBuffer[%u]) failed hr=0x%08X", i, static_cast<unsigned>(hr));
                    ReleaseBridgedBackBuffer();
                    return false;
                }
                slotCopyDoneVal_[i] = 0;
            }
            activeSlot_ = 0;
            return true;
        }

        // Legacy D3D11On12 mode
        ID3D11On12Device* dev11On12 = runtime_->GetD3D11On12Device();
        if (!dev11On12)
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

        HRESULT hr = dev12->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &resDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr,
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

        ID3D11Resource* res = unityBackBufferD3D11_.Get();
        dev11On12->AcquireWrappedResources(&res, 1);
        isWrappedAcquired_ = true;
        return true;
    }

    void ReleaseBridgedBackBuffer()
    {
        if (isSidecarNativeDx11_)
        {
            for (uint32_t i = 0; i < kSharedBackBufferCount; ++i)
            {
                sharedBackBuffer12_[i].Reset();
                sharedBackBuffer11_[i].Reset();
                slotCopyDoneVal_[i] = 0;
            }
            unityBackBufferD3D11_.Reset();
            activeSlot_ = 0;
            return;
        }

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
        if (servicingWindow_) return DXGI_ERROR_WAS_STILL_DRAWING;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!FinishPendingDrain()) return DXGI_ERROR_WAS_STILL_DRAWING;

        if ((flags & DXGI_PRESENT_TEST) != 0)
        {
            return inner_->Present(syncInterval, flags);
        }

        ID3D11DeviceContext* ctx11 = runtime_->GetRealD3D11Context();
        ID3D12CommandQueue* queue = runtime_->GetD3D12Queue();

        // Check before advancing either ring or releasing a wrapped DX11 resource.
        if (!CheckGpu(fence_ && fenceEvent_ && cmdAllocs_[copySlot_] &&
            FenceReached(fence_.Get(), fenceEvent_, copyFenceVals_[copySlot_]), __FUNCTION__))
            return DXGI_ERROR_WAS_STILL_DRAWING;

        if (isSidecarNativeDx11_)
        {
            if (ctx11 && ctx11_4_ && queue && unityBackBufferD3D11_ &&
                sharedBackBuffer11_[0] && sharedBackBuffer12_[0] &&
                readyFence_.Valid() && doneFence_.Valid() && cmdAllocs_[0] && cmdList_)
            {
                const uint32_t bbSlot = activeSlot_;
                activeSlot_ = (activeSlot_ + 1) % kSharedBackBufferCount;

                // GPU-side wait so DX11 never overwrites sharedBackBuffer11_[bbSlot] while DX12 is still copying from it
                if (slotCopyDoneVal_[bbSlot] > 0)
                {
                    if (!CheckGpu(SUCCEEDED(ctx11_4_->Wait(doneFence_.dx11.Get(), slotCopyDoneVal_[bbSlot])), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;
                }

                // 1. Native DX11 copies Unity's finished backbuffer (World + UI) into sharedBackBuffer11_[bbSlot]
                ctx11->CopyResource(sharedBackBuffer11_[bbSlot].Get(), unityBackBufferD3D11_.Get());
                const uint64_t bbReadyVal = ++readyFence_.value;
                if (!CheckGpu(SUCCEEDED(ctx11_4_->Signal(readyFence_.dx11.Get(), bbReadyVal)), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;
                ctx11->Flush();

                // 2. Sidecar DX12 waits for DX11 copy, then copies sharedBackBuffer12_[bbSlot] -> FG SwapChain backbuffer
                if (!CheckGpu(SUCCEEDED(queue->Wait(readyFence_.dx12.Get(), bbReadyVal)), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;

                const uint32_t cmdSlot = copySlot_;
                copySlot_ = (copySlot_ + 1) % kCopyRingSize;
                UINT bbIdx = inner_->GetCurrentBackBufferIndex();
                ComPtr<ID3D12Resource> scBackBuffer;
                if (SUCCEEDED(inner_->GetBuffer(bbIdx, IID_PPV_ARGS(&scBackBuffer))) && scBackBuffer)
                {
                    if (!CheckGpu(SUCCEEDED(cmdAllocs_[cmdSlot]->Reset()) &&
                        SUCCEEDED(cmdList_->Reset(cmdAllocs_[cmdSlot].Get(), nullptr)), __FUNCTION__))
                        return DXGI_ERROR_DEVICE_RESET;

                    D3D12_RESOURCE_BARRIER preBarriers[2]{};
                    preBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    preBarriers[0].Transition.pResource = sharedBackBuffer12_[bbSlot].Get();
                    preBarriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    preBarriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    preBarriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

                    preBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    preBarriers[1].Transition.pResource = scBackBuffer.Get();
                    preBarriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                    preBarriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    preBarriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    cmdList_->ResourceBarrier(2, preBarriers);

                    cmdList_->CopyResource(scBackBuffer.Get(), sharedBackBuffer12_[bbSlot].Get());

                    D3D12_RESOURCE_BARRIER postBarriers[2]{};
                    postBarriers[0] = preBarriers[0];
                    std::swap(postBarriers[0].Transition.StateBefore, postBarriers[0].Transition.StateAfter);
                    postBarriers[1] = preBarriers[1];
                    std::swap(postBarriers[1].Transition.StateBefore, postBarriers[1].Transition.StateAfter);
                    cmdList_->ResourceBarrier(2, postBarriers);

                    if (!CheckGpu(SUCCEEDED(cmdList_->Close()), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;
                    ID3D12CommandList* lists[] = { cmdList_.Get() };
                    queue->ExecuteCommandLists(1, lists);
                }

                const uint64_t copyDoneVal = ++doneFence_.value;
                if (!CheckGpu(SUCCEEDED(queue->Signal(doneFence_.dx12.Get(), copyDoneVal)), __FUNCTION__))
                {
                    // No DX11 hand-off is safe unless the DX12 copy has finished.
                    if (!WaitCopyGpu()) copyFenceVals_[cmdSlot] = UINT64_MAX;
                    return DXGI_ERROR_DEVICE_RESET;
                }
                slotCopyDoneVal_[bbSlot] = copyDoneVal;

                if (!FinishCopy(queue, cmdSlot))
                    return DXGI_ERROR_WAS_STILL_DRAWING;
            }
        }
        else
        {
            // Legacy D3D11On12 mode
            ID3D11On12Device* dev11On12 = runtime_->GetD3D11On12Device();
            if (ctx11 && dev11On12 && queue && unityBackBufferD3D11_ && unityBackBufferD3D12_ && cmdAllocs_[0] && cmdList_)
            {
                if (isWrappedAcquired_)
                {
                    ID3D11Resource* res = unityBackBufferD3D11_.Get();
                    dev11On12->ReleaseWrappedResources(&res, 1);
                    isWrappedAcquired_ = false;
                }
                ctx11->Flush();

                const uint32_t slot = copySlot_;
                copySlot_ = (copySlot_ + 1) % kCopyRingSize;
                UINT bbIdx = inner_->GetCurrentBackBufferIndex();
                ComPtr<ID3D12Resource> scBackBuffer;
                if (SUCCEEDED(inner_->GetBuffer(bbIdx, IID_PPV_ARGS(&scBackBuffer))) && scBackBuffer)
                {
                    if (!CheckGpu(SUCCEEDED(cmdAllocs_[slot]->Reset()) &&
                        SUCCEEDED(cmdList_->Reset(cmdAllocs_[slot].Get(), nullptr)), __FUNCTION__))
                        return DXGI_ERROR_DEVICE_RESET;

                    D3D12_RESOURCE_BARRIER preBarrier{};
                    preBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    preBarrier.Transition.pResource = scBackBuffer.Get();
                    preBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                    preBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    preBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    cmdList_->ResourceBarrier(1, &preBarrier);

                    cmdList_->CopyResource(scBackBuffer.Get(), unityBackBufferD3D12_.Get());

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

                    if (!CheckGpu(SUCCEEDED(cmdList_->Close()), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;
                    ID3D12CommandList* lists[] = { cmdList_.Get() };
                    queue->ExecuteCommandLists(1, lists);
                }
                else
                {
                    if (!CheckGpu(SUCCEEDED(cmdAllocs_[slot]->Reset()) &&
                        SUCCEEDED(cmdList_->Reset(cmdAllocs_[slot].Get(), nullptr)), __FUNCTION__))
                        return DXGI_ERROR_DEVICE_RESET;
                    D3D12_RESOURCE_BARRIER restoreBarrier{};
                    restoreBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    restoreBarrier.Transition.pResource = unityBackBufferD3D12_.Get();
                    restoreBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    restoreBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    restoreBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    cmdList_->ResourceBarrier(1, &restoreBarrier);
                    if (!CheckGpu(SUCCEEDED(cmdList_->Close()), __FUNCTION__)) return DXGI_ERROR_DEVICE_RESET;
                    ID3D12CommandList* lists[] = { cmdList_.Get() };
                    queue->ExecuteCommandLists(1, lists);
                }

                if (!FinishCopy(queue, slot))
                    return DXGI_ERROR_WAS_STILL_DRAWING;
            }
        }

        // Configure FSR 3 Frame Generation for this Present (paired with Anti-Lag 2 DX12 MarkEndOfFrameRendering + SetFrameGenFrameType)
        runtime_->FrameGen().ConfigureForPresent(inner_.Get(), desc_.Width, desc_.Height, desc_.Format);
        runtime_->AntiLag2().MarkEndOfFrameRendering();

        UINT presentFlags = flags & ~DXGI_PRESENT_ALLOW_TEARING;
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

        if (FAILED(hr))
        {
            LogError("SwapChainProxy::Present failed hr=0x%08X (sync=%u flags=0x%X)",
                static_cast<unsigned>(hr), syncInterval, presentFlags);
        }
        runtime_->DrainD3D12InfoQueue("Present");
        runtime_->FrameGen().OnPresentResult(hr == S_OK);
        if (hr == S_OK) runtime_->RecordPresentFps();

        if (!isSidecarNativeDx11_)
        {
            ID3D11On12Device* dev11On12 = runtime_->GetD3D11On12Device();
            if (dev11On12 && unityBackBufferD3D11_ && !isWrappedAcquired_)
            {
                ID3D11Resource* res = unityBackBufferD3D11_.Get();
                dev11On12->AcquireWrappedResources(&res, 1);
                isWrappedAcquired_ = true;
            }
        }

        return hr;
    }

    std::atomic<ULONG> refCount_{ 1 };
    std::mutex mutex_;
    HANDLE pendingDrain_ = nullptr;
    SomniumRuntime* runtime_ = nullptr;
    ComPtr<IDXGISwapChain4> inner_;
    DXGI_SWAP_CHAIN_DESC1 desc_{};
    bool ready_ = false;
    bool allowTearing_ = false;
    bool isSidecarNativeDx11_ = false;

    // Native DX11 + Sidecar DX12 double-buffered shared backbuffers & fence
    static constexpr uint32_t kSharedBackBufferCount = 2;
    ComPtr<ID3D11Device5> dev11_5_;
    ComPtr<IDXGISwapChain1> radeonDx11Chain_;
    ComPtr<ID3D11DeviceContext4> ctx11_4_;
    ComPtr<ID3D11Texture2D> sharedBackBuffer11_[kSharedBackBufferCount];
    ComPtr<ID3D12Resource> sharedBackBuffer12_[kSharedBackBufferCount];
    // One signaler per timeline. A later DX11 write must never satisfy
    // the wait for DX12 to finish reading a previous buffer slot.
    struct SharedFence
    {
        ComPtr<ID3D12Fence> dx12;
        ComPtr<ID3D11Fence> dx11;
        uint64_t value = 0;

        bool Valid() const { return dx12 && dx11; }

        bool Create(ID3D12Device* dev12, ID3D11Device5* dev11)
        {
            if (FAILED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&dx12))))
                return false;
            HANDLE handle = nullptr;
            if (FAILED(dev12->CreateSharedHandle(dx12.Get(), nullptr, GENERIC_ALL, nullptr, &handle)))
                return false;
            HRESULT hr = dev11->OpenSharedFence(handle, IID_PPV_ARGS(&dx11));
            CloseHandle(handle);
            return SUCCEEDED(hr) && Valid();
        }
    } readyFence_, doneFence_;
    uint64_t slotCopyDoneVal_[kSharedBackBufferCount]{};
    uint32_t activeSlot_ = 0;

    // Persistent Unity D3D11 backbuffer (shared between both modes) + legacy D3D11On12 backing resource
    ComPtr<ID3D11Texture2D> unityBackBufferD3D11_;
    ComPtr<ID3D12Resource> unityBackBufferD3D12_;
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

    auto* proxy = new SomniumSwapChainProxy(runtime, std::move(innerSwapChain), desc, allowTearing);
    if (!proxy->IsReady())
    {
        delete proxy; // no copy work has been submitted
        return E_FAIL;
    }
    *outProxy = proxy;
    return S_OK;
}

} // namespace somnium
