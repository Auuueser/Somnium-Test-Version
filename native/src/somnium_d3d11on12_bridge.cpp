#include "somnium_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace somnium {

namespace {

using PfnCreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory* self,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain);

using PfnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2* self,
    IUnknown* pDevice,
    HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput,
    IDXGISwapChain1** ppSwapChain);

using PfnD3D11On12CreateDevice = HRESULT(WINAPI*)(
    IUnknown* pDevice,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    IUnknown* const* ppCommandQueues,
    UINT NumQueues,
    UINT NodeMask,
    ID3D11Device** ppDevice,
    ID3D11DeviceContext** ppImmediateContext,
    D3D_FEATURE_LEVEL* pChosenFeatureLevel);

PfnCreateSwapChain g_origCreateSwapChain = nullptr;
PfnCreateSwapChainForHwnd g_origCreateSwapChainForHwnd = nullptr;
std::mutex g_hookMutex;
bool g_dxgiHooksInstalled = false;

bool SameComIdentity(IUnknown* a, IUnknown* b)
{
    if (!a || !b)
        return false;
    if (a == b)
        return true;
    ComPtr<IUnknown> unkA, unkB;
    if (FAILED(a->QueryInterface(IID_PPV_ARGS(&unkA))) || FAILED(b->QueryInterface(IID_PPV_ARGS(&unkB))))
        return false;
    return unkA.Get() == unkB.Get();
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChain(
    IDXGIFactory* self,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain)
{
    SomniumRuntime& rt = SomniumRuntime::Instance();
    if (pDevice && pDesc && ppSwapChain && SameComIdentity(pDevice, rt.GetRealD3D11Device()))
    {
        LogInfo("Intercepted IDXGIFactory::CreateSwapChain (%ux%u, fmt=%u, windowed=%d).",
            pDesc->BufferDesc.Width, pDesc->BufferDesc.Height,
            static_cast<unsigned>(pDesc->BufferDesc.Format), pDesc->Windowed);
        HRESULT hr = rt.CreateProxiedSwapChainLegacy(self, pDesc, ppSwapChain);
        if (SUCCEEDED(hr))
            return hr;
        LogWarn("Proxied legacy SwapChain creation failed (hr=0x%08X), falling back to DXGI.", static_cast<unsigned>(hr));
    }
    return g_origCreateSwapChain(self, pDevice, pDesc, ppSwapChain);
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChainForHwnd(
    IDXGIFactory2* self,
    IUnknown* pDevice,
    HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput,
    IDXGISwapChain1** ppSwapChain)
{
    SomniumRuntime& rt = SomniumRuntime::Instance();
    if (pDevice && pDesc && ppSwapChain && SameComIdentity(pDevice, rt.GetRealD3D11Device()))
    {
        LogInfo("Intercepted IDXGIFactory2::CreateSwapChainForHwnd (%ux%u, fmt=%u, buffers=%u).",
            pDesc->Width, pDesc->Height, static_cast<unsigned>(pDesc->Format), pDesc->BufferCount);
        HRESULT hr = rt.CreateProxiedSwapChainForHwnd(self, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
        if (SUCCEEDED(hr))
            return hr;
        LogWarn("Proxied SwapChainForHwnd creation failed (hr=0x%08X), falling back to DXGI.", static_cast<unsigned>(hr));
    }
    return g_origCreateSwapChainForHwnd(self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
}

bool PatchVtableSlot(void** vtable, size_t slot, void* replacement, void** outOriginal)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;
    *outOriginal = vtable[slot];
    vtable[slot] = replacement;
    VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &oldProtect);
    return true;
}

void InstallDxgiFactoryHooks(IDXGIFactory2* factory2)
{
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (g_dxgiHooksInstalled || !factory2)
        return;

    void** vtable = *reinterpret_cast<void***>(factory2);
    // IDXGIFactory vtable layout:
    //  0..2: IUnknown (QI, AddRef, Release)
    //  3..6: IDXGIObject (SetPrivateData, SetPrivateDataInterface, GetPrivateData, GetParent)
    //  7..11: IDXGIFactory (EnumAdapters, MakeWindowAssociation, GetWindowAssociation, CreateSwapChain [10], CreateSoftwareAdapter)
    //  12..13: IDXGIFactory1 (EnumAdapters1, IsCurrent)
    //  14..15: IDXGIFactory2 (IsWindowedStereoEnabled, CreateSwapChainForHwnd [15])
    bool ok1 = PatchVtableSlot(vtable, 10, reinterpret_cast<void*>(&HookedCreateSwapChain), reinterpret_cast<void**>(&g_origCreateSwapChain));
    bool ok2 = PatchVtableSlot(vtable, 15, reinterpret_cast<void*>(&HookedCreateSwapChainForHwnd), reinterpret_cast<void**>(&g_origCreateSwapChainForHwnd));

    if (ok1 && ok2)
    {
        g_dxgiHooksInstalled = true;
        LogInfo("Installed DXGI Factory SwapChain hooks (CreateSwapChain + CreateSwapChainForHwnd).");
    }
    else
    {
        LogError("Failed to patch DXGI Factory vtable slots (ok1=%d, ok2=%d).", ok1 ? 1 : 0, ok2 ? 1 : 0);
    }
}

HMODULE LoadSystemD3D11()
{
    static HMODULE sysMod = nullptr;
    if (sysMod)
        return sysMod;

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring path = std::wstring(sysDir) + L"\\d3d11.dll";
    sysMod = LoadLibraryW(path.c_str());
    return sysMod;
}

bool QueryAllowTearing(IDXGIFactory* factory)
{
    if (!factory)
        return false;
    ComPtr<IDXGIFactory5> factory5;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory5))) || !factory5)
        return false;
    BOOL allow = FALSE;
    if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
        return allow == TRUE;
    return false;
}

} // namespace

SomniumRuntime& SomniumRuntime::Instance()
{
    // Intentionally heap-allocated without atexit teardown so DX12/FG SwapChain worker threads
    // never deadlock under Windows DLL loader lock on abrupt process termination.
    static SomniumRuntime* instance = new SomniumRuntime();
    return *instance;
}

void SomniumRuntime::EnsureInitialized()
{
    std::lock_guard<std::mutex> lock(initMutex_);
    if (initialized_)
        return;

    std::wstring nativeDir = GetNativeModuleDirectory();
    InitLogging(nativeDir);
    LogInfo("Somnium.Native initializing (ABI v%u)...", SOMNIUM_ABI_VERSION);

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreq_ = freq.QuadPart;

    LoadFidelityFxRuntime(nativeDir, ffx_);
    initialized_ = true;
}

HRESULT SomniumRuntime::HandleD3D11CreateDevice(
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
    EnsureInitialized();

    HMODULE sysD3D11 = LoadSystemD3D11();
    if (!sysD3D11)
        return E_FAIL;

    auto pfnSysCreate = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(sysD3D11, "D3D11CreateDevice"));
    auto pfnCreate11On12 = reinterpret_cast<PfnD3D11On12CreateDevice>(GetProcAddress(sysD3D11, "D3D11On12CreateDevice"));

    // Only bridge the main hardware device (not NULL probe calls with ppDevice==nullptr or WARP/reference)
    if (!ppDevice || !pfnCreate11On12 || (DriverType != D3D_DRIVER_TYPE_HARDWARE && DriverType != D3D_DRIVER_TYPE_UNKNOWN))
    {
        return pfnSysCreate
            ? pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext)
            : E_FAIL;
    }

    // If we already bridged the primary device, pass secondary probe devices straight to system D3D11
    if (d3d12Device_)
    {
        return pfnSysCreate
            ? pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext)
            : E_FAIL;
    }

    // 1. Resolve DXGI adapter & factory
    ComPtr<IDXGIFactory2> factory2;
    ComPtr<IDXGIAdapter> chosenAdapter = pAdapter;
    if (chosenAdapter)
    {
        chosenAdapter->GetParent(IID_PPV_ARGS(&factory2));
    }
    if (!factory2)
    {
        CreateDXGIFactory1(IID_PPV_ARGS(&factory2));
    }
    if (!chosenAdapter && factory2)
    {
        ComPtr<IDXGIAdapter1> adapter1;
        for (UINT i = 0; factory2->EnumAdapters1(i, &adapter1) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            adapter1->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
            {
                chosenAdapter = adapter1;
                break;
            }
            adapter1.Reset();
        }
    }

    if (chosenAdapter)
    {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(chosenAdapter->GetDesc(&desc)))
        {
            char nameUtf8[256]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nameUtf8, static_cast<int>(sizeof(nameUtf8)), nullptr, nullptr);
            LogInfo("Creating D3D12 device on adapter: %s (VendorId=0x%04X, DeviceId=0x%04X)",
                nameUtf8, desc.VendorId, desc.DeviceId);
        }
    }

    // 2. Create real ID3D12Device (optionally with D3D12 Debug Layer when SOMNIUM_D3D12_DEBUG=1)
    bool d3d12DebugEnabled = false;
    wchar_t dbgEnv[8]{};
    if (GetEnvironmentVariableW(L"SOMNIUM_D3D12_DEBUG", dbgEnv, 8) > 0 && dbgEnv[0] == L'1')
    {
        ComPtr<ID3D12Debug> debugCtrl;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugCtrl))) && debugCtrl)
        {
            debugCtrl->EnableDebugLayer();
            d3d12DebugEnabled = true;
            LogInfo("D3D12 Debug Layer ENABLED via SOMNIUM_D3D12_DEBUG=1.");
        }
        else
        {
            LogWarn("SOMNIUM_D3D12_DEBUG=1 requested, but D3D12GetDebugInterface failed (Graphics Tools not installed?).");
        }
    }

    ComPtr<ID3D12Device> dev12;
    HRESULT hr = D3D12CreateDevice(chosenAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12));
    if (SUCCEEDED(hr) && dev12 && d3d12DebugEnabled)
    {
        ComPtr<ID3D12InfoQueue1> iq1;
        if (SUCCEEDED(dev12.As(&iq1)) && iq1)
        {
            DWORD cookie = 0;
            iq1->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR desc, void*) {
                    if (sev <= D3D12_MESSAGE_SEVERITY_WARNING)
                    {
                        LogError("[D3D12-DEBUG sev=%d id=%d] %s", static_cast<int>(sev), static_cast<int>(id), desc ? desc : "");
                    }
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE,
                nullptr,
                &cookie);
        }
    }
    if (FAILED(hr) || !dev12)
    {
        LogWarn("D3D12CreateDevice failed (hr=0x%08X). Falling back to native D3D11.", static_cast<unsigned>(hr));
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    // 3. Create DIRECT ID3D12CommandQueue
    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

    ComPtr<ID3D12CommandQueue> queue12;
    hr = dev12->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue12));
    if (FAILED(hr) || !queue12)
    {
        LogWarn("CreateCommandQueue failed (hr=0x%08X). Falling back to native D3D11.", static_cast<unsigned>(hr));
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    // 4. Create D3D11On12 device wrapping our D3D12 device + queue
    IUnknown* queues[] = { queue12.Get() };
    UINT d11On12Flags = (Flags & ~D3D11_CREATE_DEVICE_DEBUG) | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL chosenFl = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext> ctx11;

    hr = pfnCreate11On12(
        dev12.Get(),
        d11On12Flags,
        pFeatureLevels,
        FeatureLevels,
        queues,
        1,
        0,
        &dev11,
        &ctx11,
        &chosenFl);

    if (FAILED(hr) || !dev11)
    {
        LogWarn("D3D11On12CreateDevice failed (hr=0x%08X). Falling back to native D3D11.", static_cast<unsigned>(hr));
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    ComPtr<ID3D11On12Device> dev11On12;
    hr = dev11->QueryInterface(IID_PPV_ARGS(&dev11On12));
    if (FAILED(hr) || !dev11On12)
    {
        LogWarn("QI ID3D11On12Device failed (hr=0x%08X). Falling back to native D3D11.", static_cast<unsigned>(hr));
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    // Store bridged objects
    d3d12Device_ = dev12;
    d3d12Queue_ = queue12;
    realD3D11Device_ = dev11;
    realD3D11Context_ = ctx11;
    d3d11On12Device_ = dev11On12;
    proxyActive_ = true;

    LogInfo("D3D11On12 bridge active! FeatureLevel=0x%X", static_cast<unsigned>(chosenFl));

    // 5. Initialize Anti-Lag 2 DX12, FSR Upscaler, and FSR FrameGen engines
    antiLag2_.Initialize(d3d12Device_.Get());
    upscaler_.Initialize(d3d12Device_.Get(), d3d12Queue_.Get(), &ffx_);
    frameGen_.Initialize(d3d12Device_.Get(), d3d12Queue_.Get(), &ffx_, &antiLag2_);

    // 6. Hook DXGI Factory SwapChain creation so Unity's swapchain runs on our DX12 queue + FSR 3 FG SwapChain
    if (factory2)
    {
        InstallDxgiFactoryHooks(factory2.Get());
    }

    // Also inspect factory from dxgiDevice->GetAdapter()->GetParent() in case DXGI returned a different concrete class
    ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(dev11->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev)
    {
        ComPtr<IDXGIAdapter> devAdapter;
        if (SUCCEEDED(dxgiDev->GetAdapter(&devAdapter)) && devAdapter)
        {
            ComPtr<IDXGIFactory2> devFactory2;
            if (SUCCEEDED(devAdapter->GetParent(IID_PPV_ARGS(&devFactory2))) && devFactory2)
            {
                InstallDxgiFactoryHooks(devFactory2.Get());
            }
        }
    }

    *ppDevice = dev11.Detach();
    if (ppImmediateContext)
        *ppImmediateContext = ctx11.Detach();
    if (pFeatureLevel)
        *pFeatureLevel = chosenFl;

    SetLastMessage("Somnium D3D11On12 bridge active");
    return S_OK;
}

HRESULT SomniumRuntime::HandleD3D11CreateDeviceAndSwapChain(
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
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = HandleD3D11CreateDevice(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
        &dev, pFeatureLevel, &ctx);
    if (FAILED(hr))
        return hr;

    if (pSwapChainDesc && ppSwapChain)
    {
        ComPtr<IDXGIFactory2> factory2;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory2))) || !factory2)
            return E_FAIL;

        DXGI_SWAP_CHAIN_DESC localDesc = *pSwapChainDesc;
        hr = CreateProxiedSwapChainLegacy(factory2.Get(), &localDesc, ppSwapChain);
        if (FAILED(hr))
            return hr;
    }

    if (ppDevice)
        *ppDevice = dev.Detach();
    if (ppImmediateContext)
        *ppImmediateContext = ctx.Detach();
    return S_OK;
}

HRESULT SomniumRuntime::CreateProxiedSwapChainForHwnd(
    IDXGIFactory2* realFactory,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** outSwapChain)
{
    if (!realFactory || !desc || !outSwapChain || !d3d12Queue_)
        return E_INVALIDARG;

    const bool allowTearing = QueryAllowTearing(realFactory);

    DXGI_SWAP_CHAIN_DESC1 dx12Desc = *desc;
    dx12Desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    dx12Desc.BufferCount = std::max(dx12Desc.BufferCount, 3u);
    dx12Desc.SampleDesc.Count = 1;
    dx12Desc.SampleDesc.Quality = 0;
    dx12Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Strip non-flip-compatible flags and optionally add ALLOW_TEARING
    dx12Desc.Flags &= ~(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
    if (allowTearing)
        dx12Desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    // Normalize sRGB formats to UNORM (DX12 flip-model swapchains do not allow *_SRGB)
    if (dx12Desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        dx12Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (dx12Desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        dx12Desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

    // Resolve zero width/height from HWND client rect
    if (dx12Desc.Width == 0 || dx12Desc.Height == 0)
    {
        RECT rc{};
        if (GetClientRect(hwnd, &rc))
        {
            dx12Desc.Width = std::max<UINT>(1, static_cast<UINT>(rc.right - rc.left));
            dx12Desc.Height = std::max<UINT>(1, static_cast<UINT>(rc.bottom - rc.top));
        }
    }

    ComPtr<IDXGISwapChain4> innerSc4;
    bool fgWrapped = frameGen_.CreateSwapChainForHwnd(realFactory, hwnd, &dx12Desc, fullscreenDesc, innerSc4);

    if (!fgWrapped || !innerSc4)
    {
        // Fallback: standard DX12 flip-discard swapchain on our D3D12 command queue
        ComPtr<IDXGISwapChain1> sc1;
        HRESULT hr = g_origCreateSwapChainForHwnd
            ? g_origCreateSwapChainForHwnd(realFactory, d3d12Queue_.Get(), hwnd, &dx12Desc, fullscreenDesc, restrictToOutput, &sc1)
            : realFactory->CreateSwapChainForHwnd(d3d12Queue_.Get(), hwnd, &dx12Desc, fullscreenDesc, restrictToOutput, &sc1);
        if (FAILED(hr) || !sc1)
            return hr;
        hr = sc1.As(&innerSc4);
        if (FAILED(hr) || !innerSc4)
            return hr;
        LogInfo("Created standard DX12 SwapChain (%ux%u, fmt=%u, buffers=%u).",
            dx12Desc.Width, dx12Desc.Height, static_cast<unsigned>(dx12Desc.Format), dx12Desc.BufferCount);
    }

    innerSc4->GetDesc1(&dx12Desc);

    ComPtr<IDXGISwapChain4> proxySc;
    HRESULT hr = CreateSomniumSwapChainProxy(this, innerSc4, dx12Desc, allowTearing, &proxySc);
    if (FAILED(hr))
        return hr;

    *outSwapChain = proxySc.Detach();
    return S_OK;
}

HRESULT SomniumRuntime::CreateProxiedSwapChainLegacy(
    IDXGIFactory* realFactory,
    DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** outSwapChain)
{
    if (!realFactory || !desc || !outSwapChain)
        return E_INVALIDARG;

    ComPtr<IDXGIFactory2> factory2;
    HRESULT hr = realFactory->QueryInterface(IID_PPV_ARGS(&factory2));
    if (FAILED(hr) || !factory2)
        return hr;

    DXGI_SWAP_CHAIN_DESC1 desc1{};
    desc1.Width = desc->BufferDesc.Width;
    desc1.Height = desc->BufferDesc.Height;
    desc1.Format = desc->BufferDesc.Format;
    desc1.Stereo = FALSE;
    desc1.SampleDesc = { 1, 0 };
    desc1.BufferUsage = desc->BufferUsage;
    desc1.BufferCount = std::max(desc->BufferCount, 3u);
    desc1.Scaling = DXGI_SCALING_STRETCH;
    desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    desc1.Flags = desc->Flags;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc{};
    fsDesc.RefreshRate = desc->BufferDesc.RefreshRate;
    fsDesc.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
    fsDesc.Scaling = desc->BufferDesc.Scaling;
    fsDesc.Windowed = desc->Windowed;

    ComPtr<IDXGISwapChain1> sc1;
    hr = CreateProxiedSwapChainForHwnd(factory2.Get(), desc->OutputWindow, &desc1, &fsDesc, nullptr, &sc1);
    if (FAILED(hr))
        return hr;

    *outSwapChain = sc1.Detach();
    return S_OK;
}

void SomniumRuntime::NotifySwapChainMetrics(uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t buffers, bool allowTearing)
{
    swapChainW_.store(w, std::memory_order_relaxed);
    swapChainH_.store(h, std::memory_order_relaxed);
    swapChainFormat_.store(static_cast<uint32_t>(fmt), std::memory_order_relaxed);
    backBufferCount_.store(buffers, std::memory_order_relaxed);
    allowTearing_.store(allowTearing, std::memory_order_relaxed);
}

void SomniumRuntime::RecordPresentFps()
{
    if (qpcFreq_ <= 0)
        return;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    std::lock_guard<std::mutex> lock(fpsMutex_);
    if (fpsWindowStartQpc_ == 0)
    {
        fpsWindowStartQpc_ = now.QuadPart;
        fpsWindowPresents_ = 0;
    }

    // Count 2 presented frames when FSR 3 FG is actively interpolating, else 1
    fpsWindowPresents_ += frameGen_.IsActivelyGenerating() ? 2u : 1u;

    double elapsedSec = static_cast<double>(now.QuadPart - fpsWindowStartQpc_) / static_cast<double>(qpcFreq_);
    if (elapsedSec >= 0.5)
    {
        effectivePresentedFps_.store(static_cast<float>(static_cast<double>(fpsWindowPresents_) / elapsedSec), std::memory_order_relaxed);
        fpsWindowStartQpc_ = now.QuadPart;
        fpsWindowPresents_ = 0;
    }
}

int32_t SomniumRuntime::GetRuntimeStatus(SomniumRuntimeStatus* outStatus)
{
    EnsureInitialized();
    if (!outStatus)
        return -1;

    std::memset(outStatus, 0, sizeof(*outStatus));
    outStatus->structSize = sizeof(SomniumRuntimeStatus);
    outStatus->abiVersion = SOMNIUM_ABI_VERSION;

    uint32_t flags = SOMNIUM_STATUS_NONE;
    if (proxyActive_)                   flags |= SOMNIUM_STATUS_PROXY_ACTIVE;
    if (d3d11On12Device_)               flags |= SOMNIUM_STATUS_D3D11ON12_READY;
    if (swapChainW_.load() > 0)         flags |= SOMNIUM_STATUS_D3D12_SWAPCHAIN_READY;
    if (ffx_.IsReady())                 flags |= SOMNIUM_STATUS_FFX_LOADER_LOADED;
    if (upscaler_.IsReady())            flags |= SOMNIUM_STATUS_FSR_UPSCALER_READY;
    if (frameGen_.IsSwapChainWrapped()) flags |= SOMNIUM_STATUS_FSR_FRAMEGEN_READY;
    if (frameGen_.IsActivelyGenerating()) flags |= SOMNIUM_STATUS_FSR_FRAMEGEN_ACTIVE;
    if (antiLag2_.IsSupported())        flags |= SOMNIUM_STATUS_ANTILAG2_SUPPORTED;
    if (antiLag2_.IsActive())           flags |= SOMNIUM_STATUS_ANTILAG2_ACTIVE;
    if (allowTearing_.load())           flags |= SOMNIUM_STATUS_ALLOW_TEARING;

    outStatus->statusFlags = flags;
    outStatus->lastErrorCode = lastErrorCode_.load(std::memory_order_relaxed);
    outStatus->swapChainWidth = swapChainW_.load(std::memory_order_relaxed);
    outStatus->swapChainHeight = swapChainH_.load(std::memory_order_relaxed);
    outStatus->swapChainFormat = swapChainFormat_.load(std::memory_order_relaxed);
    outStatus->backBufferCount = backBufferCount_.load(std::memory_order_relaxed);

    outStatus->upscaleDispatchCount = upscaleDispatchCount_.load(std::memory_order_relaxed);
    outStatus->upscaleFailureCount = upscaleFailureCount_.load(std::memory_order_relaxed);
    outStatus->frameGenPrepareCount = frameGen_.GetPrepareCount();
    outStatus->realPresentCount = frameGen_.GetRealPresentCount();
    outStatus->interpolatedPresentCount = frameGen_.GetInterpolatedPresentCount();
    outStatus->antiLag2UpdateCount = antiLag2_.GetUpdateCount();

    outStatus->lastUpscaleGpuMs = lastUpscaleGpuMs_.load(std::memory_order_relaxed);
    outStatus->effectivePresentedFps = effectivePresentedFps_.load(std::memory_order_relaxed);

    upscaler_.GetProviderVersion(
        outStatus->fsrUpscalerVersionMajor,
        outStatus->fsrUpscalerVersionMinor,
        outStatus->fsrUpscalerVersionPatch);
    frameGen_.GetProviderVersion(
        outStatus->fsrFrameGenVersionMajor,
        outStatus->fsrFrameGenVersionMinor,
        outStatus->fsrFrameGenVersionPatch);
    return 0;
}

int32_t SomniumRuntime::GetJitterPhaseCount(uint32_t renderW, uint32_t displayW, int32_t* outPhases)
{
    if (!outPhases)
        return -1;
    int32_t phases = 8;
    if (upscaler_.GetJitterPhaseCount(renderW, displayW, phases))
    {
        *outPhases = phases;
        return 0;
    }
    if (renderW > 0 && displayW > 0)
    {
        float ratio = static_cast<float>(displayW) / static_cast<float>(renderW);
        *outPhases = std::max(8, static_cast<int32_t>(std::ceil(8.0f * ratio * ratio)));
        return 0;
    }
    *outPhases = 8;
    return 1;
}

int32_t SomniumRuntime::GetJitterOffset(int32_t index, int32_t phaseCount, float* outX, float* outY)
{
    if (!outX || !outY)
        return -1;
    if (upscaler_.GetJitterOffset(index, phaseCount, *outX, *outY))
        return 0;
    return 1;
}

int32_t SomniumRuntime::SubmitFrame(const SomniumFrameSubmission* submission)
{
    if (!submission || submission->structSize != sizeof(SomniumFrameSubmission) || submission->abiVersion != SOMNIUM_ABI_VERSION)
    {
        lastErrorCode_.store(-2, std::memory_order_relaxed);
        return -2;
    }

    if (!d3d11On12Device_ || !realD3D11Context_)
    {
        lastErrorCode_.store(-3, std::memory_order_relaxed);
        return -3;
    }

    bool ok = true;

    // 1. Run FSR 3.1.x / 4.x Super Resolution if input+output textures are supplied
    if (submission->colorInputTexture && submission->upscaleOutputTexture)
    {
        float gpuMs = 0.0f;
        if (upscaler_.Dispatch(realD3D11Context_.Get(), d3d11On12Device_.Get(), *submission, gpuMs))
        {
            upscaleDispatchCount_.fetch_add(1, std::memory_order_relaxed);
            lastUpscaleGpuMs_.store(gpuMs, std::memory_order_relaxed);
        }
        else
        {
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
            lastErrorCode_.store(-4, std::memory_order_relaxed);
            ok = false;
        }
    }

    // 2. Run FSR 3 Frame Generation PrepareV2 with Depth + MotionVectors + Camera basis
    if (submission->flags & SOMNIUM_FRAME_ENABLE_FRAME_GENERATION)
    {
        frameGen_.PrepareFrame(realD3D11Context_.Get(), d3d11On12Device_.Get(), *submission);
    }

    // 3. Optional HUD-less world color texture if provided directly in this submission
    if (submission->hudLessColorTexture)
    {
        frameGen_.SubmitHudLessColor(
            realD3D11Context_.Get(),
            d3d11On12Device_.Get(),
            submission->frameId,
            static_cast<ID3D11Texture2D*>(submission->hudLessColorTexture),
            submission->outputWidth,
            submission->outputHeight);
    }

    return ok ? 0 : -4;
}

int32_t SomniumRuntime::SubmitHudLessColor(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height)
{
    if (!hudLessD3D11Texture || !d3d11On12Device_ || !realD3D11Context_)
        return -1;
    frameGen_.SubmitHudLessColor(
        realD3D11Context_.Get(),
        d3d11On12Device_.Get(),
        frameId,
        static_cast<ID3D11Texture2D*>(hudLessD3D11Texture),
        width,
        height);
    return 0;
}

int32_t SomniumRuntime::AntiLag2Update(int32_t enabled, uint32_t maxFps)
{
    EnsureInitialized();
    return antiLag2_.Update(enabled != 0, maxFps) ? 0 : 1;
}

int32_t SomniumRuntime::SetFrameGenerationState(int32_t enabled, uint32_t debugFlags)
{
    EnsureInitialized();
    frameGen_.SetUserState(enabled != 0, debugFlags);
    return 0;
}

void SomniumRuntime::Shutdown()
{
    LogInfo("SomniumRuntime shutting down...");
    frameGen_.Shutdown();
    upscaler_.Shutdown();
    antiLag2_.Shutdown();
    d3d11On12Device_.Reset();
    realD3D11Context_.Reset();
    realD3D11Device_.Reset();
    d3d12Queue_.Reset();
    d3d12Device_.Reset();
    UnloadFidelityFxRuntime(ffx_);
}

} // namespace somnium
