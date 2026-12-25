#pragma once

#include "Core/Types.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Fits a multi-stage exponential decay to an amplitude envelope
class DecayFitter {
public:
    static MultiStageDecay fit(const std::vector<float>& ampEnvelope,
                               float sampleRate,
                               int maxStages = 3) {
        MultiStageDecay model;
        model.numStages = 1;
        if (ampEnvelope.size() < 16) {
            model.stages[0] = {0.0f, 2.0f};
            return model;
        }

        // Simple approach: find time constants in different regions
        const size_t N = ampEnvelope.size();
        const float duration = static_cast<float>(N) / sampleRate;

        // Stage 1: early decay (first 100-200 ms)
        size_t earlyEnd = std::min(N, static_cast<size_t>(sampleRate * 0.15f));
        float rate1 = estimateRate(ampEnvelope, 0, earlyEnd, sampleRate);

        // Stage 2: mid
        size_t midStart = earlyEnd;
        size_t midEnd = std::min(N, static_cast<size_t>(sampleRate * 1.0f));
        float rate2 = estimateRate(ampEnvelope, midStart, midEnd, sampleRate);

        // Stage 3: late
        float rate3 = estimateRate(ampEnvelope, midEnd, N, sampleRate);

        model.numStages = 3;
        model.stages[0] = {0.0f, std::max(rate1, 0.5f)};
        model.stages[1] = {0.12f, std::max(rate2, 0.3f)};
        model.stages[2] = {0.8f, std::max(rate3, 0.1f)};

        return model;
    }

private:
    static float estimateRate(const std::vector<float>& env,
                              size_t start, size_t end,
                              float sampleRate) {
        if (end <= start + 4) return 1.0f;
        float a0 = std::max(env[start], 1e-8f);
        float a1 = std::max(env[end - 1], 1e-8f);
        float t = static_cast<float>(end - start) / sampleRate;
        if (t < 1e-4f) return 1.0f;
        // a1 = a0 * exp(-rate * t)  =>  rate = -ln(a1/a0) / t
        float ratio = a1 / a0;
        if (ratio >= 1.0f) return 0.1f;
        return -std::log(ratio) / t;
    }
};

} // namespace sfs
