#pragma once

#include "Core/Types.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace sfs {

// Measures the time-varying residual of each strong partial against the
// existing broadband decay, measured attack, and exponential partial model.
// Source samples are analyzed transiently; only normalized numeric curves are
// retained in the instrument profile.
class PartialEnvelopeEstimator {
public:
    static constexpr size_t kMaximumPartialsPerNote = 20;
    static constexpr size_t kReferenceKnot = 4; // 320 ms
    static constexpr float kReferenceSeconds =
        PartialAmplitudeEnvelope::kTimesSeconds[kReferenceKnot];

    static std::vector<PartialAmplitudeEnvelope> estimate(
        const float* samples, size_t numSamples, float sampleRate,
        float onsetDelayMs, float attackTimeSeconds,
        const MultiStageDecay& broadbandDecay,
        const std::vector<Partial>& partials) {
        std::vector<PartialAmplitudeEnvelope> output(partials.size());
        if (!samples || partials.empty() || numSamples < 4096 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            sampleRate > 384000.0f ||
            !std::isfinite(onsetDelayMs) || onsetDelayMs < 0.0f ||
            !std::isfinite(attackTimeSeconds) || attackTimeSeconds <= 0.0f)
            return output;

        const size_t onsetFrame = std::min(
            numSamples - 1,
            static_cast<size_t>(static_cast<double>(onsetDelayMs) *
                                0.001 * sampleRate));
        if (numSamples - onsetFrame <
            static_cast<size_t>(sampleRate * 0.45f))
            return output;

        std::vector<size_t> candidates;
        candidates.reserve(partials.size());
        for (size_t index = 0; index < partials.size(); ++index) {
            const auto& partial = partials[index];
            if (!std::isfinite(partial.frequencyRatio) ||
                partial.frequencyRatio < 0.5f ||
                partial.frequencyRatio > 48.0f ||
                !std::isfinite(partial.amplitude) || partial.amplitude <= 0.0f ||
                !std::isfinite(partial.decayRate) ||
                partial.decayRate < 0.05f || partial.decayRate > 120.0f ||
                !std::isfinite(partial.confidence) ||
                partial.confidence < 0.18f)
                continue;
            candidates.push_back(index);
        }
        std::sort(candidates.begin(), candidates.end(),
            [&](size_t left, size_t right) {
                const auto& a = partials[left];
                const auto& b = partials[right];
                return a.amplitude * a.confidence >
                       b.amplitude * b.confidence;
            });
        if (candidates.size() > kMaximumPartialsPerNote)
            candidates.resize(kMaximumPartialsPerNote);

        for (const size_t partialIndex : candidates) {
            const auto& partial = partials[partialIndex];
            const double frequency =
                static_cast<double>(partial.frequencyRatio) *
                estimateFundamental_(partials, partialIndex);
            if (!std::isfinite(frequency) || frequency < 20.0 ||
                frequency >= static_cast<double>(sampleRate) * 0.42)
                continue;

            std::array<float, PartialAmplitudeEnvelope::kKnotCount> measured{};
            size_t validKnots = 0;
            float maximumMeasuredAmplitude = 0.0f;
            bool invalidSignal = false;
            for (size_t knot = 0;
                 knot < PartialAmplitudeEnvelope::kKnotCount; ++knot) {
                const float time = PartialAmplitudeEnvelope::kTimesSeconds[knot];
                float amplitude = 0.0f;
                if (!measureAmplitude_(
                        samples, numSamples, onsetFrame, sampleRate,
                        frequency, time, amplitude)) {
                    break;
                }
                if (!std::isfinite(amplitude) || amplitude <= 1.0e-8f) {
                    invalidSignal = true;
                    break;
                }
                measured[knot] = amplitude;
                maximumMeasuredAmplitude = std::max(
                    maximumMeasuredAmplitude, amplitude);
                ++validKnots;
            }

            // A short source or a partial below the numerical noise floor is
            // not enough evidence for a time-curve. Keep the original DSP model.
            if (invalidSignal || validKnots <= kReferenceKnot ||
                maximumMeasuredAmplitude <= 1.0e-7f)
                continue;

            const float referenceModel = expectedModel_(
                kReferenceSeconds, attackTimeSeconds, broadbandDecay,
                partial.decayRate);
            if (!std::isfinite(referenceModel) || referenceModel <= 1.0e-5f)
                continue;
            const float referenceCorrected =
                measured[kReferenceKnot] / referenceModel;
            if (!std::isfinite(referenceCorrected) ||
                referenceCorrected <= 1.0e-7f)
                continue;

            PartialAmplitudeEnvelope envelope;
            envelope.validKnots = static_cast<uint8_t>(validKnots);
            envelope.residualScale.fill(1.0f);
            for (size_t knot = 0; knot < validKnots; ++knot) {
                const float time = PartialAmplitudeEnvelope::kTimesSeconds[knot];
                const float expected = expectedModel_(
                    time, attackTimeSeconds, broadbandDecay,
                    partial.decayRate);
                if (!std::isfinite(expected) || expected <= 1.0e-5f) {
                    invalidSignal = true;
                    break;
                }
                const float corrected = measured[knot] / expected;
                const float residual = corrected / referenceCorrected;
                if (!std::isfinite(residual) || residual <= 0.0f) {
                    invalidSignal = true;
                    break;
                }
                envelope.residualScale[knot] =
                    std::clamp(residual, 0.25f, 4.0f);
            }
            if (invalidSignal)
                continue;

            const float referenceSnr = std::clamp(
                measured[kReferenceKnot] /
                    std::max(1.0e-6f, maximumMeasuredAmplitude * 0.025f),
                0.0f, 1.0f);
            const float coverage = static_cast<float>(validKnots) /
                static_cast<float>(PartialAmplitudeEnvelope::kKnotCount);
            envelope.confidence = std::clamp(
                partial.confidence * (0.65f + 0.20f * referenceSnr +
                                      0.15f * coverage),
                0.0f, 1.0f);
            if (envelope.confidence < 0.18f)
                continue;
            envelope.measured = true;
            output[partialIndex] = envelope;
        }
        return output;
    }

private:
    static float expectedModel_(
        float elapsedSeconds, float attackTimeSeconds,
        const MultiStageDecay& broadbandDecay, float partialDecayRate) noexcept {
        constexpr float kLogTen = 2.302585092994046f;
        const float attack = std::clamp(
            elapsedSeconds, 0.0f, 1.0f);
        const float safeAttackTime = std::clamp(
            attackTimeSeconds, 0.0005f, 1.0f);
        const float attackGain = std::clamp(
            1.0f - 0.9f * std::exp(-kLogTen * attack / safeAttackTime),
            0.02f, 1.0f);
        const float broadband = std::clamp(
            broadbandDecay.evaluate(elapsedSeconds), 0.0f, 1.0f);
        const float partial = std::exp(
            -std::clamp(partialDecayRate, 0.05f, 120.0f) *
             std::max(0.0f, elapsedSeconds));
        return attackGain * broadband * partial;
    }

    static bool measureAmplitude_(
        const float* samples, size_t numSamples, size_t onsetFrame,
        float sampleRate, double frequency, float timeSeconds,
        float& amplitude) noexcept {
        if (!samples || !std::isfinite(sampleRate) ||
            !std::isfinite(frequency) || frequency <= 0.0 ||
            !std::isfinite(timeSeconds) || timeSeconds < 0.0f)
            return false;

        const double windowSeconds = std::clamp(
            0.012 + static_cast<double>(timeSeconds) * 0.08,
            0.012, 0.040);
        const size_t windowFrames = std::max<size_t>(
            256, static_cast<size_t>(windowSeconds * sampleRate));
        const size_t center = onsetFrame + static_cast<size_t>(
            static_cast<double>(timeSeconds) * sampleRate);
        const size_t halfWindow = windowFrames / 2;
        const size_t start = center > halfWindow
            ? center - halfWindow : onsetFrame;
        const size_t end = std::min(
            numSamples, start + windowFrames);
        if (end <= start || end - start < 256 ||
            end > numSamples)
            return false;

        const size_t count = end - start;
        const double phaseStep = 2.0 * 3.14159265358979323846 *
                                 frequency / sampleRate;
        const double stepReal = std::cos(phaseStep);
        const double stepImag = -std::sin(phaseStep);
        double oscillatorReal = 1.0;
        double oscillatorImag = 0.0;
        double projectionReal = 0.0;
        double projectionImag = 0.0;
        double windowSum = 0.0;

        for (size_t frame = 0; frame < count; ++frame) {
            const float value = samples[start + frame];
            if (!std::isfinite(value))
                return false;
            const double position = static_cast<double>(frame) /
                static_cast<double>(std::max<size_t>(1, count - 1));
            const double window = 0.5 - 0.5 * std::cos(
                2.0 * 3.14159265358979323846 * position);
            const double weighted = static_cast<double>(value) * window;
            projectionReal += weighted * oscillatorReal;
            projectionImag += weighted * oscillatorImag;
            windowSum += window;

            const double nextReal =
                oscillatorReal * stepReal - oscillatorImag * stepImag;
            oscillatorImag =
                oscillatorReal * stepImag + oscillatorImag * stepReal;
            oscillatorReal = nextReal;
            if ((frame & 1023u) == 1023u) {
                const double magnitude =
                    std::hypot(oscillatorReal, oscillatorImag);
                if (magnitude > 1.0e-12) {
                    oscillatorReal /= magnitude;
                    oscillatorImag /= magnitude;
                }
            }
        }
        if (!std::isfinite(windowSum) || windowSum <= 1.0e-6)
            return false;
        amplitude = static_cast<float>(
            2.0 * std::hypot(projectionReal, projectionImag) / windowSum);
        return std::isfinite(amplitude);
    }

    // The partial frequency ratio is relative to the measured fundamental.
    // A robust median-like estimate is not available here, so the caller
    // supplies its own fundamental through the normalized first strong partial.
    static float estimateFundamental_(
        const std::vector<Partial>& partials, size_t partialIndex) noexcept {
        (void)partialIndex;
        for (const auto& partial : partials) {
            if (std::isfinite(partial.frequencyRatio) &&
                partial.frequencyRatio >= 0.5f &&
                partial.frequencyRatio <= 1.5f)
                return 440.0f * partial.frequencyRatio;
        }
        return 440.0f;
    }
};

} // namespace sfs
