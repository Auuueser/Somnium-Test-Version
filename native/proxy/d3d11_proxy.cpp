#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <memory>

void ScheduleSomniumCleanup() noexcept;
void LogSetupFailure(const char* reason, DWORD error) noexcept;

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

// Queried by the managed plugin only when an installed proxy did not activate.
// No log files or messages are created for vanilla or disabled profiles.
const char* g_startup = "D3D11 entry point not called";
DWORD g_startupError = 0;

std::wstring Unavailable(const char* reason, DWORD error = 0)
{
    g_startup = reason;
    g_startupError = error;
    return {};
}

bool FileExistsW(const std::wstring& path)
{
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

bool LocalDirectory(const std::wstring& path)
{
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool DisabledFolder(std::wstring_view name)
{
    for (const std::wstring_view suffix : {L".disabled", L".old"})
        if (name.size() >= suffix.size() &&
            !_wcsicmp(name.data() + name.size() - suffix.size(), suffix.data())) return true;
    return !_wcsicmp(name.data(), L"disabled") || !_wcsicmp(name.data(), L"disabled-mods");
}

// Match the plugin's actual installation layout, including ZIPs extracted one
// level too deep. Never combine files from different directories or profiles.
std::wstring FindProfileNative(const std::wstring& root)
{
    const auto plugins = root + L"\\plugins";
    if (!LocalDirectory(plugins))
        return Unavailable("plugins directory missing or linked");

    std::vector<std::wstring> pending{plugins};
    std::wstring folder;
    DWORD skipped = ERROR_SUCCESS;
    while (!pending.empty())
    {
        auto path = std::move(pending.back());
        pending.pop_back();
        WIN32_FIND_DATAW entry{};
        HANDLE h = FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &entry,
                                    FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND) continue;
            if (path == plugins) return Unavailable("cannot read plugin root", error);
            skipped = error;
            continue;
        }
        std::unique_ptr<void, decltype(&FindClose)> search(h, FindClose);
        do
        {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            const auto* name = entry.cFileName;
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (wcscmp(name, L".") && wcscmp(name, L"..") && !DisabledFolder(name))
                    pending.push_back(path + L"\\" + name);
            }
            else if (!_wcsicmp(name, L"Somnium.dll"))
            {
                if (!folder.empty()) return Unavailable("multiple Somnium.dll copies in active profile");
                folder = path;
            }
        } while (FindNextFileW(h, &entry));
        const DWORD error = GetLastError();
        if (error != ERROR_NO_MORE_FILES)
        {
            if (path == plugins) return Unavailable("incomplete plugin root scan", error);
            skipped = error;
        }
    }
    if (folder.empty() && skipped) return Unavailable("Somnium.dll not found, unreadable subfolder", skipped);
    if (folder.empty()) return Unavailable("Somnium.dll not found in active profile");
    if (!FileExistsW(folder + L"\\Somnium.Core.dll"))
    {
        LogSetupFailure("Somnium.Core.dll missing or linked", 0);
        return Unavailable("Somnium.Core.dll missing or linked");
    }
    const auto native = folder + L"\\native";
    if (LocalDirectory(native) && FileExistsW(native + L"\\Somnium.Native.dll"))
        return native + L"\\Somnium.Native.dll";
    if (FileExistsW(folder + L"\\Somnium.Native.dll")) return folder + L"\\Somnium.Native.dll";
    return Unavailable("Somnium.Native.dll missing or linked");
}

std::wstring FindSomniumNativeDllPath()
{
    g_startup = "invalid or disabled launch profile";
    // Respect explicit kill-switch
    wchar_t disableBuf[16]{};
    if (GetEnvironmentVariableW(L"SOMNIUM_DISABLE", disableBuf, 16) > 0 && disableBuf[0] == L'1')
    {
        return {};
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return {};
    bool explicitTarget = false, disabled = false;
    std::wstring target;
    for (int i = 1; i < argc; ++i)
    {
        std::wstring option(argv[i]);
        const size_t eq = option.find(L'=');
        const std::wstring key = option.substr(0, eq);
        const bool isTarget = _wcsicmp(key.c_str(), L"--doorstop-target-assembly") == 0;
        if (!isTarget && _wcsicmp(key.c_str(), L"--doorstop-enabled") != 0)
            continue;
        std::wstring value;
        if (eq != std::wstring::npos) value = option.substr(eq + 1);
        else if (i + 1 < argc && argv[i + 1][0] != L'-') value = argv[++i];
        if (isTarget)
        {
            if (explicitTarget) disabled = true;
            explicitTarget = true;
            target = value;
        }
        else if (_wcsicmp(value.c_str(), L"true") != 0 && value != L"1")
            disabled = true;
    }
    LocalFree(argv);
    if (disabled) return {};

    // A supplied profile is authoritative, even if empty, invalid or disabled.
    std::wstring root;
    if (explicitTarget)
    {
        for (auto& c : target) if (c == L'/') c = L'\\';
        const std::wstring suffix = L"\\core\\BepInEx.Preloader.dll";
        if (target.size() <= suffix.size() ||
            _wcsicmp(target.c_str() + target.size() - suffix.size(), suffix.c_str()) != 0)
            return {};
        root = target.substr(0, target.size() - suffix.size());
        if (_wcsicmp(PathFindFileNameW(root.c_str()), L"BepInEx") != 0)
            return {};
        wchar_t absolute[2048]{};
        DWORD len = GetFullPathNameW(root.c_str(), static_cast<DWORD>(std::size(absolute)), absolute, nullptr);
        if (!len || len >= std::size(absolute)) return {};
        root = absolute;
    }
    else
    {
        // Standalone developer overrides never take precedence over a profile.
        wchar_t envPath[MAX_PATH * 2]{};
        DWORD envLen = GetEnvironmentVariableW(L"SOMNIUM_NATIVE_DLL", envPath, static_cast<DWORD>(std::size(envPath)));
        if (envLen > 0 && envLen < std::size(envPath) && FileExistsW(envPath))
            return envPath;
        wchar_t exePath[MAX_PATH * 2]{};
        DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        if (!len || len >= std::size(exePath)) return {};
        std::wstring exe(exePath, len);
        root = exe.substr(0, exe.find_last_of(L"\\/")) + L"\\BepInEx";
    }

    return FindProfileNative(root);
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

    std::wstring somniumPath;
    try { somniumPath = FindSomniumNativeDllPath(); }
    catch (...) { Unavailable("plugin search failed"); }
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
            g_startup = g_somniumCreateDevice && g_somniumCreateDeviceAndSwapChain
                ? "native module loaded but device not intercepted" : "native entry points missing";
        }
        else Unavailable("Somnium.Native.dll load failed", GetLastError());
    }
    else
    {
        // Some launchers leave empty values when clearing inherited overrides.
        wchar_t disabled[16]{};
        GetEnvironmentVariableW(L"SOMNIUM_DISABLE", disabled, 16);
        if (disabled[0] != L'1' && GetEnvironmentVariableW(L"SOMNIUM_NATIVE_DLL", nullptr, 0) <= 1)
            ScheduleSomniumCleanup();
    }
    g_initialized = true;
}

} // namespace

extern "C" {

const char* WINAPI SomniumProxy_GetStartupStatus(DWORD* error)
{
    std::lock_guard<std::mutex> lock(g_initMutex);
    if (error) *error = g_startupError;
    return g_startup;
}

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
