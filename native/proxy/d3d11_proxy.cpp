#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <mutex>
#include <string>
#include <vector>

namespace {

using PfnD3D11CreateDevice = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using PfnD3D11CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using PfnD3D11On12CreateDevice = HRESULT(WINAPI*)(
    IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT,
    IUnknown* const*, UINT, UINT,
    ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);

std::mutex g_initMutex;
bool g_initialized = false;
HMODULE g_sysD3D11 = nullptr;
HMODULE g_somniumNative = nullptr;

PfnD3D11CreateDevice g_sysCreateDevice = nullptr;
PfnD3D11CreateDeviceAndSwapChain g_sysCreateDeviceAndSwapChain = nullptr;
PfnD3D11On12CreateDevice g_sys11On12CreateDevice = nullptr;

PfnD3D11CreateDevice g_somniumCreateDevice = nullptr;
PfnD3D11CreateDeviceAndSwapChain g_somniumCreateDeviceAndSwapChain = nullptr;

bool FileExistsW(const std::wstring& path)
{
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring FindSomniumNativeDllPath()
{
    // Respect explicit kill-switch
    wchar_t disableBuf[16]{};
    if (GetEnvironmentVariableW(L"SOMNIUM_DISABLE", disableBuf, 16) > 0 && disableBuf[0] == L'1')
    {
        return {};
    }

    // 1. Explicit env var override (used by smoke tests & developer overrides)
    wchar_t envPath[MAX_PATH * 2]{};
    DWORD envLen = GetEnvironmentVariableW(L"SOMNIUM_NATIVE_DLL", envPath, static_cast<DWORD>(std::size(envPath)));
    if (envLen > 0 && envLen < std::size(envPath) && FileExistsW(envPath))
    {
        return std::wstring(envPath, envLen);
    }

    // 2. Parse --doorstop-target-assembly from r2modman command line to isolate activation per profile
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring bepInExRoot;
    if (argv)
    {
        for (int i = 0; i < argc; ++i)
        {
            std::wstring arg = argv[i];
            if (_wcsicmp(arg.c_str(), L"--doorstop-target-assembly") == 0 && i + 1 < argc)
            {
                std::wstring target = argv[i + 1];
                // Strip "...\BepInEx\core\BepInEx.Preloader.dll" -> "...\BepInEx"
                size_t pos = target.rfind(L"\\BepInEx\\");
                if (pos == std::wstring::npos)
                    pos = target.rfind(L"/BepInEx/");
                if (pos != std::wstring::npos)
                {
                    bepInExRoot = target.substr(0, pos + 8);
                }
                break;
            }
        }
        LocalFree(argv);
    }

    if (!bepInExRoot.empty())
    {
        const std::vector<std::wstring> candidates = {
            bepInExRoot + L"\\plugins\\Aueser-Somnium\\native\\Somnium.Native.dll",
            bepInExRoot + L"\\plugins\\Auuueser-Somnium\\native\\Somnium.Native.dll",
            bepInExRoot + L"\\plugins\\Somnium\\native\\Somnium.Native.dll",
            bepInExRoot + L"\\plugins\\Auuueser-Somnium\\Somnium.Native.dll",
        };
        for (const auto& c : candidates)
        {
            if (FileExistsW(c))
                return c;
        }
    }

    // 3. Fallback: local BepInEx inside game folder (manual non-r2modman install)
    wchar_t exePath[MAX_PATH * 2]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (len > 0 && len < std::size(exePath))
    {
        std::wstring dir(exePath, len);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            dir = dir.substr(0, slash);

        const std::vector<std::wstring> localCandidates = {
            dir + L"\\BepInEx\\plugins\\Aueser-Somnium\\native\\Somnium.Native.dll",
            dir + L"\\BepInEx\\plugins\\Auuueser-Somnium\\native\\Somnium.Native.dll",
            dir + L"\\BepInEx\\plugins\\Somnium\\native\\Somnium.Native.dll",
        };
        for (const auto& c : localCandidates)
        {
            if (FileExistsW(c))
                return c;
        }
    }

    return {};
}

void EnsureProxyInitialized()
{
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (g_initialized)
        return;

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring sysD3D11Path = std::wstring(sysDir) + L"\\d3d11.dll";
    g_sysD3D11 = LoadLibraryW(sysD3D11Path.c_str());

    if (g_sysD3D11)
    {
        g_sysCreateDevice = reinterpret_cast<PfnD3D11CreateDevice>(GetProcAddress(g_sysD3D11, "D3D11CreateDevice"));
        g_sysCreateDeviceAndSwapChain = reinterpret_cast<PfnD3D11CreateDeviceAndSwapChain>(GetProcAddress(g_sysD3D11, "D3D11CreateDeviceAndSwapChain"));
        g_sys11On12CreateDevice = reinterpret_cast<PfnD3D11On12CreateDevice>(GetProcAddress(g_sysD3D11, "D3D11On12CreateDevice"));
    }

    std::wstring somniumPath = FindSomniumNativeDllPath();
    if (!somniumPath.empty())
    {
        g_somniumNative = LoadLibraryExW(
            somniumPath.c_str(),
            nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);

        if (g_somniumNative)
        {
            g_somniumCreateDevice = reinterpret_cast<PfnD3D11CreateDevice>(GetProcAddress(g_somniumNative, "SomniumProxy_D3D11CreateDevice"));
            g_somniumCreateDeviceAndSwapChain = reinterpret_cast<PfnD3D11CreateDeviceAndSwapChain>(GetProcAddress(g_somniumNative, "SomniumProxy_D3D11CreateDeviceAndSwapChain"));
        }
    }

    g_initialized = true;
}

} // namespace

extern "C" {

HRESULT WINAPI Proxy_D3D11CreateDevice(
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
    EnsureProxyInitialized();
    if (g_somniumCreateDevice)
    {
        return g_somniumCreateDevice(
            pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            ppDevice, pFeatureLevel, ppImmediateContext);
    }
    return g_sysCreateDevice
        ? g_sysCreateDevice(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext)
        : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11CreateDeviceAndSwapChain(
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
    EnsureProxyInitialized();
    if (g_somniumCreateDeviceAndSwapChain)
    {
        return g_somniumCreateDeviceAndSwapChain(
            pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    }
    return g_sysCreateDeviceAndSwapChain
        ? g_sysCreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext)
        : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11On12CreateDevice(
    IUnknown* pDevice,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    IUnknown* const* ppCommandQueues,
    UINT NumQueues,
    UINT NodeMask,
    ID3D11Device** ppDevice,
    ID3D11DeviceContext** ppImmediateContext,
    D3D_FEATURE_LEVEL* pChosenFeatureLevel)
{
    EnsureProxyInitialized();
    return g_sys11On12CreateDevice
        ? g_sys11On12CreateDevice(pDevice, Flags, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask, ppDevice, ppImmediateContext, pChosenFeatureLevel)
        : E_FAIL;
}

HRESULT WINAPI Proxy_CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice* dxgiDevice, void** graphicsDevice)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(IDXGIDevice*, void**);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "CreateDirect3D11DeviceFromDXGIDevice")) : nullptr;
    return fn ? fn(dxgiDevice, graphicsDevice) : E_NOTIMPL;
}

HRESULT WINAPI Proxy_CreateDirect3D11SurfaceFromDXGISurface(IDXGISurface* dgxiSurface, void** graphicsSurface)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(IDXGISurface*, void**);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "CreateDirect3D11SurfaceFromDXGISurface")) : nullptr;
    return fn ? fn(dgxiSurface, graphicsSurface) : E_NOTIMPL;
}

HRESULT WINAPI Proxy_D3D11CoreCreateDevice(
    IDXGIFactory* pFactory, IDXGIAdapter* pAdapter, UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, ID3D11Device** ppDevice)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(IDXGIFactory*, IDXGIAdapter*, UINT, const D3D_FEATURE_LEVEL*, UINT, ID3D11Device**);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "D3D11CoreCreateDevice")) : nullptr;
    return fn ? fn(pFactory, pAdapter, Flags, pFeatureLevels, FeatureLevels, ppDevice) : E_NOTIMPL;
}

HRESULT WINAPI Proxy_D3D11CoreCreateLayeredDevice(
    const void* pUnknown0, DWORD Unknown1, const void* pUnknown2, REFIID riid, void** ppvObj)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(const void*, DWORD, const void*, REFIID, void**);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "D3D11CoreCreateLayeredDevice")) : nullptr;
    return fn ? fn(pUnknown0, Unknown1, pUnknown2, riid, ppvObj) : E_NOTIMPL;
}

SIZE_T WINAPI Proxy_D3D11CoreGetLayeredDeviceSize(const void* pUnknown0, DWORD Unknown1)
{
    EnsureProxyInitialized();
    using Fn = SIZE_T(WINAPI*)(const void*, DWORD);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "D3D11CoreGetLayeredDeviceSize")) : nullptr;
    return fn ? fn(pUnknown0, Unknown1) : 0;
}

HRESULT WINAPI Proxy_D3D11CoreRegisterLayers(const void* pUnknown0, DWORD Unknown1)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(const void*, DWORD);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "D3D11CoreRegisterLayers")) : nullptr;
    return fn ? fn(pUnknown0, Unknown1) : E_NOTIMPL;
}

HRESULT WINAPI Proxy_D3D11CreateDeviceForD3D12(
    IUnknown* pDevice, UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
    UINT NumQueues, UINT NodeMask, ID3D11Device** ppDevice, ID3D11DeviceContext** ppImmediateContext,
    D3D_FEATURE_LEVEL* pChosenFeatureLevel)
{
    EnsureProxyInitialized();
    using Fn = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, UINT, ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
    auto fn = g_sysD3D11 ? reinterpret_cast<Fn>(GetProcAddress(g_sysD3D11, "D3D11CreateDeviceForD3D12")) : nullptr;
    return fn ? fn(pDevice, Flags, pFeatureLevels, FeatureLevels, NumQueues, NodeMask, ppDevice, ppImmediateContext, pChosenFeatureLevel) : E_NOTIMPL;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/)
{
    if (fdwReason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}
