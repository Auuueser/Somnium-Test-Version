#pragma once

#include <cstdint>

namespace somnium {

enum class FramePacing { Default, Serial, SteadySerial, Async };

// Sample real game frames, never interpolated presents. Use hysteresis so
// small changes around the threshold don't reconfigure the driver each frame.
class FramePacingWindow
{
public:
    FramePacing Observe(bool generating, bool asyncCompute, float deltaMs)
    {
        if (!generating || !(deltaMs > 0 && deltaMs < 50))
        {
            *this = {};
            return mode_;
        }
        elapsedMs_ += deltaMs;
        if (++frames_ == 32)
        {
            const float thresholdMs = mode_ == FramePacing::Default ? 7.0f : 9.0f;
            mode_ = elapsedMs_ < frames_ * thresholdMs
                ? (asyncCompute ? FramePacing::Async : FramePacing::Serial)
                : FramePacing::Default;
            frames_ = 0;
            elapsedMs_ = 0;
        }
        if (mode_ != FramePacing::Serial || asyncCompute)
        {
            serial_ = {};
            return mode_;
        }
        return serial_.Observe(deltaMs);
    }

private:
    // Serial FG can run ahead of the next real frame. Reduce the early wakeup
    // only while rendering near the recent best rate. Revert promptly on load
    // changes so an unusually slow frame never becomes a permanent FPS target.
    struct SerialTiming
    {
        FramePacing Observe(float deltaMs)
        {
            elapsed += deltaMs;
            if (++frames == 12)
            {
                const float mean = elapsed / frames;
                elapsed = 0;
                frames = 0;
                // Discard five windows after startup or a mode change. Establish
                // a baseline over another five before tightening frame spacing.
                if (warmup < 11) ++warmup;
                if (warmup > 5)
                {
                    // A moving reference can follow a gradual slowdown forever.
                    // Hold it steady while pacing tightly. Only relax it during
                    // recovery, so heavier scenes can establish a new baseline.
                    if (!steady) best *= 1.0006f;
                    if (best == 0 || mean < best) best = mean;
                    const float threshold = steady ? 1.05f : 1.02f;
                    steady = warmup == 11 && mean < best * threshold;
                }
            }
            return steady ? FramePacing::SteadySerial : FramePacing::Serial;
        }

        float elapsed = 0, best = 0;
        uint32_t frames = 0, warmup = 0;
        bool steady = false;
    } serial_;

    FramePacing mode_ = FramePacing::Default;
    float elapsedMs_ = 0;
    uint32_t frames_ = 0;
};

} // namespace somnium
