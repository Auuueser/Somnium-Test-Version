#include "somnium_internal.h"
#include <ffx_antilag2_dx12.h>
#include <ffx_antilag2_dx11.h>

namespace somnium {

struct AntiLag2Controller::Impl
{
    bool isDx11 = false;
    AMD::AntiLag2DX12::Context ctx12{};
    AMD::AntiLag2DX11::Context ctx11{};
};

AntiLag2Controller::AntiLag2Controller()
    : impl_(new Impl())
{
}

AntiLag2Controller::~AntiLag2Controller()
{
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool AntiLag2Controller::Initialize(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device || !impl_)
        return false;

    if (supported_.load(std::memory_order_acquire))
        return true;

    impl_->isDx11 = false;
    impl_->ctx12 = {};
    HRESULT hr = AMD::AntiLag2DX12::Initialize(&impl_->ctx12, device);
    if (hr == S_OK)
    {
        supported_.store(true, std::memory_order_release);
        LogInfo("AMD Anti-Lag 2 DX12 initialized successfully.");
        return true;
    }

    supported_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    LogInfo("AMD Anti-Lag 2 DX12 not available on this GPU/driver (hr=0x%08X). Continuing without Anti-Lag 2.",
        static_cast<unsigned>(hr));
    return false;
}

bool AntiLag2Controller::InitializeDx11()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_)
        return false;

    if (supported_.load(std::memory_order_acquire))
        return true;

    impl_->isDx11 = true;
    impl_->ctx11 = {};
    HRESULT hr = AMD::AntiLag2DX11::Initialize(&impl_->ctx11);
    if (hr == S_OK)
    {
        supported_.store(true, std::memory_order_release);
        LogInfo("AMD Anti-Lag 2 DX11 initialized successfully (native DX11 mode).");
        return true;
    }

    supported_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    LogInfo("AMD Anti-Lag 2 DX11 not available on this GPU/driver (hr=0x%08X). Continuing without Anti-Lag 2.",
        static_cast<unsigned>(hr));
    return false;
}

void AntiLag2Controller::Shutdown()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_ && supported_.load(std::memory_order_acquire))
    {
        if (impl_->isDx11)
            AMD::AntiLag2DX11::DeInitialize(&impl_->ctx11);
        else
            AMD::AntiLag2DX12::DeInitialize(&impl_->ctx12);
    }
    supported_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
}

bool AntiLag2Controller::Update(bool enabled, uint32_t maxFps)
{
    if (!supported_.load(std::memory_order_acquire))
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_)
        return false;

    HRESULT hr = impl_->isDx11
        ? AMD::AntiLag2DX11::Update(&impl_->ctx11, enabled, maxFps)
        : AMD::AntiLag2DX12::Update(&impl_->ctx12, enabled, maxFps);
    bool ok = SUCCEEDED(hr);
    active_.store(ok && enabled, std::memory_order_release);
    if (ok)
        updateCount_.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

void AntiLag2Controller::MarkEndOfFrameRendering()
{
    if (!supported_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_ && !impl_->isDx11)
    {
        AMD::AntiLag2DX12::MarkEndOfFrameRendering(&impl_->ctx12);
    }
}

void AntiLag2Controller::SetFrameGenFrameType(bool interpolated)
{
    if (!supported_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_ && !impl_->isDx11)
    {
        AMD::AntiLag2DX12::SetFrameGenFrameType(&impl_->ctx12, interpolated);
    }
}

} // namespace somnium
