#pragma once

#include <cstdint>

namespace somnium {

enum class FramePacing { Default, Serial, Async };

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
        return mode_;
    }

private:
    FramePacing mode_ = FramePacing::Default;
    float elapsedMs_ = 0;
    uint32_t frames_ = 0;
};

} // namespace somnium
