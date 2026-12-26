#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace sfs {

// Block-linked, stereo peak protection for the final post-effect output.
// Unlike a clipper, the same gain is applied to the entire block, so it does
// not intentionally add saturation harmonics to the waveform.
class StereoPeakLimiter {
public:
    void prepare(float sampleRate, float ceilingDb = -1.0f,
                 float releaseSeconds = 0.12f) noexcept {
        sampleRate_ = std::isfinite(sampleRate)
            ? std::clamp(sampleRate, 8000.0f, 384000.0f) : 48000.0f;
        ceiling_ = std::pow(10.0f,
            std::clamp(ceilingDb, -12.0f, -0.1f) * 0.05f);
        releaseSeconds_ = std::clamp(releaseSeconds, 0.01f, 2.0f);
        gain_ = 1.0f;
    }

    void reset() noexcept {
        gain_ = 1.0f;
    }

    void process(float* left, float* right, size_t frames) noexcept {
        if (!left || !right || frames == 0)
            return;

        float peak = 0.0f;
        for (size_t frame = 0; frame < frames; ++frame) {
            if (!std::isfinite(left[frame]))
                left[frame] = 0.0f;
            if (!std::isfinite(right[frame]))
                right[frame] = 0.0f;
            peak = std::max(peak, std::max(
                std::abs(left[frame]), std::abs(right[frame])));
        }

        const float targetGain = peak > ceiling_
            ? ceiling_ / peak : 1.0f;
        if (targetGain < gain_) {
            gain_ = targetGain;
        } else {
            const float coefficient = 1.0f - std::exp(
                -static_cast<float>(frames) /
                std::max(1.0f, sampleRate_ * releaseSeconds_));
            gain_ += (targetGain - gain_) * coefficient;
        }

        for (size_t frame = 0; frame < frames; ++frame) {
            left[frame] *= gain_;
            right[frame] *= gain_;
        }
    }

    float gainReduction() const noexcept { return gain_; }
    float ceiling() const noexcept { return ceiling_; }

private:
    float sampleRate_ = 48000.0f;
    float ceiling_ = 0.89125094f;
    float releaseSeconds_ = 0.12f;
    float gain_ = 1.0f;
};

} // namespace sfs
