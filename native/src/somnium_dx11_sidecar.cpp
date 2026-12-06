#include "somnium_internal.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>

namespace somnium {

namespace {

using PfnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

static constexpr const char* kDepthExtractHlsl = R"(
Texture2D<float> gDepthIn : register(t0);
RWTexture2D<float> gDepthOut : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    uint w, h;
    gDepthOut.GetDimensions(w, h);
    if (dtid.x < w && dtid.y < h)
    {
        gDepthOut[dtid.xy] = gDepthIn.Load(int3(dtid.xy, 0));
    }
}
)";

// Y-flips Unity D3D11 offscreen depth (row 0 = bottom) & motion vectors over [0..gRenderW-1] x [0..gRenderH-1]
// into right-side-up (row 0 = top) textures matching the DXGI SwapChain backbuffer & Y-flipped HUD-Less color.
static constexpr const char* kFgFlipHlsl = R"(
cbuffer FgFlipParams : register(b0)
{
    uint gRenderW;
    uint gRenderH;
    uint gPad0;
    uint gPad1;
};

Texture2D<float> gDepthIn : register(t0);
Texture2D<float2> gMvIn : register(t1);
RWTexture2D<float> gFgDepthOut : register(u0);
RWTexture2D<float2> gFgMvOut : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x < gRenderW && dtid.y < gRenderH)
    {
        uint srcY = (gRenderH - 1u) - dtid.y;
        int3 srcCoord = int3(dtid.x, srcY, 0);
        gFgDepthOut[dtid.xy] = gDepthIn.Load(srcCoord);
        gFgMvOut[dtid.xy] = gMvIn.Load(srcCoord);
    }
}
)";

struct FgFlipCbData
{
    uint32_t renderW;
    uint32_t renderH;
    uint32_t pad0;
    uint32_t pad1;
};

DXGI_FORMAT ResolveSharedConcreteFormat(DXGI_FORMAT srcFmt, bool isMv)
{
    switch (srcFmt)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return isMv && srcFmt == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R16G16_FLOAT : srcFmt;
    }
}

bool NeedsDepthShaderExtract(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return fmt;
    }
}

// RAII helper: saves and restores OM RTVs/DSV plus CS shader, CB[0], SRV[0..1], UAV[0..1]
// so Unity's D3D11 pipeline state is 100% untouched and OM-bound DSV/RTVs never null out our CS SRVs.
struct ScopedDx11ComputeState
{
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ComPtr<ID3D11ComputeShader> prevCs;
    ID3D11ClassInstance* prevInstances[8]{};
    UINT prevInstanceCount = 8;
    ID3D11Buffer* prevCb[1]{};
    ID3D11ShaderResourceView* prevSrvs[2]{};
    ID3D11UnorderedAccessView* prevUavs[2]{};

    explicit ScopedDx11ComputeState(ID3D11DeviceContext* c) : ctx(c)
    {
        if (!ctx) return;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ctx->CSGetShader(&prevCs, prevInstances, &prevInstanceCount);
        ctx->CSGetConstantBuffers(0, 1, prevCb);
        ctx->CSGetShaderResources(0, 2, prevSrvs);
        ctx->CSGetUnorderedAccessViews(0, 2, prevUavs);
    }

    ~ScopedDx11ComputeState()
    {
        if (!ctx) return;
        ctx->CSSetUnorderedAccessViews(0, 2, prevUavs, nullptr);
        ctx->CSSetShaderResources(0, 2, prevSrvs);
        ctx->CSSetConstantBuffers(0, 1, prevCb);
        ctx->CSSetShader(prevCs.Get(), prevInstances, prevInstanceCount);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);

        for (auto*& r : prevRtvs) { if (r) { r->Release(); r = nullptr; } }
        if (prevDsv) { prevDsv->Release(); prevDsv = nullptr; }
        for (UINT i = 0; i < prevInstanceCount; ++i) { if (prevInstances[i]) { prevInstances[i]->Release(); prevInstances[i] = nullptr; } }
        if (prevCb[0]) { prevCb[0]->Release(); prevCb[0] = nullptr; }
        for (auto*& s : prevSrvs) { if (s) { s->Release(); s = nullptr; } }
        for (auto*& u : prevUavs) { if (u) { u->Release(); u = nullptr; } }
    }
};

struct SharedSlot
{
    ComPtr<ID3D12Resource> res12;
    ComPtr<ID3D11Texture2D> tex11;
    ComPtr<ID3D11UnorderedAccessView> uav11;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_FLAGS flags12 = D3D12_RESOURCE_FLAG_NONE;

    void Reset()
    {
        uav11.Reset();
        tex11.Reset();
        res12.Reset();
        width = height = 0;
        format = DXGI_FORMAT_UNKNOWN;
        flags12 = D3D12_RESOURCE_FLAG_NONE;
    }

    bool Matches(uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS f12) const
    {
        return res12 && tex11 && width == w && height == h && format == fmt && flags12 == f12;
    }

    bool Ensure(
        ID3D12Device* dev12,
        ID3D11Device5* dev11_5,
        uint32_t w,
        uint32_t h,
        DXGI_FORMAT fmt,
        D3D12_RESOURCE_FLAGS f12,
        bool createDx11Uav,
        const char* label)
    {
        if (Matches(w, h, fmt, f12) && (!createDx11Uav || uav11))
            return true;

        Reset();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc = { 1, 0 };
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if ((f12 & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 || createDx11Uav)
            td.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

        HRESULT hr = dev11_5->CreateTexture2D(&td, nullptr, &tex11);
        if (FAILED(hr) || !tex11)
        {
            LogError("Dx11Sidecar: CreateTexture2D(%s, %ux%u fmt=%u bind=0x%X) failed hr=0x%08X",
                label, w, h, static_cast<unsigned>(fmt), td.BindFlags, static_cast<unsigned>(hr));
            Reset();
            return false;
        }

        ComPtr<IDXGIResource1> dxgiRes;
        hr = tex11.As(&dxgiRes);
        HANDLE sharedHandle = nullptr;
        if (SUCCEEDED(hr) && dxgiRes)
            hr = dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
        if (FAILED(hr) || !sharedHandle)
        {
            LogError("Dx11Sidecar: IDXGIResource1::CreateSharedHandle(%s) failed hr=0x%08X", label, static_cast<unsigned>(hr));
            Reset();
            return false;
        }

        hr = dev12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&res12));
        CloseHandle(sharedHandle);
        if (FAILED(hr) || !res12)
        {
            LogError("Dx11Sidecar: ID3D12Device::OpenSharedHandle(%s, fmt=%u) failed hr=0x%08X",
                label, static_cast<unsigned>(fmt), static_cast<unsigned>(hr));
            Reset();
            return false;
        }

        if (createDx11Uav)
        {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = fmt;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            uavDesc.Texture2D.MipSlice = 0;
            hr = dev11_5->CreateUnorderedAccessView(tex11.Get(), &uavDesc, &uav11);
            if (FAILED(hr) || !uav11)
            {
                LogError("Dx11Sidecar: CreateUnorderedAccessView(%s) failed hr=0x%08X", label, static_cast<unsigned>(hr));
                Reset();
                return false;
            }
        }

        width = w;
        height = h;
        format = fmt;
        flags12 = f12;
        return true;
    }
};

} // namespace

struct SomniumRuntime::Dx11Sidecar
{
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11Device5> dev11_5;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D11DeviceContext4> ctx11_4;

    ComPtr<ID3D12Device> dev12;
    ComPtr<ID3D12CommandQueue> queue12;
    ComPtr<ID3D12CommandAllocator> cmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12InfoQueue> infoQueue;

    ComPtr<ID3D12Fence> sharedFence12;
    ComPtr<ID3D11Fence> sharedFence11;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceVal = 0;
    uint64_t lastDx12DoneVal = 0;
    uint64_t lastCopyBackVal = 0;
    uint64_t lastHudLessDx12Val = 0;

    // D3D11 compute shaders for R32_FLOAT depth extraction (unflipped SR) and Y-flipped FG depth+MV
    ComPtr<ID3D11ComputeShader> depthExtractCs;
    ComPtr<ID3D11ComputeShader> fgFlipCs;
    ComPtr<ID3D11Buffer> fgFlipCb;

    ID3D11Texture2D* cachedDepthSrcRaw = nullptr;
    uint32_t cachedDepthW = 0;
    uint32_t cachedDepthH = 0;
    DXGI_FORMAT cachedDepthFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> cachedDepthSrv;

    ID3D11Texture2D* cachedMvSrcRaw = nullptr;
    uint32_t cachedMvW = 0;
    uint32_t cachedMvH = 0;
    DXGI_FORMAT cachedMvFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> cachedMvSrv;

    SharedSlot colorSlot;
    SharedSlot depthSlot;
    SharedSlot mvSlot;
    SharedSlot opaqueSlot;
    SharedSlot outputSlot;
    SharedSlot fgDepthSlot;
    SharedSlot fgMvSlot;
    SharedSlot hudLessSlot;

    bool initialized = false;
    bool failedPermanently = false;
    bool loggedFirstDescs = false;

    void WaitDx12FenceCpu(uint64_t targetVal)
    {
        if (targetVal == 0 || !sharedFence12 || !fenceEvent)
            return;
        if (sharedFence12->GetCompletedValue() < targetVal)
        {
            if (SUCCEEDED(sharedFence12->SetEventOnCompletion(targetVal, fenceEvent)))
            {
                WaitForSingleObject(fenceEvent, 2000);
            }
        }
    }

    void WaitIdle()
    {
        if (lastDx12DoneVal > 0)
            WaitDx12FenceCpu(lastDx12DoneVal);
        if (lastCopyBackVal > 0)
            WaitDx12FenceCpu(lastCopyBackVal);
        if (lastHudLessDx12Val > 0)
            WaitDx12FenceCpu(lastHudLessDx12Val);
    }

    bool CompileComputeShader(const char* hlsl, const char* sourceName, ComPtr<ID3D11ComputeShader>& outCs)
    {
        if (outCs)
            return true;

        HMODULE compilerMod = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!compilerMod)
        {
            LogError("Dx11Sidecar: failed to load d3dcompiler_47.dll.");
            return false;
        }

        auto pfnCompile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(compilerMod, "D3DCompile"));
        if (!pfnCompile)
        {
            LogError("Dx11Sidecar: D3DCompile export not found.");
            return false;
        }

        ComPtr<ID3DBlob> codeBlob;
        ComPtr<ID3DBlob> errBlob;
        HRESULT hr = pfnCompile(
            hlsl,
            std::strlen(hlsl),
            sourceName,
            nullptr,
            nullptr,
            "main",
            "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3,
            0,
            &codeBlob,
            &errBlob);
        if (FAILED(hr) || !codeBlob)
        {
            LogError("Dx11Sidecar: D3DCompile(%s) failed hr=0x%08X (%s)",
                sourceName, static_cast<unsigned>(hr),
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "");
            return false;
        }

        hr = dev11->CreateComputeShader(codeBlob->GetBufferPointer(), codeBlob->GetBufferSize(), nullptr, &outCs);
        if (FAILED(hr) || !outCs)
        {
            LogError("Dx11Sidecar: CreateComputeShader(%s) failed hr=0x%08X", sourceName, static_cast<unsigned>(hr));
            return false;
        }
        return true;
    }

    bool EnsureFgFlipResources()
    {
        if (!CompileComputeShader(kFgFlipHlsl, "somnium_fg_flip.hlsl", fgFlipCs))
            return false;
        if (!fgFlipCb)
        {
            D3D11_BUFFER_DESC cbDesc{};
            cbDesc.ByteWidth = sizeof(FgFlipCbData);
            cbDesc.Usage = D3D11_USAGE_DYNAMIC;
            cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            HRESULT hr = dev11->CreateBuffer(&cbDesc, nullptr, &fgFlipCb);
            if (FAILED(hr) || !fgFlipCb)
            {
                LogError("Dx11Sidecar: CreateBuffer(fgFlipCb) failed hr=0x%08X", static_cast<unsigned>(hr));
                return false;
            }
        }
        return true;
    }

    bool EnsureDepthSrv(ID3D11Texture2D* srcDepth, const D3D11_TEXTURE2D_DESC& srcDesc)
    {
        if (cachedDepthSrcRaw == srcDepth &&
            cachedDepthW == srcDesc.Width &&
            cachedDepthH == srcDesc.Height &&
            cachedDepthFmt == srcDesc.Format &&
            cachedDepthSrv)
        {
            return true;
        }

        cachedDepthSrv.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = ResolveDepthSrvFormat(srcDesc.Format);
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        HRESULT hr = dev11->CreateShaderResourceView(srcDepth, &srvDesc, &cachedDepthSrv);
        if (FAILED(hr) || !cachedDepthSrv)
        {
            LogError("Dx11Sidecar: CreateShaderResourceView(depth fmt=%u -> srvFmt=%u) failed hr=0x%08X",
                static_cast<unsigned>(srcDesc.Format), static_cast<unsigned>(srvDesc.Format), static_cast<unsigned>(hr));
            return false;
        }
        cachedDepthSrcRaw = srcDepth;
        cachedDepthW = srcDesc.Width;
        cachedDepthH = srcDesc.Height;
        cachedDepthFmt = srcDesc.Format;
        return true;
    }

    bool EnsureMvSrv(ID3D11Texture2D* srcMv, const D3D11_TEXTURE2D_DESC& srcDesc)
    {
        if (cachedMvSrcRaw == srcMv &&
            cachedMvW == srcDesc.Width &&
            cachedMvH == srcDesc.Height &&
            cachedMvFmt == srcDesc.Format &&
            cachedMvSrv)
        {
            return true;
        }

        cachedMvSrv.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = ResolveSharedConcreteFormat(srcDesc.Format, true);
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        HRESULT hr = dev11->CreateShaderResourceView(srcMv, &srvDesc, &cachedMvSrv);
        if (FAILED(hr) || !cachedMvSrv)
        {
            LogError("Dx11Sidecar: CreateShaderResourceView(mv fmt=%u -> srvFmt=%u) failed hr=0x%08X",
                static_cast<unsigned>(srcDesc.Format), static_cast<unsigned>(srvDesc.Format), static_cast<unsigned>(hr));
            return false;
        }
        cachedMvSrcRaw = srcMv;
        cachedMvW = srcDesc.Width;
        cachedMvH = srcDesc.Height;
        cachedMvFmt = srcDesc.Format;
        return true;
    }

    void CopyRenderRect(
        ID3D11Texture2D* dst,
        ID3D11Texture2D* src,
        const D3D11_TEXTURE2D_DESC& srcDesc,
        uint32_t renderW,
        uint32_t renderH)
    {
        const uint32_t copyW = (renderW > 0 && renderW < srcDesc.Width) ? renderW : srcDesc.Width;
        const uint32_t copyH = (renderH > 0 && renderH < srcDesc.Height) ? renderH : srcDesc.Height;
        if (copyW < srcDesc.Width || copyH < srcDesc.Height)
        {
            D3D11_BOX box{ 0, 0, 0, copyW, copyH, 1 };
            ctx11->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
        }
        else
        {
            ctx11->CopyResource(dst, src);
        }
    }

    bool CopyOrExtractDepth(ID3D11Texture2D* srcDepth, const D3D11_TEXTURE2D_DESC& srcDesc, uint32_t renderW, uint32_t renderH)
    {
        if (!NeedsDepthShaderExtract(srcDesc.Format))
        {
            CopyRenderRect(depthSlot.tex11.Get(), srcDepth, srcDesc, renderW, renderH);
            return true;
        }

        if (!CompileComputeShader(kDepthExtractHlsl, "somnium_depth_extract.hlsl", depthExtractCs) || !depthSlot.uav11)
            return false;
        if (!EnsureDepthSrv(srcDepth, srcDesc))
            return false;

        const uint32_t extractW = (renderW > 0 && renderW < srcDesc.Width) ? renderW : srcDesc.Width;
        const uint32_t extractH = (renderH > 0 && renderH < srcDesc.Height) ? renderH : srcDesc.Height;

        ScopedDx11ComputeState saved(ctx11.Get());
        ID3D11ShaderResourceView* srvs[1] = { cachedDepthSrv.Get() };
        ID3D11UnorderedAccessView* uavs[1] = { depthSlot.uav11.Get() };
        ctx11->CSSetShader(depthExtractCs.Get(), nullptr, 0);
        ctx11->CSSetShaderResources(0, 1, srvs);
        ctx11->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

        ctx11->Dispatch((extractW + 7u) / 8u, (extractH + 7u) / 8u, 1);
        return true;
    }

    bool FlipDepthAndMvForFg(
        ID3D11Texture2D* srcDepth,
        const D3D11_TEXTURE2D_DESC& depthDesc,
        ID3D11Texture2D* srcMv,
        const D3D11_TEXTURE2D_DESC& mvDesc,
        uint32_t renderW,
        uint32_t renderH)
    {
        if (!EnsureFgFlipResources() || !fgDepthSlot.uav11 || !fgMvSlot.uav11)
            return false;
        if (!EnsureDepthSrv(srcDepth, depthDesc) || !EnsureMvSrv(srcMv, mvDesc))
            return false;

        const uint32_t flipW = std::min<uint32_t>(renderW, std::min<uint32_t>(depthDesc.Width, mvDesc.Width));
        const uint32_t flipH = std::min<uint32_t>(renderH, std::min<uint32_t>(depthDesc.Height, mvDesc.Height));
        if (flipW == 0 || flipH == 0)
            return false;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx11->Map(fgFlipCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
            return false;
        auto* params = static_cast<FgFlipCbData*>(mapped.pData);
        params->renderW = flipW;
        params->renderH = flipH;
        params->pad0 = 0;
        params->pad1 = 0;
        ctx11->Unmap(fgFlipCb.Get(), 0);

        ScopedDx11ComputeState saved(ctx11.Get());
        ID3D11Buffer* cbs[1] = { fgFlipCb.Get() };
        ID3D11ShaderResourceView* srvs[2] = { cachedDepthSrv.Get(), cachedMvSrv.Get() };
        ID3D11UnorderedAccessView* uavs[2] = { fgDepthSlot.uav11.Get(), fgMvSlot.uav11.Get() };
        ctx11->CSSetShader(fgFlipCs.Get(), nullptr, 0);
        ctx11->CSSetConstantBuffers(0, 1, cbs);
        ctx11->CSSetShaderResources(0, 2, srvs);
        ctx11->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);

        ctx11->Dispatch((flipW + 7u) / 8u, (flipH + 7u) / 8u, 1);
        return true;
    }

    void Shutdown()
    {
        WaitIdle();
        cachedMvSrv.Reset();
        cachedMvSrcRaw = nullptr;
        cachedDepthSrv.Reset();
        cachedDepthSrcRaw = nullptr;
        fgFlipCb.Reset();
        fgFlipCs.Reset();
        depthExtractCs.Reset();
        hudLessSlot.Reset();
        fgMvSlot.Reset();
        fgDepthSlot.Reset();
        colorSlot.Reset();
        depthSlot.Reset();
        mvSlot.Reset();
        opaqueSlot.Reset();
        outputSlot.Reset();
        cmdList.Reset();
        cmdAlloc.Reset();
        sharedFence11.Reset();
        sharedFence12.Reset();
        if (fenceEvent)
        {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
        infoQueue.Reset();
        queue12.Reset();
        dev12.Reset();
        ctx11_4.Reset();
        ctx11.Reset();
        dev11_5.Reset();
        dev11.Reset();
        initialized = false;
    }
};

bool SomniumRuntime::EnsureDx11SidecarReady(ID3D11Device* dev11, ID3D11DeviceContext* ctx11)
{
    if (!dev11)
        return false;

    if (!dx11Sidecar_)
        dx11Sidecar_ = new Dx11Sidecar();

    auto* s = dx11Sidecar_;
    if (s->initialized)
        return true;
    if (s->failedPermanently)
        return false;

    s->dev11 = dev11;
    if (ctx11)
        s->ctx11 = ctx11;
    else
        s->dev11->GetImmediateContext(&s->ctx11);

    if (!s->ctx11 ||
        FAILED(s->dev11.As(&s->dev11_5)) || !s->dev11_5 ||
        FAILED(s->ctx11.As(&s->ctx11_4)) || !s->ctx11_4)
    {
        LogError("Dx11Sidecar: ID3D11Device5 / ID3D11DeviceContext4 unavailable (requires Windows 10 1703+).");
        s->failedPermanently = true;
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(s->dev11.As(&dxgiDev)) && dxgiDev)
    {
        dxgiDev->GetAdapter(&adapter);
    }
    if (adapter)
    {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc)))
        {
            char nameUtf8[256]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nameUtf8, static_cast<int>(sizeof(nameUtf8)), nullptr, nullptr);
            LogInfo("Dx11Sidecar (Native DX11 + Sidecar DX12, ZERO D3D11On12) initializing on adapter: %s (VendorId=0x%04X, DeviceId=0x%04X)",
                nameUtf8, desc.VendorId, desc.DeviceId);
        }
    }

    bool debugLayerActive = false;
    if (d3d12DebugRequested_)
    {
        ComPtr<ID3D12Debug> debugCtrl;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugCtrl))) && debugCtrl)
        {
            debugCtrl->EnableDebugLayer();
            debugLayerActive = true;
            LogInfo("Dx11Sidecar: D3D12 Debug Layer ENABLED on sidecar DX12 device.");
        }
        else
        {
            LogWarn("Dx11Sidecar: D3D12 Debug Layer requested, but D3D12GetDebugInterface failed.");
        }
    }
    d3d12DebugEnabled_ = debugLayerActive;

    HRESULT hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s->dev12));
    if (FAILED(hr) || !s->dev12)
    {
        LogError("Dx11Sidecar: D3D12CreateDevice failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }

    if (debugLayerActive)
    {
        ComPtr<ID3D12InfoQueue1> iq1;
        if (SUCCEEDED(s->dev12.As(&iq1)) && iq1)
        {
            DWORD cookie = 0;
            iq1->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR desc, void*) {
                    if (sev <= D3D12_MESSAGE_SEVERITY_ERROR)
                        LogError("[DX12-SIDECAR sev=%d id=%d] %s", static_cast<int>(sev), static_cast<int>(id), desc ? desc : "");
                    else if (sev == D3D12_MESSAGE_SEVERITY_WARNING)
                        LogWarn("[DX12-SIDECAR sev=%d id=%d] %s", static_cast<int>(sev), static_cast<int>(id), desc ? desc : "");
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE,
                nullptr,
                &cookie);
        }
        else if (SUCCEEDED(s->dev12.As(&s->infoQueue)) && s->infoQueue)
        {
            infoQueue_ = s->infoQueue;
        }
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s->dev12->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&s->queue12));
    if (FAILED(hr) || !s->queue12)
    {
        LogError("Dx11Sidecar: CreateCommandQueue failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }

    hr = s->dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s->cmdAlloc));
    if (SUCCEEDED(hr))
        hr = s->dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->cmdAlloc.Get(), nullptr, IID_PPV_ARGS(&s->cmdList));
    if (FAILED(hr) || !s->cmdList)
    {
        LogError("Dx11Sidecar: CreateCommandAllocator/List failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }
    s->cmdList->Close();

    hr = s->dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s->sharedFence12));
    if (FAILED(hr) || !s->sharedFence12)
    {
        LogError("Dx11Sidecar: CreateFence(SHARED) failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }

    HANDLE hFence = nullptr;
    hr = s->dev12->CreateSharedHandle(s->sharedFence12.Get(), nullptr, GENERIC_ALL, nullptr, &hFence);
    if (FAILED(hr) || !hFence)
    {
        LogError("Dx11Sidecar: CreateSharedHandle(fence) failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }

    hr = s->dev11_5->OpenSharedFence(hFence, IID_PPV_ARGS(&s->sharedFence11));
    CloseHandle(hFence);
    if (FAILED(hr) || !s->sharedFence11)
    {
        LogError("Dx11Sidecar: OpenSharedFence failed hr=0x%08X", static_cast<unsigned>(hr));
        s->failedPermanently = true;
        return false;
    }

    s->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s->fenceEvent)
    {
        s->failedPermanently = true;
        return false;
    }

    // Publish sidecar DX12 device & queue on SomniumRuntime so Upscaler, FrameGen, and SwapChainProxy share them
    d3d12Device_ = s->dev12;
    d3d12Queue_ = s->queue12;

    if (!upscaler_.Initialize(s->dev12.Get(), s->queue12.Get(), &ffx_))
    {
        LogError("Dx11Sidecar: FsrUpscalerEngine::Initialize failed.");
        s->failedPermanently = true;
        return false;
    }

    frameGen_.Initialize(s->dev12.Get(), s->queue12.Get(), &ffx_, &antiLag2_);

    if (enableAntiLag2_)
    {
        if (proxyActive_ && !disableSwapChainProxy_)
        {
            // Presentation happens through our Sidecar DX12 SwapChain (FrameInterpolationSwapChain),
            // so Anti-Lag 2 MUST bind to the Sidecar DX12 device (paired with MarkEndOfFrameRendering + SetFrameGenFrameType)
            // in order to observe Present() and enforce low-latency pacing & MaxFps!
            if (!antiLag2_.Initialize(s->dev12.Get()))
            {
                antiLag2_.InitializeDx11();
            }
        }
        else
        {
            antiLag2_.InitializeDx11();
        }
    }
    else
    {
        LogInfo("AMD Anti-Lag 2 disabled via native config.");
    }

    s->initialized = true;
    LogInfo("Dx11Sidecar active! Native DX11 game + isolated Sidecar DX12 (FSR SR + FSR 3 FG + Shared GPU Fence, ZERO D3D11On12).");
    return true;
}

void SomniumRuntime::ShutdownDx11Sidecar()
{
    if (dx11Sidecar_)
    {
        dx11Sidecar_->Shutdown();
        delete dx11Sidecar_;
        dx11Sidecar_ = nullptr;
    }
}

int32_t SomniumRuntime::SubmitHudLessViaDx11SidecarLocked(
    uint64_t frameId,
    ID3D11Texture2D* unityHudLess,
    uint32_t width,
    uint32_t height)
{
    auto* s = dx11Sidecar_;
    if (!s || !s->initialized || s->failedPermanently || !unityHudLess || width == 0 || height == 0)
        return -1;

    D3D11_TEXTURE2D_DESC hlDesc{};
    unityHudLess->GetDesc(&hlDesc);
    const uint32_t copyW = std::min<uint32_t>(width, hlDesc.Width);
    const uint32_t copyH = std::min<uint32_t>(height, hlDesc.Height);
    if (copyW == 0 || copyH == 0)
        return -1;

    const DXGI_FORMAT hlFmt = ResolveSharedConcreteFormat(hlDesc.Format, false);

    // Ensure previous frame's DX12 copy from hudLessSlot completed before DX11 overwrites it
    s->WaitDx12FenceCpu(s->lastHudLessDx12Val);

    if (!s->hudLessSlot.Matches(copyW, copyH, hlFmt, D3D12_RESOURCE_FLAG_NONE))
    {
        s->WaitIdle();
        if (!s->hudLessSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), copyW, copyH, hlFmt, D3D12_RESOURCE_FLAG_NONE, false, "hudLess"))
            return -4;
    }

    // 1. Native DX11 copies Unity's right-side-up _hudLessSrgbRt -> shared R8G8B8A8_UNORM slot
    if (copyW == hlDesc.Width && copyH == hlDesc.Height)
    {
        s->ctx11->CopyResource(s->hudLessSlot.tex11.Get(), unityHudLess);
    }
    else
    {
        D3D11_BOX srcBox{ 0, 0, 0, copyW, copyH, 1 };
        s->ctx11->CopySubresourceRegion(s->hudLessSlot.tex11.Get(), 0, 0, 0, 0, unityHudLess, 0, &srcBox);
    }

    const uint64_t hlReadyVal = ++s->fenceVal;
    if (FAILED(s->ctx11_4->Signal(s->sharedFence11.Get(), hlReadyVal)))
        return -4;
    s->ctx11->Flush();

    // 2. Sidecar DX12 waits for DX11 copy, then copies into FsrFrameGenEngine's 4-slot hudLessCopies_ ring
    s->queue12->Wait(s->sharedFence12.Get(), hlReadyVal);
    const bool ok = frameGen_.SubmitHudLessColorFromD3D12(frameId, s->hudLessSlot.res12.Get(), copyW, copyH);

    const uint64_t hlDoneVal = ++s->fenceVal;
    if (SUCCEEDED(s->queue12->Signal(s->sharedFence12.Get(), hlDoneVal)))
    {
        s->lastHudLessDx12Val = hlDoneVal;
    }
    return ok ? 0 : -4;
}

int32_t SomniumRuntime::SubmitHudLessViaDx11Sidecar(uint64_t frameId, void* hudLessD3D11Texture, uint32_t width, uint32_t height)
{
    if (!enableHudLess_)
        return 0;
    if (!hudLessD3D11Texture || width == 0 || height == 0)
        return -1;

    std::lock_guard<std::mutex> lock(submitMutex_);
    auto* unityHudLess = static_cast<ID3D11Texture2D*>(hudLessD3D11Texture);
    if (!dx11Sidecar_ || !dx11Sidecar_->initialized)
    {
        ComPtr<ID3D11Device> dev;
        unityHudLess->GetDevice(&dev);
        if (!EnsureDx11SidecarReady(dev.Get(), nullptr))
            return -5;
    }
    return SubmitHudLessViaDx11SidecarLocked(frameId, unityHudLess, width, height);
}

int32_t SomniumRuntime::SubmitFrameViaDx11Sidecar(const SomniumFrameSubmission* submission)
{
    EnsureInitialized();

    const bool wantUpscale =
        submission->colorInputTexture != nullptr &&
        submission->depthInputTexture != nullptr &&
        submission->motionVectorTexture != nullptr &&
        submission->upscaleOutputTexture != nullptr;
    const bool wantFgInput =
        submission->depthInputTexture != nullptr &&
        submission->motionVectorTexture != nullptr &&
        ((submission->flags & SOMNIUM_FRAME_ENABLE_FRAME_GENERATION) != 0);

    if (!wantUpscale && !wantFgInput)
        return 0;

    std::lock_guard<std::mutex> lock(submitMutex_);

    auto* unityColor = static_cast<ID3D11Texture2D*>(submission->colorInputTexture);
    auto* unityDepth = static_cast<ID3D11Texture2D*>(submission->depthInputTexture);
    auto* unityMv = static_cast<ID3D11Texture2D*>(submission->motionVectorTexture);
    auto* unityOutput = static_cast<ID3D11Texture2D*>(submission->upscaleOutputTexture);
    auto* unityOpaque = static_cast<ID3D11Texture2D*>(submission->opaqueOnlyTexture);

    if (!dx11Sidecar_ || !dx11Sidecar_->initialized)
    {
        ComPtr<ID3D11Device> probedDev;
        ID3D11Texture2D* probeTex = unityColor ? unityColor : unityDepth;
        if (probeTex)
            probeTex->GetDevice(&probedDev);
        if (!EnsureDx11SidecarReady(probedDev.Get(), nullptr))
        {
            lastErrorCode_.store(-5, std::memory_order_relaxed);
            return -5;
        }
    }

    auto* s = dx11Sidecar_;
    if (s->failedPermanently)
    {
        lastErrorCode_.store(-5, std::memory_order_relaxed);
        return -5;
    }

    const bool wantAutoReactive =
        wantUpscale &&
        ((submission->flags & SOMNIUM_FRAME_ENABLE_AUTO_REACTIVE) != 0) &&
        unityOpaque != nullptr;

    bool upscalePrepared = false;
    bool upscaleFailed = false;
    if (wantUpscale)
    {
        if (upscaler_.PrepareForDispatch(*submission, wantAutoReactive))
        {
            upscalePrepared = true;
        }
        else
        {
            upscaleFailed = true;
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
            lastErrorCode_.store(-4, std::memory_order_relaxed);
        }
    }

    uint64_t targetFgFrameId = 0;
    const bool fgPrepared = frameGen_.BeginPrepareFrame(*submission, targetFgFrameId);

    if (!upscalePrepared && !fgPrepared)
    {
        return upscaleFailed ? -4 : 0;
    }

    D3D11_TEXTURE2D_DESC colorDesc{}, depthDesc{}, mvDesc{}, outDesc{}, opaqueDesc{};
    unityDepth->GetDesc(&depthDesc);
    unityMv->GetDesc(&mvDesc);
    if (upscalePrepared)
    {
        unityColor->GetDesc(&colorDesc);
        unityOutput->GetDesc(&outDesc);
        if (wantAutoReactive)
            unityOpaque->GetDesc(&opaqueDesc);
    }

    const DXGI_FORMAT colorFmt = upscalePrepared ? ResolveSharedConcreteFormat(colorDesc.Format, false) : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT mvFmt = ResolveSharedConcreteFormat(mvDesc.Format, true);
    const DXGI_FORMAT outFmt = upscalePrepared ? ResolveSharedConcreteFormat(outDesc.Format, false) : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT opaqueFmt = wantAutoReactive ? ResolveSharedConcreteFormat(opaqueDesc.Format, false) : DXGI_FORMAT_UNKNOWN;
    const bool depthNeedsCs = NeedsDepthShaderExtract(depthDesc.Format);
    const D3D12_RESOURCE_FLAGS depthFlags = depthNeedsCs ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    // Strictly wait for previous frame's DX12 submit to finish on GPU BEFORE touching shared buffers or cmdAlloc
    // (pipelined 1-in-flight: near-0ms wait while guaranteeing FFX internal rings can never wrap or race!).
    s->WaitDx12FenceCpu(s->lastDx12DoneVal);

    bool needResizeWait = false;
    if (upscalePrepared)
    {
        needResizeWait =
            !s->colorSlot.Matches(colorDesc.Width, colorDesc.Height, colorFmt, D3D12_RESOURCE_FLAG_NONE) ||
            !s->depthSlot.Matches(depthDesc.Width, depthDesc.Height, DXGI_FORMAT_R32_FLOAT, depthFlags) ||
            !s->mvSlot.Matches(mvDesc.Width, mvDesc.Height, mvFmt, D3D12_RESOURCE_FLAG_NONE) ||
            !s->outputSlot.Matches(outDesc.Width, outDesc.Height, outFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            (wantAutoReactive && !s->opaqueSlot.Matches(opaqueDesc.Width, opaqueDesc.Height, opaqueFmt, D3D12_RESOURCE_FLAG_NONE));
    }
    if (fgPrepared)
    {
        needResizeWait = needResizeWait ||
            !s->fgDepthSlot.Matches(depthDesc.Width, depthDesc.Height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            !s->fgMvSlot.Matches(mvDesc.Width, mvDesc.Height, mvFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }
    if (needResizeWait)
    {
        s->WaitIdle();
    }

    if (upscalePrepared)
    {
        if (!s->colorSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), colorDesc.Width, colorDesc.Height, colorFmt, D3D12_RESOURCE_FLAG_NONE, false, "color") ||
            !s->depthSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), depthDesc.Width, depthDesc.Height, DXGI_FORMAT_R32_FLOAT, depthFlags, depthNeedsCs, "depth") ||
            !s->mvSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), mvDesc.Width, mvDesc.Height, mvFmt, D3D12_RESOURCE_FLAG_NONE, false, "mv") ||
            !s->outputSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), outDesc.Width, outDesc.Height, outFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, false, "output"))
        {
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
            lastErrorCode_.store(-4, std::memory_order_relaxed);
            return -4;
        }
    }

    bool useOpaque = false;
    if (upscalePrepared && wantAutoReactive)
    {
        useOpaque = s->opaqueSlot.Ensure(
            s->dev12.Get(), s->dev11_5.Get(),
            opaqueDesc.Width, opaqueDesc.Height, opaqueFmt,
            D3D12_RESOURCE_FLAG_NONE, false, "opaque");
    }

    bool fgSlotsReady = false;
    if (fgPrepared)
    {
        fgSlotsReady =
            s->fgDepthSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), depthDesc.Width, depthDesc.Height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true, "fgDepth") &&
            s->fgMvSlot.Ensure(s->dev12.Get(), s->dev11_5.Get(), mvDesc.Width, mvDesc.Height, mvFmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true, "fgMv");
    }

    if (!s->loggedFirstDescs && upscalePrepared)
    {
        s->loggedFirstDescs = true;
        LogInfo("Dx11Sidecar shared resources ready: color=%ux%u(fmt=%u->%u) depth=%ux%u(fmt=%u->R32F,cs=%d) mv=%ux%u(fmt=%u->%u) output=%ux%u(fmt=%u->%u) opaque=%d fgFlip=%d",
            colorDesc.Width, colorDesc.Height, static_cast<unsigned>(colorDesc.Format), static_cast<unsigned>(colorFmt),
            depthDesc.Width, depthDesc.Height, static_cast<unsigned>(depthDesc.Format), depthNeedsCs ? 1 : 0,
            mvDesc.Width, mvDesc.Height, static_cast<unsigned>(mvDesc.Format), static_cast<unsigned>(mvFmt),
            outDesc.Width, outDesc.Height, static_cast<unsigned>(outDesc.Format), static_cast<unsigned>(outFmt),
            useOpaque ? 1 : 0, fgSlotsReady ? 1 : 0);
    }

    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    // 1. Native DX11 -> Shared Textures (only active [0..renderW, 0..renderH] subrect for SR + Y-flipped for FG!)
    if (upscalePrepared)
    {
        s->CopyRenderRect(s->colorSlot.tex11.Get(), unityColor, colorDesc, submission->renderWidth, submission->renderHeight);
        s->CopyRenderRect(s->mvSlot.tex11.Get(), unityMv, mvDesc, submission->renderWidth, submission->renderHeight);
        if (useOpaque)
            s->CopyRenderRect(s->opaqueSlot.tex11.Get(), unityOpaque, opaqueDesc, submission->renderWidth, submission->renderHeight);
        if (!s->CopyOrExtractDepth(unityDepth, depthDesc, submission->renderWidth, submission->renderHeight))
        {
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
            lastErrorCode_.store(-4, std::memory_order_relaxed);
            return -4;
        }
    }

    bool fgInputsReady = false;
    if (fgPrepared && fgSlotsReady)
    {
        fgInputsReady = s->FlipDepthAndMvForFg(
            unityDepth, depthDesc,
            unityMv, mvDesc,
            submission->renderWidth, submission->renderHeight);
    }

    if (!upscalePrepared && !fgInputsReady)
    {
        if (fgPrepared)
            frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, false);
        return upscaleFailed ? -4 : 0;
    }

    const uint64_t dx11ReadyVal = ++s->fenceVal;
    HRESULT hr = s->ctx11_4->Signal(s->sharedFence11.Get(), dx11ReadyVal);
    if (FAILED(hr))
    {
        LogError("Dx11Sidecar: DX11 Signal failed hr=0x%08X", static_cast<unsigned>(hr));
        if (upscalePrepared)
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
        if (fgPrepared)
            frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, false);
        lastErrorCode_.store(-4, std::memory_order_relaxed);
        return -4;
    }
    s->ctx11->Flush();

    // 2. Sidecar DX12 waits on GPU for DX11 copy/flip, then runs FSR Upscaler + FSR 3 FG PrepareV2!
    s->queue12->Wait(s->sharedFence12.Get(), dx11ReadyVal);

    s->cmdAlloc->Reset();
    s->cmdList->Reset(s->cmdAlloc.Get(), nullptr);

    D3D12_RESOURCE_BARRIER preBarriers[8]{};
    UINT preCount = 0;
    auto pushBarrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (!r) return;
        D3D12_RESOURCE_BARRIER& b = preBarriers[preCount++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };

    if (upscalePrepared)
    {
        pushBarrier(s->colorSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        pushBarrier(s->depthSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        pushBarrier(s->mvSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        pushBarrier(s->outputSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (useOpaque)
            pushBarrier(s->opaqueSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (fgInputsReady)
    {
        pushBarrier(s->fgDepthSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        pushBarrier(s->fgMvSlot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (preCount > 0)
        s->cmdList->ResourceBarrier(preCount, preBarriers);

    bool upscaleRecorded = false;
    if (upscalePrepared)
    {
        upscaleRecorded = upscaler_.RecordDispatch(
            s->cmdList.Get(),
            *submission,
            s->colorSlot.res12.Get(),
            s->depthSlot.res12.Get(),
            s->mvSlot.res12.Get(),
            s->outputSlot.res12.Get(),
            useOpaque ? s->opaqueSlot.res12.Get() : nullptr);
    }

    bool fgRecorded = false;
    if (fgInputsReady)
    {
        // Y-flipped FG inputs (row 0 = top) require inverted jitterOffsetY and inverted motionVectorScaleY (+renderH)
        SomniumFrameSubmission fgSub = *submission;
        fgSub.jitterOffsetY = -submission->jitterOffsetY;
        fgSub.motionVectorScaleY = -submission->motionVectorScaleY;

        fgRecorded = frameGen_.RecordPrepareFrame(
            s->cmdList.Get(),
            fgSub,
            targetFgFrameId,
            s->fgDepthSlot.res12.Get(),
            s->fgMvSlot.res12.Get());
    }

    if (upscaleRecorded)
    {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = s->outputSlot.res12.Get();
        s->cmdList->ResourceBarrier(1, &uavBarrier);
    }

    if (preCount > 0)
    {
        D3D12_RESOURCE_BARRIER postBarriers[8]{};
        for (UINT i = 0; i < preCount; ++i)
        {
            postBarriers[i] = preBarriers[i];
            std::swap(postBarriers[i].Transition.StateBefore, postBarriers[i].Transition.StateAfter);
        }
        s->cmdList->ResourceBarrier(preCount, postBarriers);
    }
    s->cmdList->Close();

    if (!upscaleRecorded && !fgRecorded)
    {
        if (upscalePrepared)
        {
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
            lastErrorCode_.store(-4, std::memory_order_relaxed);
        }
        if (fgPrepared)
            frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, false);
        return -4;
    }

    ID3D12CommandList* lists[] = { s->cmdList.Get() };
    s->queue12->ExecuteCommandLists(1, lists);

    const uint64_t dx12DoneVal = ++s->fenceVal;
    hr = s->queue12->Signal(s->sharedFence12.Get(), dx12DoneVal);
    if (FAILED(hr))
    {
        LogError("Dx11Sidecar: DX12 Signal failed hr=0x%08X", static_cast<unsigned>(hr));
        if (upscalePrepared)
            upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
        if (fgPrepared)
            frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, false);
        lastErrorCode_.store(-4, std::memory_order_relaxed);
        return -4;
    }
    s->lastDx12DoneVal = dx12DoneVal;

    if (fgPrepared)
    {
        frameGen_.EndPrepareFrame(submission->frameId, targetFgFrameId, fgRecorded);
    }

    // 3. Native DX11 waits on GPU for DX12 FSR, then copies shared output -> Unity output RT!
    if (upscaleRecorded)
    {
        s->ctx11_4->Wait(s->sharedFence11.Get(), dx12DoneVal);
        s->ctx11->CopyResource(unityOutput, s->outputSlot.tex11.Get());

        const uint64_t copyBackVal = ++s->fenceVal;
        s->ctx11_4->Signal(s->sharedFence11.Get(), copyBackVal);
        s->lastCopyBackVal = copyBackVal;
        s->ctx11->Flush();

        if (forceSyncGpu_)
        {
            s->WaitDx12FenceCpu(copyBackVal);
        }

        upscaleDispatchCount_.fetch_add(1, std::memory_order_relaxed);
        QueryPerformanceCounter(&t1);
        float gpuMs = static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart));
        lastUpscaleGpuMs_.store(gpuMs, std::memory_order_relaxed);
    }
    else if (upscalePrepared)
    {
        upscaleFailureCount_.fetch_add(1, std::memory_order_relaxed);
        lastErrorCode_.store(-4, std::memory_order_relaxed);
        upscaleFailed = true;
    }

    // 4. Optional inline HUD-less world color texture if provided directly in this submission
    if (enableHudLess_ && submission->hudLessColorTexture)
    {
        SubmitHudLessViaDx11SidecarLocked(
            submission->frameId,
            static_cast<ID3D11Texture2D*>(submission->hudLessColorTexture),
            submission->outputWidth,
            submission->outputHeight);
    }

    DrainD3D12InfoQueue("Dx11Sidecar");
    return upscaleFailed ? -4 : 0;
}

} // namespace somnium
