#include "somnium_internal.h"

#include <d3d11_4.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace somnium {

namespace {

// The game creates its swap chain before BepInEx runs. Read only the two
// relevant switches from the profile that supplied this DLL. Never persist
// a second copy of the settings, or use a different profile's configuration.
bool WantsFrameGenerationAtStartup(const std::wstring& nativeDir)
{
    namespace fs = std::filesystem;
    fs::path root(nativeDir);
    if (!root.is_absolute()) return true;
    while (root.has_relative_path())
    {
        if (_wcsicmp(root.filename().c_str(), L"plugins") == 0 &&
            _wcsicmp(root.parent_path().filename().c_str(), L"BepInEx") == 0)
            break;
        root = root.parent_path();
    }
    if (!root.has_relative_path()) return true;

    std::ifstream input(root.parent_path() / L"config" / L"com.auuueser.somnium.cfg", std::ios::binary);
    if (!input) return true; // Fresh install: match SomniumConfig defaults.
    bool enabled = true, fg = true;
    bool* setting = nullptr;
    std::string line;
    while (std::getline(input, line))
    {
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#' || line[first] == ';') continue;
        line.erase(0, first);
        line.erase(line.find_last_not_of(" \t\r") + 1);
        if (line.empty()) continue;
        if (line.front() == '[')
        {
            setting = line == "[General]" ? &enabled : line == "[FrameGeneration]" ? &fg : nullptr;
            continue;
        }
        if (!setting) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos || eq == 0 ||
            line.substr(0, line.find_last_not_of(" \t", eq - 1) + 1) != "Enabled") continue;
        const auto value = line.find_first_not_of(" \t", eq + 1);
        if (value == std::string::npos) continue;
        const char* s = line.c_str() + value;
        if (_stricmp(s, "false") == 0) *setting = false;
        if (_stricmp(s, "true") == 0) *setting = true;
    }
    return enabled && fg;
}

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
        if (hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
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
        if (hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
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

bool IsEnvEnabled(const wchar_t* name)
{
    wchar_t buf[8]{};
    return GetEnvironmentVariableW(name, buf, 8) > 0 && buf[0] == L'1';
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

void SomniumRuntime::LoadNativeConfig(const std::wstring& nativeDir)
{
    std::wstring iniPath = nativeDir + L"\\somnium_native.ini";
    DWORD attr = GetFileAttributesW(iniPath.c_str());
    const bool hasIni = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0);

    bool useD3D11On12 = false;
    bool enableSwapChainProxy = true;
    bool enableFrameGenSwapChain = true;
    bool allowTearing = true;
    bool enableAntiLag2 = true;
    bool enableHudLess = true;
    bool syncGpuEachFrame = false;
    bool d3d12Debug = false;

    if (hasIni)
    {
        useD3D11On12            = GetPrivateProfileIntW(L"SomniumNative", L"UseD3D11On12", 0, iniPath.c_str()) != 0;
        enableSwapChainProxy    = GetPrivateProfileIntW(L"SomniumNative", L"EnableSwapChainProxy", 1, iniPath.c_str()) != 0;
        enableFrameGenSwapChain = GetPrivateProfileIntW(L"SomniumNative", L"EnableFrameGenSwapChain", 1, iniPath.c_str()) != 0;
        allowTearing            = GetPrivateProfileIntW(L"SomniumNative", L"AllowTearing", 1, iniPath.c_str()) != 0;
        enableAntiLag2          = GetPrivateProfileIntW(L"SomniumNative", L"EnableAntiLag2", 1, iniPath.c_str()) != 0;
        enableHudLess           = GetPrivateProfileIntW(L"SomniumNative", L"EnableHudLess", 1, iniPath.c_str()) != 0;
        syncGpuEachFrame        = GetPrivateProfileIntW(L"SomniumNative", L"SyncGpuEachFrame", 0, iniPath.c_str()) != 0;
        d3d12Debug              = GetPrivateProfileIntW(L"SomniumNative", L"D3D12DebugLayer", 0, iniPath.c_str()) != 0;
    }

    // Environment variables always override INI for CLI/smoke/bisection workflows
    if (IsEnvEnabled(L"SOMNIUM_USE_D3D11ON12"))          useD3D11On12 = true;
    if (IsEnvEnabled(L"SOMNIUM_D3D12_DEBUG"))            d3d12Debug = true;
    if (IsEnvEnabled(L"SOMNIUM_DISABLE_SWAPCHAIN_PROXY")) enableSwapChainProxy = false;
    if (IsEnvEnabled(L"SOMNIUM_BYPASS_FG_SWAPCHAIN"))    enableFrameGenSwapChain = false;
    if (IsEnvEnabled(L"SOMNIUM_DISABLE_TEARING"))        allowTearing = false;
    if (IsEnvEnabled(L"SOMNIUM_DISABLE_ANTILAG2"))       enableAntiLag2 = false;
    if (IsEnvEnabled(L"SOMNIUM_DISABLE_HUDLESS"))        enableHudLess = false;
    if (IsEnvEnabled(L"SOMNIUM_SYNC_GPU"))               syncGpuEachFrame = true;

    if (enableSwapChainProxy && !useD3D11On12 && !WantsFrameGenerationAtStartup(nativeDir))
    {
        directStartForSettings_ = true;
        enableSwapChainProxy = false;
        LogInfo("Somnium or frame generation disabled in this profile: using native DX11 presentation for this session.");
    }

    useD3D11On12_          = useD3D11On12;
    d3d12DebugRequested_   = d3d12Debug;
    disableSwapChainProxy_ = !enableSwapChainProxy;
    bypassFgSwapChain_     = !enableFrameGenSwapChain;
    disableTearing_        = !allowTearing;
    enableAntiLag2_        = enableAntiLag2;
    enableHudLess_         = enableHudLess;
    forceSyncGpu_          = syncGpuEachFrame;

    LogInfo("Native config (%s): UseD3D11On12=%d SwapChainProxy=%d FGSwapChain=%d AllowTearing=%d AntiLag2=%d HudLess=%d SyncGpu=%d D3D12Debug=%d",
        hasIni ? "somnium_native.ini" : "defaults",
        useD3D11On12 ? 1 : 0,
        enableSwapChainProxy ? 1 : 0,
        enableFrameGenSwapChain ? 1 : 0,
        allowTearing ? 1 : 0,
        enableAntiLag2 ? 1 : 0,
        enableHudLess ? 1 : 0,
        syncGpuEachFrame ? 1 : 0,
        d3d12Debug ? 1 : 0);
}

bool SomniumRuntime::CheckFsrDevice(HRESULT result, ID3D12Device* device)
{
    // A failed query is inconclusive. Only reject an explicit unsupported result.
    bool unsupported = result == DXGI_ERROR_UNSUPPORTED;
    if (SUCCEEDED(result) && device)
    {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{ D3D_SHADER_MODEL_6_2 };
        unsupported = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            sm.HighestShaderModel < D3D_SHADER_MODEL_6_2;
    }
    if (unsupported)
    {
        unsupportedDevice_.store(true);
        ReportRenderFailure(-5);
        LogWarn("DirectX 12 with Shader Model 6.2 unavailable. Keeping native game rendering.");
    }
    return !unsupported;
}

void SomniumRuntime::EnsureInitialized()
{
    std::lock_guard<std::mutex> lock(initMutex_);
    if (initialized_)
        return;

    std::wstring nativeDir = GetNativeModuleDirectory();
    InitLogging(nativeDir);
    LogInfo("Somnium.Native initializing (ABI v%u)...", SOMNIUM_ABI_VERSION);
    LoadNativeConfig(nativeDir);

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

    // Only intercept the main hardware device (not NULL probe calls with ppDevice==nullptr or WARP/reference)
    if (!ffx_.IsReady() || !ppDevice || !pfnSysCreate || (DriverType != D3D_DRIVER_TYPE_HARDWARE && DriverType != D3D_DRIVER_TYPE_UNKNOWN))
    {
        return pfnSysCreate
            ? pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext)
            : E_FAIL;
    }

    // If we already initialized the primary device, pass secondary probe devices straight to system D3D11
    if (realD3D11Device_ || d3d12Device_)
    {
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    }

    // DEFAULT MODE (UseD3D11On12=0): 100% pure native System32\d3d11.dll + isolated Sidecar DX12 + Shared NT Textures/Fences!
    // Avoids D3D11On12 translating Unity HDRP 14 (which causes desktop-spilling corruption on RX 7900 XTX),
    // while still hooking DXGI SwapChain creation for real 2x AMD FSR 3 Frame Generation.
    if (!useD3D11On12_)
    {
        D3D_FEATURE_LEVEL chosenFl = D3D_FEATURE_LEVEL_11_0;
        ComPtr<ID3D11Device> dev11;
        ComPtr<ID3D11DeviceContext> ctx11;
        HRESULT hr = pfnSysCreate(
            pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            &dev11, &chosenFl, &ctx11);
        if (FAILED(hr) || !dev11)
        {
            return hr;
        }

        if (!ctx11)
            dev11->GetImmediateContext(&ctx11);

        if (ctx11)
        {
            ComPtr<ID3D11Multithread> mt;
            if (SUCCEEDED(ctx11.As(&mt)) && mt)
            {
                mt->SetMultithreadProtected(TRUE);
            }
        }

        realD3D11Device_ = dev11;
        realD3D11Context_ = ctx11;
        proxyActive_ = true;

        bool sidecarOk = false;
        {
            std::lock_guard<std::mutex> lock(submitMutex_);
            sidecarOk = EnsureDx11SidecarReady(dev11.Get(), ctx11.Get());
        }

        if (!sidecarOk) ReportRenderFailure(-5);
        if (sidecarOk && !disableSwapChainProxy_)
        {
            if (pAdapter)
            {
                ComPtr<IDXGIFactory2> adapterFactory2;
                if (SUCCEEDED(pAdapter->GetParent(IID_PPV_ARGS(&adapterFactory2))) && adapterFactory2)
                    InstallDxgiFactoryHooks(adapterFactory2.Get());
            }
            ComPtr<IDXGIDevice> dxgiDev;
            if (SUCCEEDED(dev11.As(&dxgiDev)) && dxgiDev)
            {
                ComPtr<IDXGIAdapter> devAdapter;
                if (SUCCEEDED(dxgiDev->GetAdapter(&devAdapter)) && devAdapter)
                {
                    ComPtr<IDXGIFactory2> devFactory2;
                    if (SUCCEEDED(devAdapter->GetParent(IID_PPV_ARGS(&devFactory2))) && devFactory2)
                        InstallDxgiFactoryHooks(devFactory2.Get());
                }
            }
            ComPtr<IDXGIFactory2> freshFactory2;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&freshFactory2))) && freshFactory2)
                InstallDxgiFactoryHooks(freshFactory2.Get());
        }
        else if (disableSwapChainProxy_)
        {
            LogInfo("DXGI SwapChain proxy hooks DISABLED via config (Native DX11 + Sidecar DX12 SR-only mode).");
        }

        LogInfo("Native DX11 + Sidecar DX12 active (ZERO D3D11On12)! FeatureLevel=0x%X SidecarReady=%d",
            static_cast<unsigned>(chosenFl), sidecarOk ? 1 : 0);

        *ppDevice = dev11.Detach();
        if (ppImmediateContext)
            *ppImmediateContext = ctx11.Detach();
        if (pFeatureLevel)
            *pFeatureLevel = chosenFl;

        SetLastMessage(sidecarOk
            ? "Somnium Native DX11 + Sidecar DX12 active (ZERO D3D11On12)"
            : "Somnium Native DX11 active (Sidecar DX12 unavailable)");
        return S_OK;
    }

    if (!pfnCreate11On12)
    {
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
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

    // 2. Create real ID3D12Device (optionally with D3D12 Debug Layer from somnium_native.ini or SOMNIUM_D3D12_DEBUG=1)
    bool debugLayerActive = false;
    if (d3d12DebugRequested_)
    {
        ComPtr<ID3D12Debug> debugCtrl;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugCtrl))) && debugCtrl)
        {
            debugCtrl->EnableDebugLayer();
            debugLayerActive = true;
            LogInfo("D3D12 Debug Layer ENABLED.");
        }
        else
        {
            LogWarn("D3D12 Debug Layer requested, but D3D12GetDebugInterface failed (Graphics Tools not installed?).");
        }
    }
    d3d12DebugEnabled_ = debugLayerActive;

    ComPtr<ID3D12Device> dev12;
    HRESULT hr = D3D12CreateDevice(chosenAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12));
    if (!CheckFsrDevice(hr, dev12.Get()))
        return pfnSysCreate(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr) && dev12 && debugLayerActive)
    {
        ComPtr<ID3D12InfoQueue1> iq1;
        if (SUCCEEDED(dev12.As(&iq1)) && iq1)
        {
            DWORD cookie = 0;
            iq1->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR desc, void*) {
                    if (sev <= D3D12_MESSAGE_SEVERITY_ERROR)
                    {
                        LogError("[D3D12-DEBUG sev=%d id=%d] %s", static_cast<int>(sev), static_cast<int>(id), desc ? desc : "");
                    }
                    else if (sev == D3D12_MESSAGE_SEVERITY_WARNING)
                    {
                        LogWarn("[D3D12-DEBUG sev=%d id=%d] %s", static_cast<int>(sev), static_cast<int>(id), desc ? desc : "");
                    }
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE,
                nullptr,
                &cookie);
        }
        else if (SUCCEEDED(dev12.As(&infoQueue_)) && infoQueue_)
        {
            LogInfo("D3D12 InfoQueue1 unavailable; using ID3D12InfoQueue polling fallback.");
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

    // CRITICAL (proven in LCFSR): Enable D3D11 multithread critical section BEFORE returning context to Unity
    // so Unity render thread + plugin events + SwapChain Present never corrupt D3D11On12's internal command stream.
    if (ctx11)
    {
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(ctx11.As(&mt)) && mt)
        {
            mt->SetMultithreadProtected(TRUE);
            LogInfo("Enabled ID3D11Multithread protection on D3D11On12 immediate context.");
        }
    }

    // Store bridged objects
    d3d12Device_ = dev12;
    d3d12Queue_ = queue12;
    realD3D11Device_ = dev11;
    realD3D11Context_ = ctx11;
    d3d11On12Device_ = dev11On12;
    proxyActive_ = true;

    LogInfo("D3D11On12 bridge active! FeatureLevel=0x%X", static_cast<unsigned>(chosenFl));

    // 5. Initialize Anti-Lag 2 DX12 (if enabled), FSR Upscaler, and FSR FrameGen engines
    if (enableAntiLag2_)
    {
        antiLag2_.Initialize(d3d12Device_.Get());
    }
    else
    {
        LogInfo("AMD Anti-Lag 2 DX12 disabled via native config.");
    }
    upscaler_.Initialize(d3d12Device_.Get(), d3d12Queue_.Get(), &ffx_);
    frameGen_.Initialize(d3d12Device_.Get(), d3d12Queue_.Get(), &ffx_, &antiLag2_);

    // 6. Hook DXGI Factory SwapChain creation so Unity's swapchain runs on our DX12 queue + FSR 3 FG SwapChain
    if (!disableSwapChainProxy_)
    {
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
    }
    else
    {
        LogInfo("DXGI SwapChain proxy hooks DISABLED via SOMNIUM_DISABLE_SWAPCHAIN_PROXY=1 (pure D3D11On12 SwapChain mode).");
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
        if (ffx_.IsReady() && !RenderError() && !disableSwapChainProxy_ &&
            SameComIdentity(dev.Get(), realD3D11Device_.Get()))
            hr = CreateProxiedSwapChainLegacy(factory2.Get(), &localDesc, ppSwapChain);
        else
            hr = E_FAIL;
        if (FAILED(hr))
        {
            hr = g_origCreateSwapChain
                ? g_origCreateSwapChain(factory2.Get(), dev.Get(), &localDesc, ppSwapChain)
                : factory2->CreateSwapChain(dev.Get(), &localDesc, ppSwapChain);
        }
        if (FAILED(hr))
            return hr;
    }

    if (ppDevice)
        *ppDevice = dev.Detach();
    if (ppImmediateContext)
        *ppImmediateContext = ctx.Detach();
    return S_OK;
}

ULONG SomniumRuntime::DropSwapChainReference(std::atomic<ULONG>& references)
{
    // Serialize the last Release with the extra AddRef on a mode change.
    std::lock_guard<std::mutex> lock(primaryMutex_);
    ULONG count = references.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!count)
    {
        primaryWindow_ = nullptr;
        primaryChain_ = nullptr;
    }
    return count;
}

HRESULT SomniumRuntime::CreateProxiedSwapChainForHwnd(
    IDXGIFactory2* realFactory,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** outSwapChain)
{
    if (RenderError() || !realFactory || !desc || !outSwapChain || !d3d12Queue_)
        return E_INVALIDARG;

    // Unity keeps a second, single-buffer sRGB chain for exclusive mode.
    // Reuse the primary output for that request only. Independent windows
    // and capture surfaces must never take over the frame generation engine.
    if (primarySwapChainClaimed_.exchange(true))
    {
        std::lock_guard<std::mutex> lock(primaryMutex_);
        if (primaryChain_ && hwnd == primaryWindow_ && fullscreenDesc && !restrictToOutput &&
            desc->SwapEffect == DXGI_SWAP_EFFECT_DISCARD && desc->BufferCount == 1 &&
            desc->Flags == DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH &&
            desc->BufferUsage == (DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT) &&
            desc->SampleDesc.Count == 1 && !desc->Stereo &&
            desc->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
            swapChainFormat_.load() == DXGI_FORMAT_R8G8B8A8_UNORM &&
            desc->Width == swapChainW_.load() && desc->Height == swapChainH_.load())
        {
            primaryChain_->AddRef();
            *outSwapChain = primaryChain_;
            LogInfo("Unity exclusive mode reusing the frame generation swap chain.");
            return S_OK;
        }
        LogInfo("Secondary swap chain left on DX11, preserving the primary output.");
        return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    }
    struct Claim
    {
        SomniumRuntime* runtime;
        ~Claim() { if (runtime) runtime->ReleasePrimarySwapChain(); }
    } claim{this};

    const bool allowTearing = !disableTearing_ && QueryAllowTearing(realFactory);

    DXGI_SWAP_CHAIN_DESC1 dx12Desc = *desc;
    dx12Desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    dx12Desc.BufferCount = std::max(dx12Desc.BufferCount, 3u);
    dx12Desc.SampleDesc.Count = 1;
    dx12Desc.SampleDesc.Quality = 0;
    dx12Desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Strip non-flip-compatible flags and optionally add ALLOW_TEARING
    dx12Desc.Flags &= ~(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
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
    bool fgWrapped = false;
    if (!bypassFgSwapChain_)
    {
        fgWrapped = frameGen_.CreateSwapChainForHwnd(realFactory, hwnd, &dx12Desc, fullscreenDesc, innerSc4);
    }
    else
    {
        LogInfo("Bypassing FSR 3 FG SwapChain via SOMNIUM_BYPASS_FG_SWAPCHAIN=1.");
    }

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
    const bool effectiveAllowTearing = (dx12Desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

    ComPtr<IDXGISwapChain4> proxySc;
    HRESULT hr = CreateSomniumSwapChainProxy(this, innerSc4, dx12Desc, effectiveAllowTearing, &proxySc);
    if (FAILED(hr))
    {
        ReportRenderFailure(-5);
        if (fgWrapped) frameGen_.Shutdown();
        return hr;
    }

    if (fgWrapped)
    {
        std::lock_guard<std::mutex> lock(primaryMutex_);
        primaryWindow_ = hwnd;
        primaryChain_ = proxySc.Get();
    }
    claim.runtime = nullptr; // The proxy owns the claim until its final Release.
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

    const uint64_t totalPresents =
        frameGen_.GetRealPresentCount() + frameGen_.GetInterpolatedPresentCount();

    std::lock_guard<std::mutex> lock(fpsMutex_);
    if (fpsWindowStartQpc_ == 0)
    {
        fpsWindowStartQpc_ = now.QuadPart;
        fpsWindowStartTotalPresents_ = totalPresents;
        return;
    }

    double elapsedSec = static_cast<double>(now.QuadPart - fpsWindowStartQpc_) / static_cast<double>(qpcFreq_);
    if (elapsedSec >= 0.5)
    {
        const uint64_t deltaPresents = (totalPresents >= fpsWindowStartTotalPresents_)
            ? (totalPresents - fpsWindowStartTotalPresents_)
            : 0;
        effectivePresentedFps_.store(static_cast<float>(static_cast<double>(deltaPresents) / elapsedSec), std::memory_order_relaxed);
        fpsWindowStartQpc_ = now.QuadPart;
        fpsWindowStartTotalPresents_ = totalPresents;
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

    uint32_t flags = upscaler_.CompatibilityFlags();
    if (directStartForSettings_)         flags |= SOMNIUM_STATUS_FG_DIRECT_START;
    if (unsupportedDevice_.load())      flags |= SOMNIUM_STATUS_FSR_DEVICE_UNSUPPORTED;
    if (frameGen_.IsUnsupported())      flags |= SOMNIUM_STATUS_FG_UNSUPPORTED;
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

bool SomniumRuntime::EnsureSubmitCommandObjects()
{
    if (!d3d12Device_ || !d3d12Queue_)
        return false;
    if (submitAllocators_[0] && submitCmdList_ && submitFence_ && submitFenceEvent_)
        return true;

    for (uint32_t i = 0; i < kSubmitRingSize; ++i)
    {
        HRESULT hr = d3d12Device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&submitAllocators_[i]));
        if (FAILED(hr))
        {
            LogError("SomniumRuntime: CreateCommandAllocator[%u] failed hr=0x%08X", i, static_cast<unsigned>(hr));
            return false;
        }
        submitFenceVals_[i] = 0;
    }

    HRESULT hr = d3d12Device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, submitAllocators_[0].Get(), nullptr, IID_PPV_ARGS(&submitCmdList_));
    if (FAILED(hr))
    {
        LogError("SomniumRuntime: CreateCommandList failed hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }
    if (FAILED(submitCmdList_->Close())) return false;

    hr = d3d12Device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&submitFence_));
    if (FAILED(hr))
    {
        LogError("SomniumRuntime: CreateFence failed hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }

    submitFenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return submitFenceEvent_ != nullptr;
}

bool SomniumRuntime::WaitSubmitGpuIdle()
{
    return WaitForQueue(d3d12Queue_.Get(), submitFence_.Get(), submitFenceEvent_, submitFenceValue_, __FUNCTION__);
}

namespace {
// RAII batch unwrapper: deduplicates D3D11 resource pointers and guarantees ReturnUnderlyingResource
// is called exactly once per unique unwrapped resource, even on early error exits.
class ScopedUnwrappedBatch
{
public:
    ScopedUnwrappedBatch(ID3D11On12Device2* dev2, ID3D12CommandQueue* queue)
        : dev2_(dev2), queue_(queue) {}

    ~ScopedUnwrappedBatch()
    {
        if (!returned_)
            ReturnAll(nullptr, 0);
    }

    HRESULT Unwrap(void* rawD3D11Ptr, ID3D12Resource** outRes)
    {
        if (!outRes)
            return E_INVALIDARG;
        *outRes = nullptr;
        if (!rawD3D11Ptr || !dev2_ || !queue_)
            return E_INVALIDARG;

        auto* d3d11Res = static_cast<ID3D11Resource*>(rawD3D11Ptr);
        for (uint32_t i = 0; i < count_; ++i)
        {
            if (d3d11List_[i] == d3d11Res)
            {
                *outRes = d3d12List_[i].Get();
                return S_OK;
            }
        }

        if (count_ >= kMaxEntries)
            return E_OUTOFMEMORY;

        ComPtr<ID3D12Resource> res12;
        HRESULT hr = dev2_->UnwrapUnderlyingResource(d3d11Res, queue_, IID_PPV_ARGS(&res12));
        if (FAILED(hr) || !res12)
            return FAILED(hr) ? hr : E_FAIL;

        d3d11List_[count_] = d3d11Res;
        d3d12List_[count_] = res12;
        *outRes = res12.Get();
        ++count_;
        return S_OK;
    }

    void ReturnAll(ID3D12Fence* fence, uint64_t signalVal)
    {
        if (returned_)
            return;
        returned_ = true;
        if (!dev2_)
            return;

        ID3D12Fence* fences[1] = { fence };
        UINT64 values[1] = { signalVal };
        for (uint32_t i = 0; i < count_; ++i)
        {
            if (fence && signalVal > 0)
                dev2_->ReturnUnderlyingResource(d3d11List_[i], 1, values, fences);
            else
                dev2_->ReturnUnderlyingResource(d3d11List_[i], 0, nullptr, nullptr);
        }
    }

private:
    static constexpr uint32_t kMaxEntries = 8;
    ID3D11On12Device2* dev2_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D11Resource* d3d11List_[kMaxEntries]{};
    ComPtr<ID3D12Resource> d3d12List_[kMaxEntries];
    uint32_t count_ = 0;
    bool returned_ = false;
};
} // namespace

int32_t SomniumRuntime::SubmitFrame(const SomniumFrameSubmission* submission)
{
    if (RenderError()) return RenderError();
    if (!submission || submission->structSize != sizeof(SomniumFrameSubmission) || submission->abiVersion != SOMNIUM_ABI_VERSION)
    {
        ReportRenderFailure(-2);
        return -2;
    }

    if (!d3d11On12Device_ || !realD3D11Context_)
    {
        // OptiScaler-style Native DX11 + Sidecar DX12 shared-texture/fence path (ZERO D3D11On12!)
        const int32_t result = SubmitFrameViaDx11Sidecar(submission);
        if (result < 0) ReportRenderFailure(result);
        return result;
    }

    const bool wantUpscale =
        submission->colorInputTexture != nullptr &&
        submission->upscaleOutputTexture != nullptr;
    const bool wantAutoReactive =
        wantUpscale &&
        ((submission->flags & SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE) != 0) &&
        submission->opaqueOnlyTexture != nullptr;

    bool upscalePrepared = false;
    bool upscaleFailed = false;
    if (wantUpscale)
    {
        if (submission->depthInputTexture && submission->motionVectorTexture &&
            upscaler_.PrepareForDispatch(*submission, wantAutoReactive))
        {
            upscalePrepared = true;
        }
        else
        {
            upscaleFailed = true;
        }
    }

    uint64_t targetFgFrameId = 0;
    const bool fgPrepared = frameGen_.BeginPrepareFrame(*submission, targetFgFrameId);

    if (RenderError()) return RenderError();
    bool ok = !upscaleFailed;

    // Combined single-unwrap, single-flush, single-command-list GPU submission for FSR 3.1.x Upscaler + FSR 3 FG PrepareV2!
    if (upscalePrepared || fgPrepared)
    {
        std::lock_guard<std::mutex> lock(submitMutex_);

        ComPtr<ID3D11On12Device2> dev2;
        if (!EnsureSubmitCommandObjects() || FAILED(d3d11On12Device_->QueryInterface(IID_PPV_ARGS(&dev2))) || !dev2)
        {
            if (upscalePrepared)
            {
                upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
                ReportRenderFailure(-4);
                ok = false;
            }
        }
        else
        {
            LARGE_INTEGER t0{}, t1{}, freq{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);

            // Flush D3D11 BEFORE unwrap (submits preceding Unity CopyTexture draws),
            // then UnwrapUnderlyingResource, then Flush AFTER unwrap (submits D3D11On12 -> COMMON barriers),
            // matching LCFSR's exact proven interop pattern.
            realD3D11Context_->Flush();

            ScopedUnwrappedBatch batch(dev2.Get(), d3d12Queue_.Get());
            ID3D12Resource* colorRes = nullptr;
            ID3D12Resource* depthRes = nullptr;
            ID3D12Resource* mvRes = nullptr;
            ID3D12Resource* outputRes = nullptr;
            ID3D12Resource* opaqueRes = nullptr;

            bool unwrapOk = true;
            if (FAILED(batch.Unwrap(submission->depthInputTexture, &depthRes)) ||
                FAILED(batch.Unwrap(submission->motionVectorTexture, &mvRes)))
            {
                unwrapOk = false;
            }
            if (unwrapOk && upscalePrepared)
            {
                if (FAILED(batch.Unwrap(submission->colorInputTexture, &colorRes)) ||
                    FAILED(batch.Unwrap(submission->upscaleOutputTexture, &outputRes)))
                {
                    unwrapOk = false;
                }
                if (unwrapOk && wantAutoReactive)
                {
                    if (FAILED(batch.Unwrap(submission->opaqueOnlyTexture, &opaqueRes)))
                        opaqueRes = nullptr;
                }
            }

            // CRITICAL: Flush D3D11On12 AFTER UnwrapUnderlyingResource!
            // UnwrapUnderlyingResource records the D3D12 state transitions (COPY_DEST/DEPTH_WRITE/RENDER_TARGET -> COMMON)
            // onto D3D11On12's internal command list; flushing AFTER unwrap submits those barriers + prior Unity draws
            // to d3d12Queue_ BEFORE our FSR D3D12 command list executes!
            realD3D11Context_->Flush();

            if (!unwrapOk)
            {
                LogError("SomniumRuntime: failed to unwrap one or more Unity D3D11 textures to D3D12.");
                if (upscalePrepared)
                {
                    upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
                    ReportRenderFailure(-4);
                    ok = false;
                }
                // ScopedUnwrappedBatch destructor returns any already-unwrapped resources cleanly
            }
            else
            {
                if (!loggedFirstResourceDescs_)
                {
                    loggedFirstResourceDescs_ = true;
                    auto logDesc = [](const char* label, ID3D12Resource* r) {
                        if (!r) return;
                        D3D12_RESOURCE_DESC d = r->GetDesc();
                        LogInfo("  Unwrapped %s: %llux%u arr=%u mips=%u fmt=%u flags=0x%X",
                            label, static_cast<unsigned long long>(d.Width), d.Height,
                            d.DepthOrArraySize, d.MipLevels, static_cast<unsigned>(d.Format),
                            static_cast<unsigned>(d.Flags));
                    };
                    logDesc("color", colorRes);
                    logDesc("depth", depthRes);
                    logDesc("mv", mvRes);
                    logDesc("output", outputRes);
                    logDesc("opaque", opaqueRes);
                }

                // Wait ONLY if this ring slot from 3 frames ago is still executing on the GPU
                const uint32_t slot = submitRingSlot_;
                submitRingSlot_ = (submitRingSlot_ + 1) % kSubmitRingSize;
                if (!CheckGpu(FenceReached(submitFence_.Get(), submitFenceEvent_, submitFenceVals_[slot]) &&
                    SUCCEEDED(submitAllocators_[slot]->Reset()) &&
                    SUCCEEDED(submitCmdList_->Reset(submitAllocators_[slot].Get(), nullptr)), __FUNCTION__))
                    return -6;

                // Explicitly transition all unwrapped resources COMMON -> COMPUTE_READ / UNORDERED_ACCESS
                // (matches proven LCFSR RX 7900 XTX barrier contract — never relies on FFX COMMON implicit transitions)
                D3D12_RESOURCE_BARRIER preBarriers[6]{};
                UINT preCount = 0;
                auto addBarrier = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
                    if (!res) return;
                    for (UINT i = 0; i < preCount; ++i)
                    {
                        if (preBarriers[i].Transition.pResource == res)
                            return; // deduplicate
                    }
                    D3D12_RESOURCE_BARRIER& b = preBarriers[preCount++];
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = res;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = before;
                    b.Transition.StateAfter = after;
                };

                addBarrier(depthRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                addBarrier(mvRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (upscalePrepared)
                {
                    addBarrier(colorRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    addBarrier(outputRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (opaqueRes)
                        addBarrier(opaqueRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                if (preCount > 0)
                    submitCmdList_->ResourceBarrier(preCount, preBarriers);

                bool recordedAny = false;
                bool upscaleRecorded = false;
                if (upscalePrepared)
                {
                    upscaleRecorded = upscaler_.RecordDispatch(
                        submitCmdList_.Get(), *submission,
                        colorRes, depthRes, mvRes, outputRes, opaqueRes);
                    if (upscaleRecorded)
                        recordedAny = true;
                    else
                    {
                        upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
                        ReportRenderFailure(-4);
                        ok = false;
                    }
                }

                bool fgRecorded = false;
                if (fgPrepared)
                {
                    fgRecorded = frameGen_.RecordPrepareFrame(
                        submitCmdList_.Get(), *submission,
                        targetFgFrameId, depthRes, mvRes);
                    if (fgRecorded)
                        recordedAny = true;
                }

                // Transition every unwrapped resource cleanly BACK to COMMON before ReturnUnderlyingResource
                if (recordedAny && preCount > 0)
                {
                    if (upscaleRecorded && outputRes)
                    {
                        D3D12_RESOURCE_BARRIER uavBarrier{};
                        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        uavBarrier.UAV.pResource = outputRes;
                        submitCmdList_->ResourceBarrier(1, &uavBarrier);
                    }
                    D3D12_RESOURCE_BARRIER postBarriers[6]{};
                    for (UINT i = 0; i < preCount; ++i)
                    {
                        postBarriers[i] = preBarriers[i];
                        std::swap(postBarriers[i].Transition.StateBefore, postBarriers[i].Transition.StateAfter);
                    }
                    submitCmdList_->ResourceBarrier(preCount, postBarriers);
                }

                if (!CheckGpu(SUCCEEDED(submitCmdList_->Close()), __FUNCTION__)) return -6;

                if (recordedAny)
                {
                    ID3D12CommandList* lists[] = { submitCmdList_.Get() };
                    d3d12Queue_->ExecuteCommandLists(1, lists);

                    const uint64_t signalVal = ++submitFenceValue_;
                    HRESULT sigHr = d3d12Queue_->Signal(submitFence_.Get(), signalVal);
                    submitFenceVals_[slot] = SUCCEEDED(sigHr) ? signalVal : UINT64_MAX;
                    if (FAILED(sigHr)) WaitSubmitGpuIdle();
                    batch.ReturnAll(SUCCEEDED(sigHr) ? submitFence_.Get() : nullptr, signalVal);
                    if (!CheckGpu(SUCCEEDED(sigHr) && (!forceSyncGpu_ ||
                        FenceReached(submitFence_.Get(), submitFenceEvent_, signalVal)), __FUNCTION__))
                        return -6;

                    if (upscaleRecorded)
                    {
                        upscaleDispatchCount_.fetch_add(1, std::memory_order_relaxed);
                        QueryPerformanceCounter(&t1);
                        float gpuMs = static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart));
                        lastUpscaleGpuMs_.store(gpuMs, std::memory_order_relaxed);
                    }
                    if (fgPrepared)
                    {
                        frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, fgRecorded);
                    }
                }
                else
                {
                    batch.ReturnAll(nullptr, 0);
                }
                DrainD3D12InfoQueue("SubmitFrame");
            }
        }
    }
    else if (upscaleFailed)
    {
        upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
        ReportRenderFailure(-4);
    }

    // Optional HUD-less world color texture if provided directly in this submission
    if (enableHudLess_ && submission->hudLessColorTexture)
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
    if (!enableHudLess_)
        return 0;
    if (RenderError()) return RenderError();
    if (!hudLessD3D11Texture)
        return -1;
    if (!d3d11On12Device_ || !realD3D11Context_)
        return SubmitHudLessViaDx11Sidecar(frameId, hudLessD3D11Texture, width, height);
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

void SomniumRuntime::DrainD3D12InfoQueue(const char* tag)
{
    if (d3d12Device_)
    {
        HRESULT removed = d3d12Device_->GetDeviceRemovedReason();
        if (FAILED(removed))
        {
            LogError("[%s] D3D12 DEVICE REMOVED! reason=0x%08X", tag ? tag : "D3D12", static_cast<unsigned>(removed));
        }
    }

    if (!infoQueue_)
        return;

    const UINT64 count = infoQueue_->GetNumStoredMessagesAllowedByRetrievalFilter();
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T msgLen = 0;
        if (FAILED(infoQueue_->GetMessage(i, nullptr, &msgLen)) || msgLen == 0)
            continue;
        std::vector<uint8_t> buf(msgLen);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (SUCCEEDED(infoQueue_->GetMessage(i, msg, &msgLen)))
        {
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
            {
                LogError("[D3D12-IQ/%s sev=%d id=%d] %s",
                    tag ? tag : "D3D12", static_cast<int>(msg->Severity), static_cast<int>(msg->ID),
                    msg->pDescription ? msg->pDescription : "");
            }
            else if (msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
                     debugWarningLogCount_.fetch_add(1, std::memory_order_relaxed) < 25)
            {
                LogWarn("[D3D12-IQ/%s sev=%d id=%d] %s",
                    tag ? tag : "D3D12", static_cast<int>(msg->Severity), static_cast<int>(msg->ID),
                    msg->pDescription ? msg->pDescription : "");
            }
        }
    }
    if (count > 0)
        infoQueue_->ClearStoredMessages();
}

void SomniumRuntime::Shutdown()
{
    LogInfo("SomniumRuntime shutting down...");
    if (!WaitSubmitGpuIdle() || !frameGen_.Shutdown() || !upscaler_.Shutdown() || !ShutdownDx11Sidecar())
        return; // retain resources and runtime DLLs while the GPU may still reference them
    antiLag2_.Shutdown();
    submitCmdList_.Reset();
    for (uint32_t i = 0; i < kSubmitRingSize; ++i)
    {
        submitAllocators_[i].Reset();
        submitFenceVals_[i] = 0;
    }
    submitFence_.Reset();
    if (submitFenceEvent_)
    {
        CloseHandle(submitFenceEvent_);
        submitFenceEvent_ = nullptr;
    }
    d3d11On12Device_.Reset();
    realD3D11Context_.Reset();
    realD3D11Device_.Reset();
    d3d12Queue_.Reset();
    d3d12Device_.Reset();
    UnloadFidelityFxRuntime(ffx_);
}

} // namespace somnium
