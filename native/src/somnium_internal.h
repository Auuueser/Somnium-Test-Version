#pragma once

#include "somnium_abi.h"

#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include "somnium_fence.h"
#include "somnium_frame_pacing.h"
#include <wrl/client.h>

#include <ffx_api.h>
#include <ffx_api_types.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace somnium {

using Microsoft::WRL::ComPtr;

// Logging & diagnostics
void InitLogging(const std::wstring& nativeDir);
void LogInfo(const char* fmt, ...);
void LogWarn(const char* fmt, ...);
void LogError(const char* fmt, ...);
void SetLastMessage(const char* fmt, ...);
int32_t CopyLastMessage(char* buffer, uint32_t bufferSize);
std::wstring GetNativeModuleDirectory();

// Dynamic FidelityFX SDK 2.x loader
struct FfxFunctions
{
    HMODULE loaderModule = nullptr;
    PfnFfxCreateContext createContext = nullptr;
    PfnFfxDestroyContext destroyContext = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;

    bool IsReady() const
    {
        return createContext && destroyContext && configure && query && dispatch;
    }
};

bool LoadFidelityFxRuntime(const std::wstring& nativeDir, FfxFunctions& outFuncs);
void UnloadFidelityFxRuntime(FfxFunctions& funcs);

// AMD Anti-Lag 2 controller (supports both native DX11 and DX12)
class AntiLag2Controller
{
public:
    AntiLag2Controller();
    ~AntiLag2Controller();

    bool Initialize(ID3D12Device* device);
    bool InitializeDx11();
    void Shutdown();

    bool IsSupported() const { return supported_.load(std::memory_order_acquire); }
    bool IsActive() const { return active_.load(std::memory_order_acquire); }
    uint64_t GetUpdateCount() const { return updateCount_.load(std::memory_order_relaxed); }

    bool Update(bool enabled, uint32_t maxFps);
    void MarkEndOfFrameRendering();
    void SetFrameGenFrameType(bool interpolated);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::mutex mutex_;
    std::atomic<bool> supported_{ false };
    std::atomic<bool> active_{ false };
    std::atomic<uint64_t> updateCount_{ 0 };
};

// FSR 3.1.x / 4.x Super Resolution engine
inline bool NoCompatibleProvider(ffxReturnCode_t result)
{
    return result == FFX_API_RETURN_NO_PROVIDER ||
        result == FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE;
}

class FsrUpscalerEngine
{
public:
    FsrUpscalerEngine() = default;
    ~FsrUpscalerEngine() = default; // Explicit Shutdown() avoids Windows loader-lock deadlock during process exit

    bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, const FfxFunctions* ffx);
    bool Shutdown();

    uint32_t CompatibilityFlags() const { return compatibilityFlags_.load(); }
    bool IsReady() const { return context_ != nullptr; }
    bool GetJitterPhaseCount(uint32_t renderW, uint32_t displayW, int32_t& outPhases);
    bool GetJitterOffset(int32_t index, int32_t phaseCount, float& outX, float& outY);

    // Prepare context & auto-reactive mask BEFORE opening a command list or unwrapping resources
    bool PrepareForDispatch(const SomniumFrameSubmission& sub, bool wantAutoReactive);

    // Record auto-reactive + FSR 3.1.x/4.x upscale onto a caller-owned open command list (single-unwrap path).
    // When prebuiltReactiveRes is provided (already in NON_PIXEL_SHADER_RESOURCE), it is used directly.
    bool RecordDispatch(
        ID3D12GraphicsCommandList* cmdList,
        const SomniumFrameSubmission& sub,
        ID3D12Resource* colorRes,
        ID3D12Resource* depthRes,
        ID3D12Resource* mvRes,
        ID3D12Resource* outputRes,
        ID3D12Resource* opaqueRes,
        ID3D12Resource* prebuiltReactiveRes = nullptr);

    void GetProviderVersion(uint32_t& major, uint32_t& minor, uint32_t& patch) const
    {
        major = versionMajor_;
        minor = versionMinor_;
        patch = versionPatch_;
    }

private:
    bool EnsureContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t maxOutW, uint32_t maxOutH, uint32_t flags, bool preferFsr4);
    bool EnsureReactiveMask(uint32_t width, uint32_t height);
    bool EnsureFence();
    bool WaitForGpuIdle();

    ID3D12Device* device_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    const FfxFunctions* ffx_ = nullptr;
    ffxContext context_ = nullptr;

    uint32_t ctxMaxRenderW_ = 0;
    uint32_t ctxMaxRenderH_ = 0;
    uint32_t ctxMaxOutW_ = 0;
    uint32_t ctxMaxOutH_ = 0;
    uint32_t ctxFlags_ = 0;
    bool ctxPreferFsr4_ = false;
    std::atomic<uint32_t> compatibilityFlags_{ 0 };

    uint32_t versionMajor_ = 0;
    uint32_t versionMinor_ = 0;
    uint32_t versionPatch_ = 0;

    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceValue_ = 0;

    ComPtr<ID3D12Resource> reactiveMask_;
    uint32_t reactiveW_ = 0;
    uint32_t reactiveH_ = 0;

    std::mutex mutex_;
};

// FSR 3 Frame Generation engine (works tightly with SomniumSwapChainProxy + AntiLag2)
class FsrFrameGenEngine
{
public:
    FsrFrameGenEngine() = default;
    ~FsrFrameGenEngine() = default; // Explicit Shutdown() avoids Windows loader-lock deadlock during process exit

    bool Initialize(
        ID3D12Device* device,
        ID3D12CommandQueue* queue,
        const FfxFunctions* ffx,
        AntiLag2Controller* antiLag2,
        bool radeonSidecar = false);

    bool CreateSwapChainForHwnd(
        IDXGIFactory* factory,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1* desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        ComPtr<IDXGISwapChain4>& outSwapChain);

    bool EnsureFrameGenContext(
        uint32_t displayW,
        uint32_t displayH,
        uint32_t maxRenderW,
        uint32_t maxRenderH,
        DXGI_FORMAT backBufferFormat,
        DXGI_FORMAT hudLessFormat,
        bool asyncCompute,
        bool depthInverted,
        bool depthInfinite,
        bool mvJittered);

    bool OnBeforeResize() { return ResetSwapChain(false); }
    bool OnSwapChainRelease() { return ResetSwapChain(true); }
    bool Shutdown();

    // Update requested flags and ensure FG context BEFORE opening the shared submission command list.
    // Returns true if RecordPrepareFrame should be invoked for this submission.
    bool BeginPrepareFrame(const SomniumFrameSubmission& sub, uint64_t& outTargetFgFrameId);

    // Record FSR 3 FG PrepareV2 onto a caller-owned open command list using already-unwrapped resources.
    bool RecordPrepareFrame(
        ID3D12GraphicsCommandList* cmdList,
        const SomniumFrameSubmission& sub,
        uint64_t targetFgFrameId,
        ID3D12Resource* depthRes,
        ID3D12Resource* mvRes);

    // Commit prepare bookkeeping after the shared command list has been executed.
    void EndPrepareFrame(uint64_t unityFrameId, uint64_t targetFgFrameId, bool succeeded);

    void SubmitHudLessColor(
        ID3D11DeviceContext* d3d11Ctx,
        ID3D11On12Device* d3d11On12,
        uint64_t frameId,
        ID3D11Texture2D* hudLessTex,
        uint32_t width,
        uint32_t height);

    // Direct DX12 HUD-less submission for Zero-D3D11On12 Native DX11 Sidecar path.
    // Caller must ensure srcRes is in D3D12_RESOURCE_STATE_COMMON on entry (left in COMMON on exit).
    bool SubmitHudLessColorFromD3D12(
        uint64_t frameId,
        ID3D12Resource* srcRes,
        uint32_t width,
        uint32_t height);

    // Zero-copy external HUD-less resource registration for Native DX11 Sidecar 4-slot shared ring.
    // Caller guarantees res12 remains valid in D3D12_RESOURCE_STATE_COMMON across at least kFgRingSize
    // frames and calls ClearExternalHudLessResource() before destroying or resizing the shared ring.
    bool RegisterExternalHudLessResource(
        uint64_t frameId,
        ID3D12Resource* res12,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT concreteFormat);

    bool ClearExternalHudLessResource();

    void SetUserState(bool enabled, uint32_t debugFlags);

    // Called by SomniumSwapChainProxy right before calling real/FG swapChain->Present()
    void ConfigureForPresent(
        IDXGISwapChain4* swapChain,
        uint32_t displayW,
        uint32_t displayH,
        DXGI_FORMAT backBufferFormat);

    bool IsUnsupported() const { return unsupported_.load(); }
    bool IsSwapChainWrapped() const { return fgSwapChainContext_ != nullptr; }
    bool IsContextReady() const { return fgContext_ != nullptr; }
    void OnPresentResult(bool presented)
    {
        if (presented) realPresentCount_.fetch_add(1, std::memory_order_relaxed);
        else activeGenerating_.store(false, std::memory_order_release);
    }
    bool IsActivelyGenerating() const { return activeGenerating_.load(std::memory_order_acquire); }

    uint64_t GetPrepareCount() const { return prepareCount_.load(std::memory_order_relaxed); }
    uint64_t GetRealPresentCount() const { return realPresentCount_.load(std::memory_order_relaxed); }
    uint64_t GetInterpolatedPresentCount() const { return interpolatedPresentCount_.load(std::memory_order_relaxed); }
    void GetProviderVersion(uint32_t& major, uint32_t& minor, uint32_t& patch) const
    {
        major = versionMajor_;
        minor = versionMinor_;
        patch = versionPatch_;
    }

private:
    static ffxReturnCode_t PresentCallback(ffxCallbackDescFrameGenerationPresent* params, void* userCtx);
    static ffxReturnCode_t FrameGenDispatchCallback(ffxDispatchDescFrameGeneration* params, void* userCtx);

    bool EnsureCommandObjects();
    bool WaitForGpuIdle();
    bool DestroyFrameGenContext();
    bool ResetSwapChain(bool release);
    bool DestroySwapChainContext();
    void UpdateFramePacing(bool generating);

    bool radeonPacing_ = false;
    FramePacingWindow pacingWindow_;
    FramePacing activePacing_ = FramePacing::Default;
    float frameDeltaMs_ = 0;

    ID3D12Device* device_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    const FfxFunctions* ffx_ = nullptr;
    AntiLag2Controller* antiLag2_ = nullptr;

    std::atomic<bool> unsupported_{ false };
    ffxContext fgSwapChainContext_ = nullptr;
    ffxContext fgContext_ = nullptr;
    IDXGISwapChain4* fgSwapChainRaw_ = nullptr;

    uint32_t displayW_ = 0;
    uint32_t displayH_ = 0;
    uint32_t maxRenderW_ = 0;
    uint32_t maxRenderH_ = 0;
    DXGI_FORMAT backBufferFormat_ = DXGI_FORMAT_UNKNOWN;
    uint32_t hudLessFfxFormat_ = 0;
    uint32_t fgCreateFlags_ = 0;

    uint32_t versionMajor_ = 0;
    uint32_t versionMinor_ = 0;
    uint32_t versionPatch_ = 0;

    static constexpr uint32_t kFgRingSize = 4;
    ComPtr<ID3D12CommandAllocator> cmdAllocators_[kFgRingSize];
    uint64_t slotFenceValues_[kFgRingSize]{};
    uint32_t ringSlot_ = 0;
    ComPtr<ID3D12GraphicsCommandList> cmdList_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceValue_ = 0;

    // Monotonic FG frame ID (SDK requires exact +1 increment per frame)
    uint64_t fgFrameId_ = 0;
    uint64_t preparedFgFrameId_ = 0;
    uint64_t lastPreparedUnityFrameId_ = 0;
    uint64_t lastHudLessUnityFrameId_ = 0;
    std::atomic<bool> pendingReset_{ true };
    std::atomic<bool> userEnabled_{ false };
    bool frameRequestedFg_ = false;
    bool frameRequestedHudLess_ = false;
    bool frameRequestedAsync_ = false;
    bool wasEnabledLastPresent_ = false;
    bool loggedFirstHudLessDesc_ = false;
    uint32_t activeConfigureLogCount_ = 0;
    std::atomic<uint32_t> userDebugFlags_{ 0 };

    // 4-slot ring buffer of concrete-format HUD-less world color textures so Frame N never overwrites in-flight FG presents
    ComPtr<ID3D12Resource> hudLessCopies_[kFgRingSize];
    uint32_t hudLessWriteSlot_ = 0;
    uint32_t hudLessLatestSlot_ = 0;
    uint32_t hudLessCopyW_ = 0;
    uint32_t hudLessCopyH_ = 0;
    DXGI_FORMAT hudLessCopyFormat_ = DXGI_FORMAT_UNKNOWN;
    bool hasValidHudLessCopy_ = false;

    // Zero-copy external shared HUD-less ring pointer owned by Dx11Sidecar (stays in D3D12_RESOURCE_STATE_COMMON)
    ID3D12Resource* externalHudLessRes_ = nullptr;
    uint32_t externalHudLessW_ = 0;
    uint32_t externalHudLessH_ = 0;
    DXGI_FORMAT externalHudLessFormat_ = DXGI_FORMAT_UNKNOWN;

    std::atomic<bool> activeGenerating_{ false };
    std::atomic<uint64_t> prepareCount_{ 0 };
    std::atomic<uint64_t> realPresentCount_{ 0 };
    std::atomic<uint64_t> interpolatedPresentCount_{ 0 };

    std::mutex mutex_;
};

// Global Somnium native runtime singleton owning the D3D11On12 bridge + sub-engines
class SomniumRuntime
{
public:
    static SomniumRuntime& Instance();

    HRESULT HandleD3D11CreateDevice(
        IDXGIAdapter* pAdapter,
        D3D_DRIVER_TYPE DriverType,
        HMODULE Software,
        UINT Flags,
        const D3D_FEATURE_LEVEL* pFeatureLevels,
        UINT FeatureLevels,
        UINT SDKVersion,
        ID3D11Device** ppDevice,
        D3D_FEATURE_LEVEL* pFeatureLevel,
        ID3D11DeviceContext** ppImmediateContext);

    HRESULT HandleD3D11CreateDeviceAndSwapChain(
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
        ID3D11DeviceContext** ppImmediateContext);

    HRESULT CreateProxiedSwapChainForHwnd(
        IDXGIFactory2* realFactory,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1* desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        IDXGIOutput* restrictToOutput,
        IDXGISwapChain1** outSwapChain);

    HRESULT CreateProxiedSwapChainLegacy(
        IDXGIFactory* realFactory,
        DXGI_SWAP_CHAIN_DESC* desc,
        IDXGISwapChain** outSwapChain);

    void ReportRenderFailure(int32_t code)
    {
        int32_t expected = 0;
        if (lastErrorCode_.compare_exchange_strong(expected, code))
            LogError("Somnium rendering suspended after error %d. Restart the game to retry.", code);
    }
    int32_t RenderError() const { return lastErrorCode_.load(); }
    int32_t GetRuntimeStatus(SomniumRuntimeStatus* outStatus);
    int32_t GetJitterPhaseCount(uint32_t renderW, uint32_t displayW, int32_t* outPhases);
    int32_t GetJitterOffset(int32_t index, int32_t phaseCount, float* outX, float* outY);
    int32_t SubmitFrame(const SomniumFrameSubmission* submission);
    int32_t FinishUpscale();
    int32_t SubmitHudLessColor(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height);
    int32_t AntiLag2Update(int32_t enabled, uint32_t maxFps);
    int32_t SetFrameGenerationState(int32_t enabled, uint32_t debugFlags);
    int32_t SetNameplateRects(const uint32_t* rects4xN, uint32_t count);

    void NotifySwapChainMetrics(uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t buffers, bool allowTearing);
    ULONG DropSwapChainReference(std::atomic<ULONG>& references);
    void ReleasePrimarySwapChain() { primarySwapChainClaimed_.store(false); }
    void RecordPresentFps();
    void Shutdown();

    ID3D12Device* GetD3D12Device() const { return d3d12Device_.Get(); }
    ID3D12CommandQueue* GetD3D12Queue() const { return d3d12Queue_.Get(); }
    ID3D11Device* GetRealD3D11Device() const { return realD3D11Device_.Get(); }
    ID3D11DeviceContext* GetRealD3D11Context() const { return realD3D11Context_.Get(); }
    ID3D11On12Device* GetD3D11On12Device() const { return d3d11On12Device_.Get(); }
    bool IsD3D12DebugEnabled() const { return d3d12DebugEnabled_; }
    bool IsSyncGpuForced() const { return forceSyncGpu_; }
    bool IsHudLessEnabled() const { return enableHudLess_; }
    bool IsSidecarMode() const { return !d3d11On12Device_ && d3d12Device_ != nullptr && realD3D11Device_ != nullptr; }
    void DrainD3D12InfoQueue(const char* tag);
    FsrFrameGenEngine& FrameGen() { return frameGen_; }
    AntiLag2Controller& AntiLag2() { return antiLag2_; }

private:
    SomniumRuntime() = default;
    void EnsureInitialized();
    bool CheckFsrDevice(HRESULT result, ID3D12Device* device);
    std::atomic<bool> unsupportedDevice_{ false };
    void LoadNativeConfig(const std::wstring& nativeDir);
    bool EnsureSubmitCommandObjects();
    bool WaitSubmitGpuIdle();

    std::mutex initMutex_;
    std::atomic<bool> primarySwapChainClaimed_{ false };
    std::mutex primaryMutex_;
    HWND primaryWindow_ = nullptr;
    IDXGISwapChain4* primaryChain_ = nullptr; // Non-owning, protected through final Release.
    bool initialized_ = false;
    bool proxyActive_ = false;
    bool useD3D11On12_ = false;
    bool d3d12DebugRequested_ = false;
    bool d3d12DebugEnabled_ = false;
    bool bypassFgSwapChain_ = false;
    bool disableSwapChainProxy_ = false;
    bool directStartForSettings_ = false;
    bool disableTearing_ = false;
    bool enableAntiLag2_ = true;
    bool enableHudLess_ = true;
    bool forceSyncGpu_ = false;
    bool loggedFirstResourceDescs_ = false;
    ComPtr<ID3D12InfoQueue> infoQueue_;
    std::atomic<uint32_t> debugWarningLogCount_{ 0 };

    FfxFunctions ffx_;
    ComPtr<ID3D12Device> d3d12Device_;
    ComPtr<ID3D12CommandQueue> d3d12Queue_;
    ComPtr<ID3D11Device> realD3D11Device_;
    ComPtr<ID3D11DeviceContext> realD3D11Context_;
    ComPtr<ID3D11On12Device> d3d11On12Device_;

    // Shared 3-slot command ring for combined single-unwrap FSR Upscaler + FG PrepareV2 submission
    static constexpr uint32_t kSubmitRingSize = 3;
    std::mutex submitMutex_;
    ComPtr<ID3D12CommandAllocator> submitAllocators_[kSubmitRingSize];
    uint64_t submitFenceVals_[kSubmitRingSize]{};
    uint32_t submitRingSlot_ = 0;
    ComPtr<ID3D12GraphicsCommandList> submitCmdList_;
    ComPtr<ID3D12Fence> submitFence_;
    HANDLE submitFenceEvent_ = nullptr;
    uint64_t submitFenceValue_ = 0;

    AntiLag2Controller antiLag2_;
    FsrUpscalerEngine upscaler_;
    FsrFrameGenEngine frameGen_;

    // OptiScaler-style Native DX11 + Sidecar DX12 interop (ZERO D3D11On12!)
    struct Dx11Sidecar;
    Dx11Sidecar* dx11Sidecar_ = nullptr;
    bool EnsureDx11SidecarReady(ID3D11Device* dev11, ID3D11DeviceContext* ctx11);
    int32_t SubmitFrameViaDx11Sidecar(const SomniumFrameSubmission* submission);
    int32_t SubmitHudLessViaDx11Sidecar(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height);
    int32_t SubmitHudLessViaDx11SidecarLocked(uint64_t frameId, ID3D11Texture2D* unityHudLess, uint32_t width, uint32_t height);
    bool ShutdownDx11Sidecar();

    std::atomic<uint32_t> swapChainW_{ 0 };
    std::atomic<uint32_t> swapChainH_{ 0 };
    std::atomic<uint32_t> swapChainFormat_{ 0 };
    std::atomic<uint32_t> backBufferCount_{ 0 };
    std::atomic<bool> allowTearing_{ false };

    std::atomic<uint64_t> upscaleDispatchCount_{ 0 };
    std::atomic<uint64_t> upscaleFailureCount_{ 0 };
    std::atomic<int32_t> lastErrorCode_{ 0 };
    std::atomic<float> lastUpscaleGpuMs_{ 0.0f };
    std::atomic<float> effectivePresentedFps_{ 0.0f };

    // Targeted screen-space bounding boxes (minX, minY, maxX, maxY) of visible remote teammate nameplates
    static constexpr uint32_t kMaxNameplateRects = 8;
    std::mutex nameplateMutex_;
    uint32_t nameplateRects_[kMaxNameplateRects * 4]{};
    uint32_t nameplateRectCount_ = 0;

    // FPS tracking
    std::mutex fpsMutex_;
    int64_t fpsWindowStartQpc_ = 0;
    uint64_t fpsWindowStartTotalPresents_ = 0;
    int64_t qpcFreq_ = 0;
};

// Factory/Device COM wrappers & SwapChain proxy creators
HRESULT CreateSomniumDeviceWrapper(
    ID3D11Device* realDevice,
    SomniumRuntime* runtime,
    ID3D11Device** outWrapped);

HRESULT CreateSomniumSwapChainProxy(
    SomniumRuntime* runtime,
    ComPtr<IDXGISwapChain4> innerSwapChain,
    const DXGI_SWAP_CHAIN_DESC1& desc,
    bool allowTearing,
    IDXGISwapChain4** outProxy);

// Helper: unwrap a Unity D3D11 resource to D3D12 via ID3D11On12Device2::UnwrapUnderlyingResource
HRESULT UnwrapD3D11ResourceToD3D12(
    ID3D11On12Device* d3d11On12,
    ID3D11Resource* d3d11Res,
    ComPtr<ID3D12Resource>& outD3D12Res);

// Helpers: resolve typeless DXGI formats to typed FfxApiSurfaceFormat / concrete DXGI_FORMAT & build FfxApiResource
uint32_t ResolveFfxFormatForColor(DXGI_FORMAT fmt);
uint32_t ResolveFfxFormatForDepth(DXGI_FORMAT fmt);
DXGI_FORMAT ResolveConcreteDxgiFormatForCopy(DXGI_FORMAT fmt);
FfxApiResource MakeColorFfxResource(ID3D12Resource* r, uint32_t state, uint32_t extraUsage = 0);
FfxApiResource MakeDepthFfxResource(ID3D12Resource* r, uint32_t state);

inline bool CheckGpu(bool ok, const char* operation)
{
    if (!ok)
    {
        LogError("GPU synchronization failed or timed out in %s. Skipping unsafe work.", operation);
        SomniumRuntime::Instance().ReportRenderFailure(-6);
    }
    return ok;
}

inline bool WaitForQueue(ID3D12CommandQueue* queue, ID3D12Fence* fence, HANDLE event, uint64_t& value, const char* operation)
{
    if (!queue || !fence)
        return value == 0; // no work submitted
    ++value;
    return CheckGpu(SUCCEEDED(queue->Signal(fence, value)) && FenceReached(fence, event, value), operation);
}

} // namespace somnium
