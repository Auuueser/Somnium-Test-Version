#include "somnium_abi.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>

using Microsoft::WRL::ComPtr;

extern "C" {
HRESULT WINAPI SomniumProxy_D3D11CreateDevice(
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
}

static LRESULT CALLBACK SmokeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int main()
{
    std::printf("[Somnium.NativeSmoke] Starting standalone D3D11On12 + FSR 3 SR + FSR 3 FG + Anti-Lag 2 smoke test...\n");

    WNDCLASSW wc{};
    wc.lpfnWndProc = SmokeWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SomniumSmokeWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Somnium Native Smoke",
        WS_OVERLAPPEDWINDOW, 100, 100, 1280, 720,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd)
    {
        std::printf("[FAIL] CreateWindowExW failed.\n");
        return 1;
    }

    // 1. Create D3D11 device through Somnium's D3D11On12 bridge
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext> ctx11;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL reqFl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

    HRESULT hr = SomniumProxy_D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        reqFl, 2, D3D11_SDK_VERSION,
        &dev11, &fl, &ctx11);
    if (FAILED(hr) || !dev11 || !ctx11)
    {
        std::printf("[FAIL] SomniumProxy_D3D11CreateDevice failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 2;
    }

    // 2. Create SwapChain via DXGI Factory2 (intercepted by Somnium -> FSR 3 FG SwapChain!)
    ComPtr<IDXGIFactory2> factory2;
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory2));
    if (FAILED(hr) || !factory2)
    {
        std::printf("[FAIL] CreateDXGIFactory1 failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 3;
    }

    const uint32_t displayW = 1280, displayH = 720;
    const uint32_t renderW = 854, renderH = 480;

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = displayW;
    scDesc.Height = displayH;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc = { 1, 0 };
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain;
    hr = factory2->CreateSwapChainForHwnd(dev11.Get(), hwnd, &scDesc, nullptr, nullptr, &swapChain);
    if (FAILED(hr) || !swapChain)
    {
        std::printf("[FAIL] CreateSwapChainForHwnd failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 4;
    }

    // 3. Allocate D3D11 textures mimicking Unity HDRP (color, depth, MV, opaque, upscaleOutput, hudLess)
    auto makeTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT bindFlags) -> ComPtr<ID3D11Texture2D> {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc = { 1, 0 };
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bindFlags;
        ComPtr<ID3D11Texture2D> tex;
        dev11->CreateTexture2D(&td, nullptr, &tex);
        return tex;
    };

    auto colorIn   = makeTex(renderW, renderH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto opaqueIn  = makeTex(renderW, renderH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto depthIn   = makeTex(renderW, renderH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    auto mvIn      = makeTex(renderW, renderH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto upscaleOut = makeTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto hudLessOut = makeTex(displayW, displayH, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || !backBuffer)
    {
        std::printf("[FAIL] SwapChain::GetBuffer(0) failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 5;
    }
    ComPtr<ID3D11RenderTargetView> bbRtv;
    hr = dev11->CreateRenderTargetView(backBuffer.Get(), nullptr, &bbRtv);
    if (FAILED(hr) || !bbRtv)
    {
        std::printf("[FAIL] CreateRenderTargetView on proxied backbuffer failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 6;
    }

    Somnium_SetFrameGenerationState(1, 0);

    // 4. Run 10 frames exercising Anti-Lag 2 Update + FSR 3.1 SR + Auto-Reactive + FSR 3 FG PrepareV2 + HUD-Less + Present
    for (int i = 0; i < 10; ++i)
    {
        Somnium_AntiLag2Update(1, 0);

        float clearCol[4] = { 0.1f + 0.05f * i, 0.2f, 0.4f, 1.0f };
        ctx11->ClearRenderTargetView(bbRtv.Get(), clearCol);

        SomniumFrameSubmission sub{};
        sub.structSize = sizeof(sub);
        sub.abiVersion = SOMNIUM_ABI_VERSION;
        sub.frameId = static_cast<uint64_t>(i + 1);
        sub.colorInputTexture = colorIn.Get();
        sub.depthInputTexture = depthIn.Get();
        sub.motionVectorTexture = mvIn.Get();
        sub.opaqueOnlyTexture = opaqueIn.Get();
        sub.upscaleOutputTexture = upscaleOut.Get();
        sub.hudLessColorTexture = hudLessOut.Get();
        sub.renderWidth = renderW;
        sub.renderHeight = renderH;
        sub.outputWidth = displayW;
        sub.outputHeight = displayH;
        sub.motionVectorScaleX = -static_cast<float>(renderW);
        sub.motionVectorScaleY = -static_cast<float>(renderH);
        sub.cameraNear = 0.1f;
        sub.cameraFar = 400.0f;
        sub.cameraFovVerticalRadians = 1.0472f;
        sub.frameTimeDeltaMs = 16.667f;
        sub.preExposure = 1.0f;
        sub.sharpness = 0.5f;
        sub.cameraPosition[0] = 0.0f; sub.cameraPosition[1] = 1.7f; sub.cameraPosition[2] = i * 0.1f;
        sub.cameraUp[1] = 1.0f;
        sub.cameraRight[0] = 1.0f;
        sub.cameraForward[2] = 1.0f;
        sub.flags =
            (i == 0 ? SOMNIUM_FRAME_RESET_HISTORY : 0u) |
            SOMNIUM_FRAME_ENABLE_SHARPENING |
            SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE |
            SOMNIUM_FRAME_ENABLE_FRAME_GENERATION |
            SOMNIUM_FRAME_FG_HUDLESS |
            SOMNIUM_FRAME_FG_ASYNC_COMPUTE |
            SOMNIUM_FRAME_ENABLE_ANTILAG2 |
            SOMNIUM_FRAME_DEPTH_INVERTED;

        int32_t rc = Somnium_SubmitFrame(&sub);
        if (rc != 0)
        {
            char msg[512]{};
            Somnium_GetLastMessage(msg, sizeof(msg));
            std::printf("[WARN] Frame %d Somnium_SubmitFrame returned %d (%s)\n", i, rc, msg);
        }

        hr = swapChain->Present(0, 0);
        if (FAILED(hr))
        {
            std::printf("[FAIL] Frame %d Present failed hr=0x%08X\n", i, static_cast<unsigned>(hr));
            return 7;
        }
    }

    SomniumRuntimeStatus st{};
    Somnium_GetRuntimeStatus(&st);
    std::printf("\n=== Somnium Native Smoke Summary ===\n");
    std::printf("  StatusFlags:        0x%08X\n", st.statusFlags);
    std::printf("  D3D11On12Ready:     %d\n", (st.statusFlags & SOMNIUM_STATUS_D3D11ON12_READY) ? 1 : 0);
    std::printf("  D3D12SwapChain:     %ux%u (fmt=%u, buffers=%u)\n", st.swapChainWidth, st.swapChainHeight, st.swapChainFormat, st.backBufferCount);
    std::printf("  FFX Loader Loaded:  %d\n", (st.statusFlags & SOMNIUM_STATUS_FFX_LOADER_LOADED) ? 1 : 0);
    std::printf("  FSR Upscaler:       ready=%d ver=%u.%u.%u dispatches=%llu failures=%llu lastGpu=%.2fms\n",
        (st.statusFlags & SOMNIUM_STATUS_FSR_UPSCALER_READY) ? 1 : 0,
        st.fsrUpscalerVersionMajor, st.fsrUpscalerVersionMinor, st.fsrUpscalerVersionPatch,
        static_cast<unsigned long long>(st.upscaleDispatchCount),
        static_cast<unsigned long long>(st.upscaleFailureCount),
        st.lastUpscaleGpuMs);
    std::printf("  FSR FrameGen:       ready=%d active=%d ver=%u.%u.%u prepares=%llu realPresents=%llu interpPresents=%llu\n",
        (st.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY) ? 1 : 0,
        (st.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_ACTIVE) ? 1 : 0,
        st.fsrFrameGenVersionMajor, st.fsrFrameGenVersionMinor, st.fsrFrameGenVersionPatch,
        static_cast<unsigned long long>(st.frameGenPrepareCount),
        static_cast<unsigned long long>(st.realPresentCount),
        static_cast<unsigned long long>(st.interpolatedPresentCount));
    std::printf("  AMD Anti-Lag 2:     supported=%d active=%d updates=%llu\n",
        (st.statusFlags & SOMNIUM_STATUS_ANTILAG2_SUPPORTED) ? 1 : 0,
        (st.statusFlags & SOMNIUM_STATUS_ANTILAG2_ACTIVE) ? 1 : 0,
        static_cast<unsigned long long>(st.antiLag2UpdateCount));
    std::fflush(stdout);

    Somnium_SetFrameGenerationState(0, 0);
    bbRtv.Reset();
    backBuffer.Reset();
    swapChain.Reset();
    DestroyWindow(hwnd);
    return (st.statusFlags & SOMNIUM_STATUS_D3D11ON12_READY) ? 0 : 8;
}
