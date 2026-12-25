#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <array>
#include <vector>
#include <cmath>

namespace sfs {

// Feedback Delay Network (4-line) – stable energy-preserving reverb
class FDNReverb {
public:
    static constexpr size_t kNumLines = 4;

    void prepare(float sampleRate, float maxDelayMs = 100.0f) {
        sampleRate_ = sampleRate;
        size_t maxLen = static_cast<size_t>(sampleRate * maxDelayMs * 0.001f) + 16;
        for (auto& line : delays_) {
            line.assign(maxLen, 0.0f);
        }
        writePos_.fill(0);
        // Prime lengths (mutually prime-ish)
        delayLen_[0] = static_cast<size_t>(sampleRate * 0.0297f);
        delayLen_[1] = static_cast<size_t>(sampleRate * 0.0371f);
        delayLen_[2] = static_cast<size_t>(sampleRate * 0.0411f);
        delayLen_[3] = static_cast<size_t>(sampleRate * 0.0437f);
        for (size_t i = 0; i < kNumLines; ++i) {
            if (delayLen_[i] >= maxLen) delayLen_[i] = maxLen - 1;
        }
        setDecay(2.5f);
        setSize(0.5f);
    }

    void setDecay(float rt60Seconds) noexcept {
        // Approximate gain per sample for each line
        for (size_t i = 0; i < kNumLines; ++i) {
            float t = static_cast<float>(delayLen_[i]) / sampleRate_;
            feedback_[i] = std::pow(0.001f, t / std::max(rt60Seconds, 0.1f));
        }
    }

    void setSize(float size) noexcept { // 0..1
        size_ = clamp(size, 0.1f, 1.0f);
    }

    void setMix(float wet) noexcept { mix_ = clamp(wet, 0.0f, 1.0f); }

    void process(float& left, float& right) noexcept {
        // Read
        std::array<float, kNumLines> read{};
        for (size_t i = 0; i < kNumLines; ++i) {
            size_t pos = (writePos_[i] + delays_[i].size() - delayLen_[i]) % delays_[i].size();
            read[i] = delays_[i][pos];
        }

        // Hadamard-ish mixing matrix (energy preserving)
        float m0 = read[0] + read[1] + read[2] + read[3];
        float m1 = read[0] - read[1] + read[2] - read[3];
        float m2 = read[0] + read[1] - read[2] - read[3];
        float m3 = read[0] - read[1] - read[2] + read[3];
        const float scale = 0.5f;
        m0 *= scale; m1 *= scale; m2 *= scale; m3 *= scale;

        // Input injection (mono sum)
        float input = (left + right) * 0.5f * size_;

        // Write with feedback + damping
        delays_[0][writePos_[0]] = flushDenormal(input + m0 * feedback_[0]);
        delays_[1][writePos_[1]] = flushDenormal(input + m1 * feedback_[1]);
        delays_[2][writePos_[2]] = flushDenormal(input + m2 * feedback_[2]);
        delays_[3][writePos_[3]] = flushDenormal(input + m3 * feedback_[3]);

        for (size_t i = 0; i < kNumLines; ++i) {
            writePos_[i] = (writePos_[i] + 1) % delays_[i].size();
        }

        float wetL = (m0 + m2) * 0.5f;
        float wetR = (m1 + m3) * 0.5f;

        left  = left  * (1.0f - mix_) + wetL * mix_;
        right = right * (1.0f - mix_) + wetR * mix_;
    }

    void reset() noexcept {
        for (auto& line : delays_) std::fill(line.begin(), line.end(), 0.0f);
        writePos_.fill(0);
    }

private:
    std::array<std::vector<float>, kNumLines> delays_;
    std::array<size_t, kNumLines> writePos_{};
    std::array<size_t, kNumLines> delayLen_{};
    std::array<float, kNumLines> feedback_{};
    float sampleRate_ = 48000.0f;
    float size_ = 0.5f;
    float mix_ = 0.2f;
};

} // namespace sfs
