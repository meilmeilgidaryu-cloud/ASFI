#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Refines partial frequencies and amplitudes using parabolic interpolation
// and simple continuity constraints across frames.
class PartialRefiner {
public:
    struct RefinedPartial {
        float frequency = 0.0f;
        float amplitude = 0.0f;
        float phase = 0.0f;
        float confidence = 0.0f;
        int   harmonicHint = 0;
    };

    // Refine a list of raw peaks (freq, amp) around an expected fundamental
    static std::vector<RefinedPartial> refine(
        const std::vector<std::pair<float, float>>& rawPeaks,
        float expectedF0,
        float sampleRate,
        int maxPartials = 40)
    {
        std::vector<RefinedPartial> refined;
        if (rawPeaks.empty() || expectedF0 < 20.0f) return refined;

        // Sort by amplitude and reject only peaks that are negligible
        // relative to this recording. A fixed 0.0005 threshold discarded
        // legitimate quiet velocity layers after whole-file CQT averaging.
        auto peaks = rawPeaks;
        std::sort(peaks.begin(), peaks.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        const float maximumAmplitude = peaks.empty() ? 0.0f : peaks.front().second;
        const float minimumAmplitude =
            std::max(1.0e-8f, maximumAmplitude * 0.015f);

        for (const auto& [freq, amp] : peaks) {
            if (refined.size() >= static_cast<size_t>(maxPartials)) break;
            if (!std::isfinite(freq) || !std::isfinite(amp) ||
                amp < minimumAmplitude) continue;

            RefinedPartial rp;
            rp.frequency = freq;
            rp.amplitude = amp;
            rp.harmonicHint = static_cast<int>(std::round(freq / expectedF0));
            if (rp.harmonicHint < 1) rp.harmonicHint = 1;

            // Confidence: closer to integer harmonic → higher
            float ideal = rp.harmonicHint * expectedF0;
            float centsOff = 1200.0f * std::log2(std::max(freq, 1.0f) / ideal);
            rp.confidence = clamp(1.0f - std::abs(centsOff) / 50.0f, 0.1f, 1.0f);
            rp.confidence *= clamp(amp * 8.0f, 0.2f, 1.0f);

            refined.push_back(rp);
        }

        // Optional: enforce rough harmonic spacing consistency
        if (refined.size() >= 3) {
            // Re-estimate f0 from strongest low partials
            float sumF0 = 0.0f;
            int cnt = 0;
            for (const auto& r : refined) {
                if (r.harmonicHint <= 6 && r.confidence > 0.4f) {
                    sumF0 += r.frequency / r.harmonicHint;
                    ++cnt;
                }
            }
            if (cnt >= 2) {
                float refinedF0 = sumF0 / cnt;
                for (auto& r : refined) {
                    r.harmonicHint = static_cast<int>(std::round(r.frequency / refinedF0));
                    if (r.harmonicHint < 1) r.harmonicHint = 1;
                }
            }
        }

        return refined;
    }

    // Estimate each partial's phase from the original attack waveform.
    // A short, tapered single-frequency projection is cheap enough for offline
    // measurement and avoids exciting every resonator at phase zero.
    static void estimatePhases(std::vector<RefinedPartial>& partials,
                               const float* samples, size_t numSamples,
                               float sampleRate,
                               float onsetDelayMs) noexcept {
        if (!samples || numSamples < 256 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f)
            return;

        const size_t onset = std::min(
            numSamples - 1,
            static_cast<size_t>(std::max(0.0f, onsetDelayMs) *
                                0.001f * sampleRate));
        const size_t wanted = static_cast<size_t>(sampleRate * 0.16f);
        const size_t windowSize = std::min(numSamples - onset,
                                           std::max<size_t>(256, wanted));
        if (windowSize < 256)
            return;

        const double denominator =
            static_cast<double>(std::max<size_t>(1, windowSize - 1));
        for (auto& partial : partials) {
            if (!std::isfinite(partial.frequency) ||
                partial.frequency < 10.0f ||
                partial.frequency >= sampleRate * 0.49f)
                continue;

            const double omega = 2.0 * 3.14159265358979323846 *
                static_cast<double>(partial.frequency) / sampleRate;
            const double stepReal = std::cos(omega);
            const double stepImag = std::sin(omega);
            double oscillatorReal = 1.0;
            double oscillatorImag = 0.0;
            double projectionReal = 0.0;
            double projectionImag = 0.0;

            for (size_t frame = 0; frame < windowSize; ++frame) {
                const float input = samples[onset + frame];
                if (!std::isfinite(input)) {
                    projectionReal = 0.0;
                    projectionImag = 0.0;
                    break;
                }
                // A gentle linear taper emphasizes the initial timbre while
                // retaining enough low-frequency cycles for stable phase.
                const double taper = 1.0 -
                    0.45 * static_cast<double>(frame) / denominator;
                const double value = static_cast<double>(input) * taper;
                projectionReal += value * oscillatorReal;
                projectionImag -= value * oscillatorImag;

                const double nextReal =
                    oscillatorReal * stepReal - oscillatorImag * stepImag;
                oscillatorImag =
                    oscillatorReal * stepImag + oscillatorImag * stepReal;
                oscillatorReal = nextReal;
            }

            if (std::abs(projectionReal) + std::abs(projectionImag) > 1.0e-12)
                partial.phase = static_cast<float>(
                    std::atan2(projectionImag, projectionReal));
        }
    }

    // Convert refined partials into the engine's Partial format
    // applying measured inharmonicity later
    static std::vector<Partial> toEnginePartials(
        const std::vector<RefinedPartial>& refined,
        float expectedF0,
        float inharmonicityB)
    {
        std::vector<Partial> out;
        out.reserve(refined.size());
        for (const auto& r : refined) {
            Partial p;
            // Prefer model frequency if we have a good harmonic number
            float modelFreq = inharmonicPartialFreq(expectedF0, inharmonicityB, r.harmonicHint);
            // Blend measured vs model based on confidence
            float measuredRatio = r.frequency / expectedF0;
            float modelRatio = modelFreq / expectedF0;
            p.frequencyRatio = lerp(measuredRatio, modelRatio, 0.35f * r.confidence);
            p.amplitude = r.amplitude;
            p.phase = r.phase;
            p.decayRate = 0.6f + 0.2f * static_cast<float>(r.harmonicHint);
            p.confidence = r.confidence;
            out.push_back(p);
        }
        // Preserve the measured spectral shape while normalizing the
        // *total partial energy*, not just the loudest lane. Peak-normalizing
        // every partial to 1.0 lets dozens of harmonics sum into an overloaded
        // waveform; the old master soft clip then turned that overload into
        // audible extra harmonics and harsh distortion.
        double totalEnergy = 0.0;
        for (const auto& p : out) {
            if (std::isfinite(p.amplitude) && p.amplitude > 0.0f)
                totalEnergy += static_cast<double>(p.amplitude) * p.amplitude;
        }
        if (totalEnergy > 1.0e-18) {
            const float normalization =
                static_cast<float>(1.0 / std::sqrt(totalEnergy));
            for (auto& p : out)
                p.amplitude = std::isfinite(p.amplitude)
                    ? std::max(0.0f, p.amplitude) * normalization
                    : 0.0f;
        }
        return out;
    }
};

} // namespace sfs
