#include "somnium_internal.h"

namespace somnium {

bool LoadFidelityFxRuntime(const std::wstring& nativeDir, FfxFunctions& outFuncs)
{
    if (outFuncs.IsReady())
        return true;

    std::wstring loaderPath = nativeDir + L"\\amd_fidelityfx_loader_dx12.dll";
    HMODULE mod = LoadLibraryExW(
        loaderPath.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);

    if (!mod)
    {
        DWORD err = GetLastError();
        LogWarn("Failed to load amd_fidelityfx_loader_dx12.dll from native dir (err=%lu). Trying default search path.", err);
        mod = LoadLibraryW(L"amd_fidelityfx_loader_dx12.dll");
    }

    if (!mod)
    {
        LogError("Could not load amd_fidelityfx_loader_dx12.dll (err=%lu). FSR 3 SR/FG will be unavailable.", GetLastError());
        return false;
    }

    // Preload companion effect DLLs from the same native directory so the loader finds them cleanly
    std::wstring upscalerPath = nativeDir + L"\\amd_fidelityfx_upscaler_dx12.dll";
    HMODULE upMod = LoadLibraryExW(upscalerPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!upMod)
        LogWarn("Optional preload of amd_fidelityfx_upscaler_dx12.dll failed (err=%lu).", GetLastError());

    std::wstring fgPath = nativeDir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    HMODULE fgMod = LoadLibraryExW(fgPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!fgMod)
        LogWarn("Optional preload of amd_fidelityfx_framegeneration_dx12.dll failed (err=%lu).", GetLastError());

    outFuncs.loaderModule  = mod;
    outFuncs.createContext = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(mod, "ffxCreateContext"));
    outFuncs.destroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(mod, "ffxDestroyContext"));
    outFuncs.configure     = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(mod, "ffxConfigure"));
    outFuncs.query         = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
    outFuncs.dispatch      = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(mod, "ffxDispatch"));

    if (!outFuncs.IsReady())
    {
        LogError("amd_fidelityfx_loader_dx12.dll loaded, but one or more ffx* exports are missing.");
        UnloadFidelityFxRuntime(outFuncs);
        return false;
    }

    LogInfo("AMD FidelityFX SDK 2.x loader initialized successfully.");
    return true;
}

void UnloadFidelityFxRuntime(FfxFunctions& funcs)
{
    if (funcs.loaderModule)
    {
        FreeLibrary(funcs.loaderModule);
    }
    funcs = {};
}

} // namespace somnium
