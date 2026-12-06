#include "somnium_internal.h"
#include <ffx_antilag2_dx12.h>
#include <ffx_antilag2_dx11.h>
#include <intrin.h>

namespace somnium {

struct AntiLag2Controller::Impl
{
    bool isDx11 = false;
    AMD::AntiLag2DX12::Context ctx12{};
    AMD::AntiLag2DX11::Context ctx11{};

    // High-resolution QPC + waitable-timer pacer (runs right before input polling,
    // guaranteeing exact Render FPS cap when maxFps > 0 even if driver skips sleep).
    HANDLE paceTimer = nullptr;
    int64_t qpcFreq = 0;
    int64_t nextFrameQpc = 0;
    uint32_t lastCapFps = 0;

    void EnsureTimer()
    {
        if (qpcFreq == 0)
        {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            qpcFreq = f.QuadPart;
        }
        if (!paceTimer)
        {
            paceTimer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!paceTimer)
                paceTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
    }

    void PaceBeforeInput(uint32_t maxFps)
    {
        if (maxFps == 0)
        {
            nextFrameQpc = 0;
            lastCapFps = 0;
            return;
        }

        EnsureTimer();
        if (qpcFreq <= 0)
            return;

        LARGE_INTEGER nowLi{};
        QueryPerformanceCounter(&nowLi);
        const int64_t now = nowLi.QuadPart;
        const int64_t frameTicks = static_cast<int64_t>(
            static_cast<double>(qpcFreq) / static_cast<double>(maxFps));

        if (lastCapFps != maxFps || nextFrameQpc == 0 || now > nextFrameQpc + frameTicks * 2)
        {
            lastCapFps = maxFps;
            nextFrameQpc = now + frameTicks;
            return;
        }

        // Sleep with high-res waitable timer until ~0.6ms before deadline, then spin for sub-50us precision
        const int64_t spinMarginTicks = qpcFreq / 1600; // ~0.625ms
        if (paceTimer && (nextFrameQpc - now) > spinMarginTicks)
        {
            const int64_t sleepTicks = (nextFrameQpc - now) - spinMarginTicks;
            const int64_t sleep100ns = (sleepTicks * 10000000LL) / qpcFreq;
            if (sleep100ns > 1000)
            {
                LARGE_INTEGER due{};
                due.QuadPart = -sleep100ns;
                if (SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE))
                {
                    WaitForSingleObject(paceTimer, 100);
                }
            }
        }

        while (true)
        {
            QueryPerformanceCounter(&nowLi);
            if (nowLi.QuadPart >= nextFrameQpc)
                break;
            _mm_pause();
        }

        // Advance deadline smoothly (re-anchor if frame missed deadline by >1 frame)
        nextFrameQpc += frameTicks;
        if (nowLi.QuadPart > nextFrameQpc + frameTicks)
            nextFrameQpc = nowLi.QuadPart + frameTicks;
    }

    void DestroyTimer()
    {
        if (paceTimer)
        {
            CloseHandle(paceTimer);
            paceTimer = nullptr;
        }
        nextFrameQpc = 0;
        lastCapFps = 0;
    }
};

AntiLag2Controller::AntiLag2Controller()
    : impl_(new Impl())
{
}

AntiLag2Controller::~AntiLag2Controller()
{
    Shutdown();
    if (impl_)
        impl_->DestroyTimer();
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
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_)
        return false;

    bool ok = false;
    if (supported_.load(std::memory_order_acquire))
    {
        HRESULT hr = impl_->isDx11
            ? AMD::AntiLag2DX11::Update(&impl_->ctx11, enabled, maxFps)
            : AMD::AntiLag2DX12::Update(&impl_->ctx12, enabled, maxFps);
        ok = SUCCEEDED(hr);
        active_.store(ok && enabled, std::memory_order_release);
        if (ok)
            updateCount_.fetch_add(1, std::memory_order_relaxed);
    }

    // Apply precision pre-input frame pacer if maxFps > 0 (complements Anti-Lag 2 driver pacing
    // so Render FPS caps cleanly to maxFps -> Display (FG) = 2x maxFps on every GPU & window mode).
    impl_->PaceBeforeInput(enabled ? maxFps : 0u);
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
