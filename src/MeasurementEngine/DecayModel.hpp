#pragma once

#include "Core/Types.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Fits piecewise exponential decay to amplitude envelopes using weighted
// log-linear regression rather than a noise-sensitive endpoint ratio.
class DecayFitter {
public:
    static MultiStageDecay fit(const std::vector<float>& envelope,
                               float framesPerSecond,
                               int maxStages = 3,
                               float timeOffsetSeconds = 0.0f) {
        MultiStageDecay model;
        model.numStages = 1;
        const float offset = std::isfinite(timeOffsetSeconds)
            ? std::clamp(timeOffsetSeconds, 0.0f, 3.0f) : 0.0f;
        if (envelope.size() < 16 ||
            !std::isfinite(framesPerSecond) || framesPerSecond < 1.0f) {
            model.stages[0] = {offset, 1.0f};
            return model;
        }

        const size_t count = envelope.size();
        const size_t earlyEnd = std::clamp<size_t>(
            static_cast<size_t>(std::llround(framesPerSecond * 0.15)),
            6, count);
        const size_t oneSecond = static_cast<size_t>(
            std::llround(framesPerSecond));
        const size_t midEnd = std::clamp<size_t>(
            oneSecond, std::min(count, earlyEnd + 6), count);

        int availableStages = 1;
        if (count >= earlyEnd + 8)
            availableStages = 2;
        if (midEnd > earlyEnd && count >= midEnd + 8)
            availableStages = 3;
        const int stageCount = std::clamp(
            std::min(maxStages, availableStages), 1, 3);

        const float firstRate = positiveRateOrFallback(
            estimateRate(envelope, 0, earlyEnd, framesPerSecond), 1.0f);
        model.stages[0] = {offset, firstRate};

        if (stageCount == 2) {
            const float secondRate = positiveRateOrFallback(
                estimateRate(envelope, earlyEnd, count, framesPerSecond),
                firstRate);
            model.stages[1] = {
                offset + static_cast<float>(earlyEnd) / framesPerSecond,
                secondRate
            };
        } else if (stageCount == 3) {
            const float secondRate = positiveRateOrFallback(
                estimateRate(envelope, earlyEnd, midEnd, framesPerSecond),
                firstRate);
            const float thirdRate = positiveRateOrFallback(
                estimateRate(envelope, midEnd, count, framesPerSecond),
                secondRate);
            model.stages[1] = {
                offset + static_cast<float>(earlyEnd) / framesPerSecond,
                secondRate
            };
            model.stages[2] = {
                offset + static_cast<float>(midEnd) / framesPerSecond,
                thirdRate
            };
        }

        model.numStages = stageCount;
        return model;
    }

    // Shared by broadband decay and individual harmonic partials.
    static float estimateRate(const std::vector<float>& envelope,
                              size_t begin, size_t end,
                              float framesPerSecond) {
        if (begin >= end || end > envelope.size() ||
            !std::isfinite(framesPerSecond) || framesPerSecond < 1.0f)
            return 0.0f;

        float maximum = 0.0f;
        for (size_t i = begin; i < end; ++i) {
            if (std::isfinite(envelope[i]))
                maximum = std::max(maximum, std::max(0.0f, envelope[i]));
        }
        if (maximum <= 1.0e-10f)
            return 0.0f;

        const double floorValue = std::max(
            1.0e-10, static_cast<double>(maximum) * 0.002);
        double sumWeight = 0.0, sumTime = 0.0, sumLog = 0.0;
        double sumTimeSquared = 0.0, sumTimeLog = 0.0;
        size_t used = 0;
        for (size_t i = begin; i < end; ++i) {
            const double amplitude = envelope[i];
            if (!std::isfinite(amplitude) || amplitude <= floorValue)
                continue;
            const double time = static_cast<double>(i - begin) /
                                static_cast<double>(framesPerSecond);
            const double logAmplitude = std::log(amplitude);
            const double weight = std::sqrt(
                std::clamp(amplitude / static_cast<double>(maximum),
                           0.01, 1.0));
            sumWeight += weight;
            sumTime += weight * time;
            sumLog += weight * logAmplitude;
            sumTimeSquared += weight * time * time;
            sumTimeLog += weight * time * logAmplitude;
            ++used;
        }
        if (used < 6 || sumWeight <= 1.0e-12)
            return 0.0f;

        const double denominator =
            sumWeight * sumTimeSquared - sumTime * sumTime;
        if (std::abs(denominator) <= 1.0e-14)
            return 0.0f;
        const double slope =
            (sumWeight * sumTimeLog - sumTime * sumLog) / denominator;
        if (!std::isfinite(slope) || slope >= 0.0)
            return 0.0f;
        return static_cast<float>(std::clamp(-slope, 0.0, 120.0));
    }

private:
    static float positiveRateOrFallback(float rate, float fallback) noexcept {
        if (!std::isfinite(rate) || rate <= 0.01f)
            return std::clamp(fallback, 0.05f, 120.0f);
        return std::clamp(rate, 0.05f, 120.0f);
    }
};

} // namespace sfs
