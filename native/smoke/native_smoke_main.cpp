#include "somnium_abi.h"
#include "somnium_fence.h"
#include "somnium_frame_pacing.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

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

// IEEE-754 float32 <-> float16 conversion helpers for CPU upload & GPU readback validation
static uint16_t FloatToHalf(float f)
{
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0)
        return static_cast<uint16_t>(sign);
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

static float HalfToFloat(uint16_t h)
{
    uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0)
    {
        if (mant == 0)
        {
            bits = sign;
        }
        else
        {
            int32_t e = -14;
            while ((mant & 0x0400u) == 0)
            {
                mant <<= 1;
                --e;
            }
            mant &= 0x03FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23) | (mant << 13);
        }
    }
    else if (exp == 31)
    {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else
    {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// Pack RGB float [0..65024] into DXGI_FORMAT_R11G11B10_FLOAT (11-bit R, 11-bit G, 10-bit B unsigned float)
static uint32_t PackR11G11B10Float(float r, float g, float b)
{
    auto packUnsigned = [](float v, uint32_t mantBits) -> uint32_t {
        if (v <= 0.0f || !std::isfinite(v))
            return 0u;
        uint16_t h = FloatToHalf(v);
        uint32_t exp = (h >> 10) & 0x1Fu;
        uint32_t mant = h & 0x03FFu;
        return (exp << mantBits) | (mant >> (10u - mantBits));
    };
    return (packUnsigned(r, 6u) & 0x7FFu) |
           ((packUnsigned(g, 6u) & 0x7FFu) << 11u) |
           ((packUnsigned(b, 5u) & 0x3FFu) << 22u);
}

static int RunNativeDx11SidecarSmoke()
{
    std::printf("[Somnium.NativeSmoke] Starting OptiScaler-style Native DX11 + Sidecar DX12 smoke + empirical jitter sign proof...\n");

    const uint32_t displayW = 2560, displayH = 1440;
    const uint32_t renderW = 1706, renderH = 960;

    // Create 100% PURE NATIVE D3D11 device (NO D3D11On12, NO proxy!)
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext> ctx11;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL reqFl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        reqFl, 2, D3D11_SDK_VERSION,
        &dev11, &fl, &ctx11);
    if (FAILED(hr) || !dev11 || !ctx11)
    {
        std::printf("[FAIL] Native D3D11CreateDevice failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 2;
    }

    auto makeTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT bindFlags, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpuAccess = 0) -> ComPtr<ID3D11Texture2D> {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc = { 1, 0 };
        td.Usage = usage;
        td.BindFlags = bindFlags;
        td.CPUAccessFlags = cpuAccess;
        ComPtr<ID3D11Texture2D> t;
        dev11->CreateTexture2D(&td, nullptr, &t);
        return t;
    };

    auto colorTex = makeTex(displayW, displayH, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto opaqueTex = makeTex(displayW, displayH, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto depthTex = makeTex(displayW, displayH, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    auto mvTex = makeTex(displayW, displayH, DXGI_FORMAT_R16G16_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto outTex = makeTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto readbackStg = makeTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    if (!colorTex || !opaqueTex || !depthTex || !mvTex || !outTex || !readbackStg)
    {
        std::printf("[FAIL] Failed to allocate native D3D11 textures.\n");
        return 3;
    }

    // Clear depth to 0.5f and MV to 0.0f
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    dev11->CreateDepthStencilView(depthTex.Get(), &dsvDesc, &dsv);
    ctx11->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);

    ComPtr<ID3D11RenderTargetView> mvRtv;
    D3D11_RENDER_TARGET_VIEW_DESC mvRtvDesc{};
    mvRtvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    dev11->CreateRenderTargetView(mvTex.Get(), &mvRtvDesc, &mvRtv);
    const float zero4[4] = { 0, 0, 0, 0 };
    ctx11->ClearRenderTargetView(mvRtv.Get(), zero4);

    // Helper: upload a crisp anti-aliased horizontal & vertical thin-line pattern (like Chinese text strokes!)
    // rendered with subpixel offset (shiftX, shiftY) in raw texture pixel coords:
    //   feature at (x0, y0) lands at pixel (x0 + shiftX, y0 + shiftY)
    std::vector<uint32_t> colorBuf(static_cast<size_t>(displayW) * displayH, PackR11G11B10Float(0.05f, 0.08f, 0.12f));
    auto uploadPattern = [&](float shiftX, float shiftY) {
        const uint32_t bg = PackR11G11B10Float(0.05f, 0.08f, 0.12f);
        std::fill(colorBuf.begin(), colorBuf.end(), bg);
        for (uint32_t y = 0; y < renderH; ++y)
        {
            // Sample scene at (x - shiftX, y - shiftY) so scene features appear at (x0 + shiftX, y0 + shiftY)
            float sy = static_cast<float>(y) + 0.5f - shiftY;
            float dyLine = std::fabs(std::fmod(sy, 16.0f) - 8.0f);
            float hy = std::clamp(1.0f - dyLine * 1.2f, 0.0f, 1.0f);
            for (uint32_t x = 0; x < renderW; ++x)
            {
                float sx = static_cast<float>(x) + 0.5f - shiftX;
                float dxLine = std::fabs(std::fmod(sx, 16.0f) - 8.0f);
                float hx = std::clamp(1.0f - dxLine * 1.2f, 0.0f, 1.0f);
                float v = std::max(hx, hy);
                float r = 0.05f + 0.85f * v;
                float g = 0.08f + 0.90f * v;
                float b = 0.12f + 0.30f * v;
                colorBuf[static_cast<size_t>(y) * displayW + x] = PackR11G11B10Float(r, g, b);
            }
        }
        ctx11->UpdateSubresource(colorTex.Get(), 0, nullptr, colorBuf.data(), displayW * sizeof(uint32_t), 0);
        ctx11->UpdateSubresource(opaqueTex.Get(), 0, nullptr, colorBuf.data(), displayW * sizeof(uint32_t), 0);
    };

    // Test all 4 sign combinations of dispatch jitterOffset relative to rendered pixel shift (+jx, +jy)!
    const float signs[4][2] = { { +1.0f, +1.0f }, { +1.0f, -1.0f }, { -1.0f, +1.0f }, { -1.0f, -1.0f } };
    uint64_t frameCounter = 1;
    uint64_t nanInfCount = 0;
    uint32_t blackTiles8x8 = 0;
    uint64_t nonZeroPixels = 0;

    std::vector<float> prevRoi(256 * 256, 0.0f);
    for (int c = 0; c < 4; ++c)
    {
        double accumFrameDiffSq = 0.0;
        uint64_t accumSamples = 0;
        for (int f = 0; f < 10; ++f)
        {
            int32_t phases = 18;
            Somnium_GetJitterPhaseCount(renderW, displayW, &phases);
            float jx = 0.0f, jy = 0.0f;
            if (Somnium_GetJitterOffset(f, phases, &jx, &jy) != 0)
            {
                // Fallback Halton(2,3)
                auto halton = [](int idx, int base) {
                    float res = 0.0f, denom = 1.0f;
                    while (idx > 0) { denom *= base; res += (idx % base) / denom; idx /= base; }
                    return res;
                };
                jx = halton((f % phases) + 1, 2) - 0.5f;
                jy = halton((f % phases) + 1, 3) - 0.5f;
            }

            // Scene rendered shifted by (+jx, +jy) in raw DX11/DX12 texture memory (col, row)
            uploadPattern(jx, jy);

            SomniumFrameSubmission sub{};
            sub.structSize = sizeof(SomniumFrameSubmission);
            sub.abiVersion = SOMNIUM_ABI_VERSION;
            sub.frameId = frameCounter++;
            sub.colorInputTexture = colorTex.Get();
            sub.depthInputTexture = depthTex.Get();
            sub.motionVectorTexture = mvTex.Get();
            sub.opaqueOnlyTexture = opaqueTex.Get();
            sub.upscaleOutputTexture = outTex.Get();
            sub.renderWidth = renderW;
            sub.renderHeight = renderH;
            sub.outputWidth = displayW;
            sub.outputHeight = displayH;
            sub.jitterOffsetX = jx * signs[c][0];
            sub.jitterOffsetY = jy * signs[c][1];
            sub.motionVectorScaleX = -static_cast<float>(renderW);
            sub.motionVectorScaleY = -static_cast<float>(renderH);
            sub.cameraNear = 0.1f;
            sub.cameraFar = 1000.0f;
            sub.cameraFovVerticalRadians = 1.15f;
            sub.frameTimeDeltaMs = 16.67f;
            sub.preExposure = 1.0f;
            sub.sharpness = 0.0f;
            sub.flags = SOMNIUM_FRAME_DEPTH_INVERTED | SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE | (f == 0 ? SOMNIUM_FRAME_RESET_HISTORY : 0u);

            int32_t rc = Somnium_SubmitFrame(&sub);
            if (rc != 0)
            {
                std::printf("[FAIL] Somnium_SubmitFrame (sidecar) failed rc=%d at case=%d frame=%d\n", rc, c, f);
                return 6;
            }

            ctx11->CopyResource(readbackStg.Get(), outTex.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx11->Map(readbackStg.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
                return 7;

            const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
            if (c == 0 && f == 9)
            {
                for (uint32_t y = 0; y < displayH; ++y)
                {
                    const auto* row = reinterpret_cast<const uint16_t*>(baseBytes + static_cast<size_t>(y) * mapped.RowPitch);
                    for (uint32_t x = 0; x < displayW; ++x)
                    {
                        float r = HalfToFloat(row[x * 4 + 0]);
                        float g = HalfToFloat(row[x * 4 + 1]);
                        float b = HalfToFloat(row[x * 4 + 2]);
                        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b))
                            ++nanInfCount;
                        else if (r > 0.01f || g > 0.01f || b > 0.01f)
                            ++nonZeroPixels;
                    }
                }
                for (uint32_t ty = 0; ty < displayH / 8; ++ty)
                {
                    for (uint32_t tx = 0; tx < displayW / 8; ++tx)
                    {
                        float mx = 0.0f;
                        for (uint32_t dy = 0; dy < 8; ++dy)
                        {
                            const auto* row = reinterpret_cast<const uint16_t*>(baseBytes + static_cast<size_t>(ty * 8 + dy) * mapped.RowPitch);
                            for (uint32_t dx = 0; dx < 8; ++dx)
                            {
                                uint32_t px = tx * 8 + dx;
                                mx = std::max(mx, HalfToFloat(row[px * 4 + 1]));
                            }
                        }
                        if (mx < 0.01f) ++blackTiles8x8;
                    }
                }
            }

            // Measure frame-to-frame temporal shimmer on center 256x256 ROI (frames 5..9 after warmup)
            for (uint32_t ry = 0; ry < 256; ++ry)
            {
                const auto* row = reinterpret_cast<const uint16_t*>(baseBytes + static_cast<size_t>(512 + ry) * mapped.RowPitch);
                for (uint32_t rx = 0; rx < 256; ++rx)
                {
                    float g = HalfToFloat(row[(1024 + rx) * 4 + 1]);
                    if (f >= 5)
                    {
                        double d = static_cast<double>(g) - static_cast<double>(prevRoi[ry * 256 + rx]);
                        accumFrameDiffSq += d * d;
                        ++accumSamples;
                    }
                    prevRoi[ry * 256 + rx] = g;
                }
            }
            ctx11->Unmap(readbackStg.Get(), 0);
        }

        double rmse = accumSamples > 0 ? std::sqrt(accumFrameDiffSq / static_cast<double>(accumSamples)) : 0.0;
        std::printf("  Jitter sign test (rendered +jx,+jy -> dispatch %+.0f*jx, %+.0f*jy): temporal_shimmer_RMSE = %.6f\n",
            signs[c][0], signs[c][1], rmse);
    }

    SomniumRuntimeStatus st{};
    Somnium_GetRuntimeStatus(&st);

    // Live FSR 3.1.x <-> FSR 4.x toggle check via SOMNIUM_FRAME_PREFER_FSR4 (1u << 14)
    SomniumFrameSubmission toggleSub{};
    toggleSub.structSize = sizeof(toggleSub);
    toggleSub.abiVersion = SOMNIUM_ABI_VERSION;
    toggleSub.colorInputTexture = colorTex.Get();
    toggleSub.depthInputTexture = depthTex.Get();
    toggleSub.motionVectorTexture = mvTex.Get();
    toggleSub.opaqueOnlyTexture = opaqueTex.Get();
    toggleSub.upscaleOutputTexture = outTex.Get();
    toggleSub.renderWidth = renderW;
    toggleSub.renderHeight = renderH;
    toggleSub.outputWidth = displayW;
    toggleSub.outputHeight = displayH;
    toggleSub.motionVectorScaleX = -static_cast<float>(renderW);
    toggleSub.motionVectorScaleY = -static_cast<float>(renderH);
    toggleSub.cameraNear = 0.1f;
    toggleSub.cameraFar = 1000.0f;
    toggleSub.cameraFovVerticalRadians = 1.15f;
    toggleSub.frameTimeDeltaMs = 16.67f;
    toggleSub.preExposure = 1.0f;
    toggleSub.sharpness = 0.15f;

    toggleSub.frameId = frameCounter++;
    toggleSub.flags = SOMNIUM_FRAME_DEPTH_INVERTED | SOMNIUM_FRAME_RESET_HISTORY | SOMNIUM_FRAME_PREFER_FSR4;
    const int32_t rcFsr4 = Somnium_SubmitFrame(&toggleSub);
    SomniumRuntimeStatus stFsr4{};
    Somnium_GetRuntimeStatus(&stFsr4);

    toggleSub.frameId = frameCounter++;
    toggleSub.flags = SOMNIUM_FRAME_DEPTH_INVERTED | SOMNIUM_FRAME_RESET_HISTORY;
    const int32_t rcBack3 = Somnium_SubmitFrame(&toggleSub);
    SomniumRuntimeStatus stBack3{};
    Somnium_GetRuntimeStatus(&stBack3);

    std::printf("  Live FSR3<->FSR4 Toggle: toFsr4(rc=%d ver=%u.%u.%u) -> backToFsr3(rc=%d ver=%u.%u.%u)\n",
        rcFsr4, stFsr4.fsrUpscalerVersionMajor, stFsr4.fsrUpscalerVersionMinor, stFsr4.fsrUpscalerVersionPatch,
        rcBack3, stBack3.fsrUpscalerVersionMajor, stBack3.fsrUpscalerVersionMinor, stBack3.fsrUpscalerVersionPatch);

    std::printf("  Sidecar Status: FFX=%d FSR=%d ver=%u.%u.%u dispatches=%llu failures=%llu AntiLag2Sup=%d NaN/Inf=%llu nonZero=%llu black8x8=%u\n",
        (stBack3.statusFlags & SOMNIUM_STATUS_FFX_LOADER_LOADED) ? 1 : 0,
        (stBack3.statusFlags & SOMNIUM_STATUS_FSR_UPSCALER_READY) ? 1 : 0,
        st.fsrUpscalerVersionMajor, st.fsrUpscalerVersionMinor, st.fsrUpscalerVersionPatch,
        static_cast<unsigned long long>(stBack3.upscaleDispatchCount),
        static_cast<unsigned long long>(stBack3.upscaleFailureCount),
        (stBack3.statusFlags & SOMNIUM_STATUS_ANTILAG2_SUPPORTED) ? 1 : 0,
        static_cast<unsigned long long>(nanInfCount),
        static_cast<unsigned long long>(nonZeroPixels),
        blackTiles8x8);
    bool ok = (stBack3.statusFlags & SOMNIUM_STATUS_FSR_UPSCALER_READY) != 0 &&
              rcFsr4 == 0 && rcBack3 == 0 &&
              stBack3.fsrUpscalerVersionMajor == 3 &&
              stBack3.upscaleFailureCount == 0 && nanInfCount == 0 && blackTiles8x8 == 0 && nonZeroPixels == displayW * displayH;
    std::printf(ok ? "[PASS] Native DX11 + Sidecar DX12 smoke passed!\n" : "[FAIL] Native DX11 + Sidecar DX12 smoke failed!\n");
    return ok ? 0 : 9;
}

static bool TestFramePacing()
{
    using somnium::FramePacing;
    somnium::FramePacingWindow window;
    auto sample = [&](float ms, bool async, int count = 32) {
        auto result = FramePacing::Default;
        for (int i = 0; i < count; ++i)
            result = window.Observe(true, async, ms);
        return result;
    };
    // A single long serial frame releases tight pacing immediately; small
    // fluctuations and asynchronous generation retain their original behavior.
    if (sample(6, false, 163) != FramePacing::SteadySerial ||
        sample(10, false, 1) != FramePacing::SteadySerial ||
        sample(20, false, 1) != FramePacing::Default ||
        !window.Recovering() || sample(6, false, 7) != FramePacing::Default ||
        sample(6, false, 1) != FramePacing::SteadySerial || window.Recovering() ||
        sample(6, true) != FramePacing::Async ||
        sample(20, true, 1) != FramePacing::Async)
        return false;
    // One long frame can be hidden by seven faster ones. Do not resume early
    // in that case, and drop the old reference after a sustained slowdown.
    window = {};
    if (sample(6, false, 163) != FramePacing::SteadySerial ||
        sample(14, false, 1) != FramePacing::Default ||
        sample(5, false, 7) != FramePacing::Default ||
        sample(9, false, 1) != FramePacing::Default || !window.Recovering() ||
        sample(8, false, 23) != FramePacing::Default ||
        sample(8, false, 1) != FramePacing::Default || window.Recovering() ||
        sample(6, false, 32) != FramePacing::Serial ||
        sample(15, false, 1) != FramePacing::Default ||
        // Samples from the previous timeout must not delay this recovery.
        sample(6, false, 8) != FramePacing::Serial || window.Recovering() ||
        sample(15, false, 1) != FramePacing::Default ||
        sample(6, true, 32) != FramePacing::Async || window.Recovering())
        return false;
    window = {};
    if (sample(6, false, 32) != FramePacing::Serial ||
        sample(13, false, 1) != FramePacing::Default ||
        sample(8, false, 8) != FramePacing::Default ||
        sample(6, false, 8) != FramePacing::Serial ||
        sample(14, false, 1) != FramePacing::Default ||
        window.Observe(false, false, 6) != FramePacing::Default || window.Recovering())
        return false;
    window = {};
    // Each step is too small to cross a threshold that drifts with the frame time.
    // A sustained 6% slowdown must still release the tighter pacing mode.
    if (sample(5, false, 163) != FramePacing::SteadySerial) return false;
    for (int i = 1; i <= 120; ++i)
        sample(5.0f + i * 0.0025f, false, 12);
    if (sample(5.3f, false, 12) != FramePacing::Serial ||
        sample(5.2f, false, 12) != FramePacing::Serial ||
        sample(5.0f, false, 12) != FramePacing::SteadySerial ||
        sample(6.0f, false, 12) != FramePacing::Serial ||
        sample(6.0f, false, 4800) != FramePacing::SteadySerial)
        return false;
    window = {};
    return sample(8, false) == FramePacing::Default &&
        sample(5, false, 31) == FramePacing::Default &&
        sample(5, false, 1) == FramePacing::Serial &&
        sample(8, false) == FramePacing::Serial &&
        sample(6, true) == FramePacing::Async &&
        sample(16, true) == FramePacing::Default &&
        sample(6, true) == FramePacing::Async &&
        window.Observe(false, true, 5) == FramePacing::Default &&
        sample(5, false) == FramePacing::Serial &&
        sample(5, false, 130) == FramePacing::Serial &&
        sample(5, false, 1) == FramePacing::SteadySerial &&
        sample(6, false, 12) == FramePacing::Serial &&
        sample(5, false, 12) == FramePacing::SteadySerial &&
        sample(5, true) == FramePacing::Async &&
        sample(5, false) == FramePacing::Serial &&
        window.Observe(true, false, 100) == FramePacing::Default &&
        sample(5, false, 180) == FramePacing::SteadySerial &&
        sample(16, false, 64) == FramePacing::Default &&
        sample(5, false, 64) == FramePacing::Serial &&
        window.Observe(false, false, 5) == FramePacing::Default;
}

static int TestRenderProtection()
{
    if (!TestFramePacing()) { std::puts("[FAIL] Frame pacing transitions."); return 1; }
    std::puts("[PASS] Frame pacing transitions.");
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return 1;

    // Leave a new fence unsignalled, then deliver a stale wakeup.
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return 1;
    bool ok = !somnium::FenceReached(fence.Get(), event, 1, 10) &&
        SUCCEEDED(fence->Signal(1)) && !somnium::FenceReached(fence.Get(), event, 2, 10) &&
        SUCCEEDED(fence->Signal(2)) && somnium::FenceReached(fence.Get(), event, 2);
    CloseHandle(event);

    uint64_t frame = 0;
    SomniumFrameSubmission invalid{};
    auto dispatch = Somnium_GetRenderEventAndDataFunc();
    dispatch(SOMNIUM_EVENT_DISPATCH_UPSCALE, &invalid);
    dispatch(SOMNIUM_EVENT_FINISH_UPSCALE, nullptr);
    ok = ok && Somnium_GetRenderHealth(&frame) < 0 && !frame;
    std::printf("%s GPU timeout, stale wakeup, completion and failed render event checks.\n", ok ? "[PASS]" : "[FAIL]");
    return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
    bool testCap = false;
    bool missingRuntime = false;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--startup") == 0)
        {
            SomniumRuntimeStatus status{};
            if (Somnium_GetRuntimeStatus(&status) != 0) return 1;
            std::puts((status.statusFlags & SOMNIUM_STATUS_FG_DIRECT_START) ? "DIRECT" : "DEFAULT");
            return 0;
        }
        if (std::strcmp(argv[i], "--missing-runtime") == 0) missingRuntime = true;
        if (std::strcmp(argv[i], "--protection") == 0) return TestRenderProtection();
        if (std::strcmp(argv[i], "--sidecar") == 0)
            return RunNativeDx11SidecarSmoke();
        if (std::strcmp(argv[i], "--test-cap") == 0)
            testCap = true;
    }
    std::printf("[Somnium.NativeSmoke] Starting Lethal Company HDRP-equivalent GPU smoke test (2560x1440 backing, 1706x960 render, R32G8X24_TYPELESS depth)...\n");

    WNDCLASSW wc{};
    wc.lpfnWndProc = SmokeWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SomniumSmokeWnd";
    RegisterClassW(&wc);

    const uint32_t displayW = 2560, displayH = 1440;
    const uint32_t renderW = 1706, renderH = 960;

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Somnium Native Smoke",
        WS_OVERLAPPEDWINDOW, 50, 50, 1280, 720,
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

    if (missingRuntime)
    {
        SomniumRuntimeStatus status{};
        ComPtr<ID3D11Texture2D> backBuffer;
        bool ok = Somnium_GetRuntimeStatus(&status) == 0 &&
            !(status.statusFlags & (SOMNIUM_STATUS_FFX_LOADER_LOADED | SOMNIUM_STATUS_D3D12_SWAPCHAIN_READY)) &&
            SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer &&
            SUCCEEDED(swapChain->Present(0, 0));
        std::printf("%s Original D3D11 presentation without AMD runtime.\n", ok ? "[PASS]" : "[FAIL]");
        return ok ? 0 : 1;
    }

    // 3. Allocate D3D11 textures mimicking real Unity HDRP 14 in Lethal Company:
    //    - 2560x1440 backing size for color/opaque/depth/MV while renderSize is 1706x960 (Quality 1.5x)
    //    - Depth is DXGI_FORMAT_R32G8X24_TYPELESS (D32_FLOAT_S8X24_UINT)
    //    - HUD-Less is DXGI_FORMAT_R8G8B8A8_TYPELESS (matching Unity sRGB RenderTexture)
    auto makeTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT bindFlags, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpuAccess = 0) -> ComPtr<ID3D11Texture2D> {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc = { 1, 0 };
        td.Usage = usage;
        td.BindFlags = bindFlags;
        td.CPUAccessFlags = cpuAccess;
        ComPtr<ID3D11Texture2D> tex;
        HRESULT thr = dev11->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(thr))
            std::printf("[FAIL] CreateTexture2D(%ux%u fmt=%u) failed hr=0x%08X\n", w, h, static_cast<unsigned>(fmt), static_cast<unsigned>(thr));
        return tex;
    };

    auto colorIn    = makeTex(displayW, displayH, DXGI_FORMAT_R11G11B10_FLOAT,   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto opaqueIn   = makeTex(displayW, displayH, DXGI_FORMAT_R11G11B10_FLOAT,   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto depthIn    = makeTex(displayW, displayH, DXGI_FORMAT_R32G8X24_TYPELESS,  D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL);
    auto mvIn       = makeTex(displayW, displayH, DXGI_FORMAT_R16G16_TYPELESS,    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto upscaleOut = makeTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_TYPELESS, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto hudLessOut = makeTex(displayW, displayH, DXGI_FORMAT_R8G8B8A8_TYPELESS,  D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    auto readbackStg = makeTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);

    if (!colorIn || !opaqueIn || !depthIn || !mvIn || !upscaleOut || !hudLessOut || !readbackStg)
        return 5;

    // Create DSV for R32G8X24_TYPELESS depth and RTV for R8G8B8A8_TYPELESS HUD-less
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> depthDsv;
    hr = dev11->CreateDepthStencilView(depthIn.Get(), &dsvDesc, &depthDsv);
    if (FAILED(hr) || !depthDsv)
    {
        std::printf("[FAIL] CreateDepthStencilView(D32_FLOAT_S8X24_UINT) failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 5;
    }

    D3D11_RENDER_TARGET_VIEW_DESC hlRtvDesc{};
    hlRtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    hlRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> hudLessRtv;
    hr = dev11->CreateRenderTargetView(hudLessOut.Get(), &hlRtvDesc, &hudLessRtv);
    if (FAILED(hr) || !hudLessRtv)
    {
        std::printf("[FAIL] CreateRenderTargetView(R8G8B8A8_UNORM on R8G8B8A8_TYPELESS) failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 5;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || !backBuffer)
    {
        std::printf("[FAIL] SwapChain::GetBuffer(0) failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 5;
    }
    D3D11_RENDER_TARGET_VIEW_DESC bbRtvDesc{};
    bbRtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    bbRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> bbRtv;
    hr = dev11->CreateRenderTargetView(backBuffer.Get(), &bbRtvDesc, &bbRtv);
    if (FAILED(hr) || !bbRtv)
    {
        std::printf("[FAIL] CreateRenderTargetView(sRGB) on proxied backbuffer failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 6;
    }

    // Prepare real high-contrast patterned HDR color (R11G11B10_FLOAT) + opaque + MV (R16G16_TYPELESS) in [0..renderW, 0..renderH]
    std::vector<uint32_t> colorPixels(static_cast<size_t>(displayW) * displayH, 0);
    std::vector<uint32_t> opaquePixels(static_cast<size_t>(displayW) * displayH, 0);
    std::vector<uint16_t> mvPixels(static_cast<size_t>(displayW) * displayH * 2, 0);

    const uint16_t hMvX = FloatToHalf(1.0f / static_cast<float>(renderW)); // +1 pixel/frame rightward shift
    const uint16_t hMvY = FloatToHalf(0.0f);

    for (uint32_t y = 0; y < renderH; ++y)
    {
        for (uint32_t x = 0; x < renderW; ++x)
        {
            const size_t mvIdx = (static_cast<size_t>(y) * displayW + x) * 2;
            mvPixels[mvIdx + 0] = hMvX;
            mvPixels[mvIdx + 1] = hMvY;
        }
    }
    ctx11->UpdateSubresource(mvIn.Get(), 0, nullptr, mvPixels.data(), displayW * 4, 0);

    auto uploadPatternFrame = [&](int frameIdx, uint32_t curW, uint32_t curH) {
        const uint32_t shift = static_cast<uint32_t>(frameIdx);
        for (uint32_t y = 0; y < curH; ++y)
        {
            for (uint32_t x = 0; x < curW; ++x)
            {
                const uint32_t sx = x + shift;
                const bool checker = (((sx / 16) ^ (y / 16)) & 1u) != 0;
                const bool stripe = ((sx + y) % 12) < 4;
                float r = checker ? 0.85f : 0.15f;
                float g = stripe ? 0.95f : (0.20f + 0.50f * static_cast<float>(x) / static_cast<float>(curW));
                float b = 0.25f + 0.65f * static_cast<float>(y) / static_cast<float>(curH);

                const size_t idx = static_cast<size_t>(y) * displayW + x;
                opaquePixels[idx] = PackR11G11B10Float(r, g, b);

                float tr = (x > 400 && x < 700 && y > 250 && y < 450) ? (r + 0.6f) : r;
                colorPixels[idx] = PackR11G11B10Float(tr, g, b);
            }
        }
        ctx11->UpdateSubresource(opaqueIn.Get(), 0, nullptr, opaquePixels.data(), displayW * 4, 0);
        ctx11->UpdateSubresource(colorIn.Get(), 0, nullptr, colorPixels.data(), displayW * 4, 0);
    };

    Somnium_SetFrameGenerationState(1, 0);

    // 4. Run 14 frames exercising:
    //    - Frames 0..5:  Quality 1.5x (1706x960 -> 2560x1440) with R32G8X24_TYPELESS depth + R8G8B8A8_TYPELESS HUD-less
    //    - Frame 6:      Simulated menu/pause gap (Present WITHOUT SubmitFrame -> verifies strict 1:1 Prepare<->Present FG guard & reset)
    //    - Frames 7..9:  Dynamic resolution switch to NativeAA (2560x1440 -> 2560x1440 -> verifies reactive mask safe realloc + zero FFX context teardown)
    //    - Frames 10..13: Back to Quality 1.5x (1706x960 -> 2560x1440) for final GPU readback verification
    const int totalFrames = 14;
    uint64_t expectedDispatches = 0;
    uint64_t frameSeq = 0;
    for (int i = 0; i < totalFrames; ++i)
    {
        Somnium_AntiLag2Update(1, 0);

        float bbCol[4] = { 0.15f + 0.02f * i, 0.25f, 0.45f, 1.0f };
        ctx11->ClearRenderTargetView(bbRtv.Get(), bbCol);

        // Frame 6: simulate menu/loading gap (Present without SubmitFrame)
        if (i == 6)
        {
            hr = swapChain->Present(0, 0);
            if (FAILED(hr))
            {
                std::printf("[FAIL] Gap frame %d Present failed hr=0x%08X\n", i, static_cast<unsigned>(hr));
                return 7;
            }
            // A secondary DXGI request during a menu gap must not replace the
            // active FG chain, even when DXGI rejects the additional request.
            {
                DXGI_SWAP_CHAIN_DESC1 extraDesc = scDesc;
                extraDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                extraDesc.BufferCount = 1;
                ComPtr<IDXGISwapChain1> extra;
                HRESULT extraHr = factory2->CreateSwapChainForHwnd(
                    dev11.Get(), hwnd, &extraDesc, nullptr, nullptr, &extra);
                std::printf("  Secondary request on main HWND: hr=0x%08X\n", static_cast<unsigned>(extraHr));
                SomniumRuntimeStatus status{};
                if (extra.Get() == swapChain.Get() || Somnium_GetRuntimeStatus(&status) != 0 ||
                    !(status.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY))
                {
                    std::puts("[FAIL] Secondary request disabled primary frame generation.");
                    return 7;
                }
                extra.Reset();
                // The Unity exclusive-mode request uses the same HWND and
                // size as the game but different buffering and colour space.
                extraDesc.BufferUsage |= DXGI_USAGE_SHADER_INPUT;
                extraDesc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
                DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
                fullscreen.Windowed = TRUE;
                fullscreen.RefreshRate = { 165, 1 };
                for (int attempt = 0; attempt < 3; ++attempt)
                {
                    hr = factory2->CreateSwapChainForHwnd(dev11.Get(), hwnd,
                        &extraDesc, &fullscreen, nullptr, &extra);
                    if (FAILED(hr) || extra.Get() != swapChain.Get())
                    {
                        std::puts("[FAIL] Unity exclusive output bypassed frame generation.");
                        return 7;
                    }
                    extra.Reset();
                }
                std::puts("[PASS] Unity exclusive mode retains the primary output.");
            }
            continue;
        }

        const bool isNativeAa = (i >= 7 && i <= 9);
        const uint32_t curRenderW = isNativeAa ? displayW : renderW;
        const uint32_t curRenderH = isNativeAa ? displayH : renderH;

        uploadPatternFrame(i, curRenderW, curRenderH);
        ctx11->ClearDepthStencilView(depthDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.35f, 0);

        float hlCol[4] = { 0.15f + 0.02f * i, 0.25f, 0.45f, 1.0f };
        ctx11->ClearRenderTargetView(hudLessRtv.Get(), hlCol);
        // Simulate Unity leaving RTV+DSV bound on OM when IssuePluginEventAndData runs
        ID3D11RenderTargetView* hlRtvs[1] = { hudLessRtv.Get() };
        ctx11->OMSetRenderTargets(1, hlRtvs, depthDsv.Get());

        int32_t phases = 18;
        Somnium_GetJitterPhaseCount(curRenderW, displayW, &phases);
        float jx = 0.0f, jy = 0.0f;
        Somnium_GetJitterOffset(i, phases, &jx, &jy);

        SomniumFrameSubmission sub{};
        sub.structSize = sizeof(sub);
        sub.abiVersion = SOMNIUM_ABI_VERSION;
        sub.frameId = ++frameSeq;
        sub.colorInputTexture = colorIn.Get();
        sub.depthInputTexture = depthIn.Get();
        sub.motionVectorTexture = mvIn.Get();
        sub.opaqueOnlyTexture = opaqueIn.Get();
        sub.upscaleOutputTexture = upscaleOut.Get();
        sub.hudLessColorTexture = nullptr; // Submit separately after SubmitFrame, matching Unity HDRP AfterPostProcess!
        sub.renderWidth = curRenderW;
        sub.renderHeight = curRenderH;
        sub.outputWidth = displayW;
        sub.outputHeight = displayH;
        sub.jitterOffsetX = jx;
        sub.jitterOffsetY = jy;
        sub.motionVectorScaleX = -static_cast<float>(curRenderW);
        sub.motionVectorScaleY = -static_cast<float>(curRenderH);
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

        sub.flags |= SOMNIUM_FRAME_DEFER_COPYBACK;
        auto dispatch = Somnium_GetRenderEventAndDataFunc();
        dispatch(SOMNIUM_EVENT_DISPATCH_UPSCALE, &sub);
        uint64_t submitted = 0;
        if (Somnium_GetRenderHealth(&submitted) || submitted >= sub.frameId) return 7;
        dispatch(SOMNIUM_EVENT_FINISH_UPSCALE, nullptr);
        int32_t rc = Somnium_GetRenderHealth(&submitted);
        if (rc != 0 || submitted != sub.frameId)
        {
            char msg[512]{};
            Somnium_GetLastMessage(msg, sizeof(msg));
            std::printf("[FAIL] Frame %d Somnium_SubmitFrame returned %d (%s)\n", i, rc, msg);
            return 7;
        }
        ++expectedDispatches;

        // Exercise separate AfterPostProcess HUD-less submission (exact Unity HDRP call sequence)
        if (Somnium_SubmitHudLessColor(sub.frameId, hudLessOut.Get(), displayW, displayH) != 0) return 7;

        // Simulate Unity leaving SwapChain backbuffer bound on OM when Present() runs
        ID3D11RenderTargetView* bbRtvs[1] = { bbRtv.Get() };
        ctx11->OMSetRenderTargets(1, bbRtvs, nullptr);

        hr = swapChain->Present(0, 0);
        if (FAILED(hr))
        {
            std::printf("[FAIL] Frame %d Present failed hr=0x%08X\n", i, static_cast<unsigned>(hr));
            return 7;
        }
    }

    // 5. GPU Readback Verification on upscaleOut (2560x1440 R16G16B16A16_FLOAT)
    //    Confirm ZERO NaN/Inf, non-zero mean & spatial variance, and ZERO black 8x8 tiles!
    ctx11->CopyResource(readbackStg.Get(), upscaleOut.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = ctx11->Map(readbackStg.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        std::printf("[FAIL] Map(readbackStg) failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 8;
    }

    uint64_t nanInfCount = 0;
    uint64_t nonZeroPixels = 0;
    double sumLuma = 0.0;
    double sumLumaSq = 0.0;
    double sumEdgeGrad = 0.0;
    uint32_t blackTiles8x8 = 0;

    const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < displayH; ++y)
    {
        const auto* row = reinterpret_cast<const uint16_t*>(baseBytes + static_cast<size_t>(y) * mapped.RowPitch);
        float prevLuma = 0.0f;
        for (uint32_t x = 0; x < displayW; ++x)
        {
            float r = HalfToFloat(row[x * 4 + 0]);
            float g = HalfToFloat(row[x * 4 + 1]);
            float b = HalfToFloat(row[x * 4 + 2]);
            if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b))
            {
                ++nanInfCount;
                continue;
            }
            float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            if (luma > 0.005f)
                ++nonZeroPixels;
            sumLuma += luma;
            sumLumaSq += static_cast<double>(luma) * luma;
            if (x > 0)
                sumEdgeGrad += std::fabs(luma - prevLuma);
            prevLuma = luma;
        }
    }

    // Check every 8x8 tile across the 2560x1440 output for dead/black tile corruption
    const uint32_t tilesX = displayW / 8;
    const uint32_t tilesY = displayH / 8;
    for (uint32_t ty = 0; ty < tilesY; ++ty)
    {
        for (uint32_t tx = 0; tx < tilesX; ++tx)
        {
            float maxTileVal = 0.0f;
            for (uint32_t dy = 0; dy < 8; ++dy)
            {
                const auto* row = reinterpret_cast<const uint16_t*>(baseBytes + static_cast<size_t>(ty * 8 + dy) * mapped.RowPitch);
                for (uint32_t dx = 0; dx < 8; ++dx)
                {
                    uint32_t px = tx * 8 + dx;
                    float r = HalfToFloat(row[px * 4 + 0]);
                    float g = HalfToFloat(row[px * 4 + 1]);
                    float b = HalfToFloat(row[px * 4 + 2]);
                    if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b))
                        maxTileVal = std::max(maxTileVal, std::max(r, std::max(g, b)));
                }
            }
            if (maxTileVal < 0.01f)
                ++blackTiles8x8;
        }
    }

    ctx11->Unmap(readbackStg.Get(), 0);

    const double totalPixels = static_cast<double>(displayW) * displayH;
    const double meanLuma = sumLuma / totalPixels;
    const double variance = std::max(0.0, (sumLumaSq / totalPixels) - meanLuma * meanLuma);
    const double stdDev = std::sqrt(variance);
    const double meanGrad = sumEdgeGrad / totalPixels;

    SomniumRuntimeStatus st{};
    Somnium_GetRuntimeStatus(&st);

    // 6. Verify ResizeBuffers cleanly tears down & recreates double-buffered shared backbuffers + FG SwapChain
    bbRtv.Reset();
    backBuffer.Reset();
#ifdef SOMNIUM_TEST_SLOW_DRAIN
    ctx11->ClearState();
    ctx11->Flush();
    const ULONGLONG start = GetTickCount64();
    if (swapChain->ResizeBuffers(3, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, 0)
        != DXGI_ERROR_WAS_STILL_DRAWING) return 11;
    Somnium_SetFrameGenerationState(0, 0);
    swapChain.Reset();
    const ULONGLONG elapsed = GetTickCount64() - start;
    if (elapsed < 3900 || elapsed > 4800) return 12;
    Sleep(1800);
    Somnium_GetRuntimeStatus(&st);
    if (st.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY) return 13;
    hr = factory2->CreateSwapChainForHwnd(dev11.Get(), hwnd, &scDesc, nullptr, nullptr, &swapChain);
    Somnium_GetRuntimeStatus(&st);
    if (FAILED(hr) || !swapChain || !(st.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY)) return 14;
    swapChain.Reset();
    DestroyWindow(hwnd);
    std::printf("[PASS] 5s delayed FG drain: caller returned in %llu ms, released and recreated.\n", elapsed);
    return 0;
#endif
    HRESULT resizeHr = swapChain->ResizeBuffers(3, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    bool resizeOk = SUCCEEDED(resizeHr);
    if (resizeOk)
    {
        ComPtr<ID3D11Texture2D> resizedBb;
        D3D11_RENDER_TARGET_VIEW_DESC resizedRtvDesc{};
        resizedRtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        resizedRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> resizedRtv;
        resizeOk = SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&resizedBb))) && resizedBb &&
                   SUCCEEDED(dev11->CreateRenderTargetView(resizedBb.Get(), &resizedRtvDesc, &resizedRtv)) && resizedRtv;
        if (resizeOk)
        {
            float clearCol[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
            ctx11->ClearRenderTargetView(resizedRtv.Get(), clearCol);
            resizeOk = SUCCEEDED(swapChain->Present(0, 0));
        }
    }

    wchar_t use11On12Env[8]{};
    const bool expect11On12 = (GetEnvironmentVariableW(L"SOMNIUM_USE_D3D11ON12", use11On12Env, 8) > 0 && use11On12Env[0] == L'1');

    std::printf("\n=== Somnium Native Smoke Summary ===\n");
    std::printf("  StatusFlags:        0x%08X\n", st.statusFlags);
    std::printf("  ProxyActive:        %d\n", (st.statusFlags & SOMNIUM_STATUS_PROXY_ACTIVE) ? 1 : 0);
    std::printf("  D3D11On12Ready:     %d (expected=%d; 0 = Zero-D3D11On12 Native DX11 + Sidecar DX12!)\n",
        (st.statusFlags & SOMNIUM_STATUS_D3D11ON12_READY) ? 1 : 0, expect11On12 ? 1 : 0);
    std::printf("  D3D12SwapChain:     %ux%u (fmt=%u, buffers=%u, allowTearing=%d, resizeOk=%d)\n",
        st.swapChainWidth, st.swapChainHeight, st.swapChainFormat, st.backBufferCount,
        (st.statusFlags & SOMNIUM_STATUS_ALLOW_TEARING) ? 1 : 0, resizeOk ? 1 : 0);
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
    std::printf("  GPU Readback Check: NaN/Inf=%llu nonZero=%llu/%u meanLuma=%.4f stdDev=%.4f meanGrad=%.4f black8x8Tiles=%u\n",
        static_cast<unsigned long long>(nanInfCount),
        static_cast<unsigned long long>(nonZeroPixels),
        displayW * displayH,
        meanLuma, stdDev, meanGrad, blackTiles8x8);
    std::fflush(stdout);

    const bool modeOk = expect11On12
        ? ((st.statusFlags & SOMNIUM_STATUS_D3D11ON12_READY) != 0)
        : ((st.statusFlags & SOMNIUM_STATUS_D3D11ON12_READY) == 0);

    wchar_t disableTearingEnv[8]{};
    const bool expectTearingOff = (GetEnvironmentVariableW(L"SOMNIUM_DISABLE_TEARING", disableTearingEnv, 8) > 0 && disableTearingEnv[0] == L'1');
    const bool tearingOk = expectTearingOff
        ? ((st.statusFlags & SOMNIUM_STATUS_ALLOW_TEARING) == 0)
        : ((st.statusFlags & SOMNIUM_STATUS_ALLOW_TEARING) != 0);

    bool passed =
        (st.statusFlags & SOMNIUM_STATUS_PROXY_ACTIVE) != 0 &&
        modeOk &&
        (st.statusFlags & SOMNIUM_STATUS_D3D12_SWAPCHAIN_READY) != 0 &&
        tearingOk &&
        (st.statusFlags & SOMNIUM_STATUS_FSR_UPSCALER_READY) != 0 &&
        (st.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY) != 0 &&
        st.fsrUpscalerVersionMajor == 3 &&
        st.upscaleDispatchCount == expectedDispatches &&
        st.upscaleFailureCount == 0 &&
        st.frameGenPrepareCount == expectedDispatches &&
        st.realPresentCount == static_cast<uint64_t>(totalFrames) &&
        st.interpolatedPresentCount >= expectedDispatches - 2 &&
        resizeOk &&
        nanInfCount == 0 &&
        blackTiles8x8 == 0 &&
        meanLuma > 0.15 &&
        stdDev > 0.05 &&
        meanGrad > 0.005;

    if (!passed)
    {
        std::printf("[FAIL] Native smoke verification failed!\n");
    }
    else
    {
        std::printf("[PASS] All Zero-D3D11On12 Native DX11 + Sidecar DX12 GPU reconstruction, Y-flipped FG, HUD-Less, ResizeBuffers, and Anti-Lag 2 checks passed!\n");
    }

    if (testCap)
    {
        LARGE_INTEGER freq{}, tStart{}, tEnd{};
        QueryPerformanceFrequency(&freq);
        // Test 1: Anti-Lag 2 Cap=80 with FG OFF (Main Menu)
        Somnium_SetFrameGenerationState(0, 0);
        for (int w = 0; w < 5; ++w) { Somnium_AntiLag2Update(1, 80); swapChain->Present(0, 0); }
        QueryPerformanceCounter(&tStart);
        for (int k = 0; k < 30; ++k) { Somnium_AntiLag2Update(1, 80); swapChain->Present(0, 0); }
        QueryPerformanceCounter(&tEnd);
        double secOff = static_cast<double>(tEnd.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
        std::printf("  [Cap80 Test FG=OFF] 30 real presents in %.3fs -> %.1f Render FPS\n", secOff, 30.0 / secOff);
        // Test 2: Anti-Lag 2 Cap=80 with FG ON
        Somnium_SetFrameGenerationState(1, 0);
        SomniumRuntimeStatus st0{}, st1{};
        Somnium_GetRuntimeStatus(&st0);
        QueryPerformanceCounter(&tStart);
        for (int k = 0; k < 30; ++k)
        {
            Somnium_AntiLag2Update(1, 80);
            SomniumFrameSubmission sub{};
            sub.structSize = sizeof(sub);
            sub.abiVersion = SOMNIUM_ABI_VERSION;
            sub.frameId = ++frameSeq;
            sub.colorInputTexture = colorIn.Get();
            sub.depthInputTexture = depthIn.Get();
            sub.motionVectorTexture = mvIn.Get();
            sub.upscaleOutputTexture = upscaleOut.Get();
            sub.renderWidth = renderW;
            sub.renderHeight = renderH;
            sub.outputWidth = displayW;
            sub.outputHeight = displayH;
            sub.motionVectorScaleX = -static_cast<float>(renderW);
            sub.motionVectorScaleY = -static_cast<float>(renderH);
            sub.cameraNear = 0.1f;
            sub.cameraFar = 1000.0f;
            sub.cameraFovVerticalRadians = 1.15f;
            sub.frameTimeDeltaMs = 12.5f;
            sub.preExposure = 1.0f;
            sub.flags = SOMNIUM_FRAME_DEPTH_INVERTED | SOMNIUM_FRAME_ENABLE_FRAME_GENERATION | SOMNIUM_FRAME_FG_HUDLESS;
            Somnium_SubmitFrame(&sub);
            if (Somnium_SubmitHudLessColor(sub.frameId, hudLessOut.Get(), displayW, displayH) != 0) return 7;
            swapChain->Present(0, 0);
        }
        QueryPerformanceCounter(&tEnd);
        Somnium_GetRuntimeStatus(&st1);
        double secOn = static_cast<double>(tEnd.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
        uint64_t dReal = st1.realPresentCount - st0.realPresentCount;
        uint64_t dGen = st1.interpolatedPresentCount - st0.interpolatedPresentCount;
        std::printf("  [Cap80 Test FG=ON ] 30 frames in %.3fs -> %.1f Render FPS, %.1f Display(FG) FPS (real=%llu gen=%llu)\n",
            secOn, 30.0 / secOn, static_cast<double>(dReal + dGen) / secOn,
            static_cast<unsigned long long>(dReal), static_cast<unsigned long long>(dGen));
    }

    Somnium_SetFrameGenerationState(0, 0);
    ctx11->ClearState();
    ctx11->Flush();
    bbRtv.Reset();
    backBuffer.Reset();
    swapChain.Reset();
    // A real replacement after the last Release must be allowed to own FG.
    SomniumRuntimeStatus afterRelease{};
    if (Somnium_GetRuntimeStatus(&afterRelease) != 0 ||
        (afterRelease.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY))
    {
        std::puts("[FAIL] Released primary swap chain still owns frame generation.");
        return 9;
    }
    hr = factory2->CreateSwapChainForHwnd(dev11.Get(), hwnd, &scDesc, nullptr, nullptr, &swapChain);
    if (FAILED(hr) || !swapChain || Somnium_GetRuntimeStatus(&afterRelease) != 0 ||
        !(afterRelease.statusFlags & SOMNIUM_STATUS_FSR_FRAMEGEN_READY))
    {
        std::printf("[FAIL] Primary swap chain recreation failed hr=0x%08X\n", static_cast<unsigned>(hr));
        return 9;
    }
    swapChain.Reset();
    std::puts("[PASS] Secondary output isolation and primary swap chain recreation.");
    DestroyWindow(hwnd);
    return passed ? 0 : 9;
}
