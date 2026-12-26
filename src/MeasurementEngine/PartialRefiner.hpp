#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>
#include <algorithm>
#include <limits>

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
        float decayRate = 0.0f; // measured per-partial exponential rate (1/s)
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

            // A genuine piano-string partial follows a stiff-string
            // harmonic series. The allowed deviation grows quadratically
            // with harmonic number, accommodating inharmonicity while
            // rejecting independent body/noise peaks near low harmonics.
            const float ideal = rp.harmonicHint * expectedF0;
            if (!std::isfinite(ideal) || ideal <= 0.0f)
                continue;
            const float centsOff = 1200.0f *
                std::log2(std::max(freq, 1.0f) / ideal);
            const float maxDeviationCents =
                45.0f + 1.5f * static_cast<float>(
                    rp.harmonicHint * rp.harmonicHint);
            if (!std::isfinite(centsOff) ||
                std::abs(centsOff) > maxDeviationCents)
                continue;

            rp.confidence = clamp(
                1.0f - std::abs(centsOff) / maxDeviationCents,
                0.05f, 1.0f);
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

    // Refine CQT peak locations with a continuous-frequency waveform fit.
    // A narrow bounded search around each CQT peak provides sub-bin pitch
    // estimates while reusing one Hann window for the entire partial set.
    static void refineFrequenciesFromWaveform(
        std::vector<RefinedPartial>& partials,
        const float* samples, size_t numSamples,
        float sampleRate, float onsetDelayMs, float attackTime) {
        if (partials.empty() || !samples || numSamples < 2048 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            !std::isfinite(onsetDelayMs) || !std::isfinite(attackTime))
            return;

        const double startSeconds =
            std::max(0.0, static_cast<double>(onsetDelayMs) * 0.001) +
            std::max(0.0, static_cast<double>(attackTime)) * 0.65 + 0.015;
        const size_t start = std::min(
            numSamples - 1,
            static_cast<size_t>(startSeconds * sampleRate));
        const size_t remaining = numSamples - start;
        const size_t windowSize = std::min<size_t>(32768, remaining);
        if (windowSize < static_cast<size_t>(sampleRate * 0.08f) ||
            windowSize < 2048)
            return;

        std::vector<float> window(windowSize);
        const double denominator = static_cast<double>(windowSize - 1);
        for (size_t i = 0; i < windowSize; ++i) {
            const double phase = 2.0 * static_cast<double>(kPi) *
                static_cast<double>(i) / denominator;
            window[i] = static_cast<float>(0.5 * (1.0 - std::cos(phase)));
        }

        constexpr double kGoldenRatioConjugate = 0.6180339887498948482;
        for (auto& partial : partials) {
            const double initialFrequency = partial.frequency;
            if (!std::isfinite(initialFrequency) ||
                initialFrequency < 20.0 ||
                initialFrequency >= sampleRate * 0.45f ||
                partial.confidence < 0.10f)
                continue;

            // CQT's 36 bins/octave plus log-parabolic interpolation normally
            // leaves less than 1% error. Keep the fit bounded to avoid jumping
            // to an adjacent partial or a distant noise resonance.
            double lower = std::max(20.0, initialFrequency * 0.985);
            double upper = std::min(
                static_cast<double>(sampleRate) * 0.45,
                initialFrequency * 1.015);
            if (upper - lower < 0.05)
                continue;

            double x1 = upper -
                kGoldenRatioConjugate * (upper - lower);
            double x2 = lower +
                kGoldenRatioConjugate * (upper - lower);
            double y1 = projectionEnergy_(
                samples, start, window, sampleRate, x1);
            double y2 = projectionEnergy_(
                samples, start, window, sampleRate, x2);

            for (int iteration = 0; iteration < 10; ++iteration) {
                if (y1 < y2) {
                    lower = x1;
                    x1 = x2;
                    y1 = y2;
                    x2 = lower +
                        kGoldenRatioConjugate * (upper - lower);
                    y2 = projectionEnergy_(
                        samples, start, window, sampleRate, x2);
                } else {
                    upper = x2;
                    x2 = x1;
                    y2 = y1;
                    x1 = upper -
                        kGoldenRatioConjugate * (upper - lower);
                    y1 = projectionEnergy_(
                        samples, start, window, sampleRate, x1);
                }
            }

            const double refinedFrequency = 0.5 * (lower + upper);
            const double edgeTolerance =
                (initialFrequency * 0.015) * 0.02;
            if (refinedFrequency <= initialFrequency * 0.985 + edgeTolerance ||
                refinedFrequency >= initialFrequency * 1.015 - edgeTolerance)
                continue;
            partial.frequency = static_cast<float>(refinedFrequency);
        }
    }

    // Estimate each partial's phase from the original attack waveform.
    // This legacy analysis helper reports phase at the measured onset sample.
    static void estimatePhases(std::vector<RefinedPartial>& partials,
                               const float* samples, size_t numSamples,
                               float sampleRate,
                               float onsetDelayMs) noexcept {
        for (auto& partial : partials) {
            float phase = 0.0f;
            if (estimatePhaseAtFrequency_(
                    samples, numSamples, sampleRate, partial.frequency,
                    onsetDelayMs, phase))
                partial.phase = phase;
        }
    }

    // Estimate phase at the exact frequency that the renderer will use after
    // measured and inharmonic model frequencies have been blended. Return the
    // phase at the source onset; Voice pre-rotates the resonator state using
    // its actual bent frequency immediately before excitation.
    static void estimateEnginePhases(std::vector<Partial>& partials,
                                     const float* samples, size_t numSamples,
                                     float sampleRate, float expectedF0,
                                     float onsetDelayMs) noexcept {
        if (!std::isfinite(expectedF0) || expectedF0 <= 0.0f)
            return;
        for (auto& partial : partials) {
            if (!std::isfinite(partial.frequencyRatio) ||
                partial.frequencyRatio <= 0.0f)
                continue;
            const float renderFrequency = expectedF0 * partial.frequencyRatio;
            float measuredPhase = 0.0f;
            if (!estimatePhaseAtFrequency_(
                    samples, numSamples, sampleRate, renderFrequency,
                    onsetDelayMs, measuredPhase))
                continue;
            // Store the phase at the acoustic onset. Voice applies the
            // one-sample resonator advance using its actual pitch-bent frequency.
            partial.phase = measuredPhase;
        }
    }

private:
    static double projectionEnergy_(
        const float* samples, size_t start,
        const std::vector<float>& window,
        float sampleRate, double frequency) noexcept {
        const double omega = 2.0 * static_cast<double>(kPi) *
            frequency / static_cast<double>(sampleRate);
        const double stepReal = std::cos(omega);
        const double stepImag = std::sin(omega);
        double oscillatorReal = 1.0;
        double oscillatorImag = 0.0;
        double projectionReal = 0.0;
        double projectionImag = 0.0;

        for (size_t i = 0; i < window.size(); ++i) {
            const double value = static_cast<double>(samples[start + i]) *
                                 static_cast<double>(window[i]);
            projectionReal += value * oscillatorReal;
            projectionImag -= value * oscillatorImag;
            const double nextReal =
                oscillatorReal * stepReal - oscillatorImag * stepImag;
            oscillatorImag =
                oscillatorReal * stepImag + oscillatorImag * stepReal;
            oscillatorReal = nextReal;
            if ((i & 1023u) == 1023u) {
                const double magnitude = std::hypot(
                    oscillatorReal, oscillatorImag);
                if (magnitude > 1.0e-12) {
                    oscillatorReal /= magnitude;
                    oscillatorImag /= magnitude;
                }
            }
        }
        return projectionReal * projectionReal +
               projectionImag * projectionImag;
    }

    static bool estimatePhaseAtFrequency_(
        const float* samples, size_t numSamples, float sampleRate,
        float frequency, float onsetDelayMs, float& phaseRadians) noexcept {
        if (!samples || numSamples < 256 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            !std::isfinite(frequency) || frequency < 10.0f ||
            frequency >= sampleRate * 0.49f ||
            !std::isfinite(onsetDelayMs))
            return false;

        const size_t onset = std::min(
            numSamples - 1,
            static_cast<size_t>(std::max(0.0f, onsetDelayMs) *
                                0.001f * sampleRate));
        const size_t wanted = static_cast<size_t>(sampleRate * 0.16f);
        const size_t windowSize = std::min(numSamples - onset,
                                           std::max<size_t>(256, wanted));
        if (windowSize < 256)
            return false;

        const double omega = 2.0 * static_cast<double>(kPi) *
            static_cast<double>(frequency) / static_cast<double>(sampleRate);
        const double stepReal = std::cos(omega);
        const double stepImag = std::sin(omega);
        const double denominator =
            static_cast<double>(std::max<size_t>(1, windowSize - 1));
        double oscillatorReal = 1.0;
        double oscillatorImag = 0.0;
        double projectionReal = 0.0;
        double projectionImag = 0.0;

        for (size_t frame = 0; frame < windowSize; ++frame) {
            const float input = samples[onset + frame];
            if (!std::isfinite(input))
                return false;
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

        if (std::abs(projectionReal) + std::abs(projectionImag) <= 1.0e-12)
            return false;
        phaseRadians = static_cast<float>(
            std::atan2(projectionImag, projectionReal));
        return std::isfinite(phaseRadians);
    }

public:
    // Convert refined partials into the engine's Partial format
    // applying measured inharmonicity later
    static std::vector<Partial> toEnginePartials(
        const std::vector<RefinedPartial>& refined,
        float expectedF0,
        float inharmonicityB)
    {
        std::vector<Partial> out;
        out.reserve(refined.size());
        if (!std::isfinite(expectedF0) || expectedF0 < 10.0f)
            return out;

        const float safeB = std::isfinite(inharmonicityB)
            ? clamp(inharmonicityB, 0.0f, 0.02f) : 0.0001f;
        for (const auto& r : refined) {
            if (!std::isfinite(r.frequency) || r.frequency <= 0.0f ||
                !std::isfinite(r.amplitude) || r.amplitude <= 0.0f ||
                !std::isfinite(r.confidence) || r.confidence < 0.02f)
                continue;

            const float measuredRatio = r.frequency / expectedF0;
            if (!std::isfinite(measuredRatio) || measuredRatio < 0.5f ||
                measuredRatio > 48.0f)
                continue;

            // Piano string partials are not integer multiples of f0:
            // f(n)=n*f0*sqrt(1+B*n^2). Rounding f/f0 to an integer assigns
            // the wrong mode number as stiffness increases. For example, the
            // 20th partial of a stiff string can lie near the 30th harmonic.
            // Re-identify the mode against the fitted stiff-string series
            // before applying any model correction.
            int harmonicNumber = 1;
            float modelFreq = inharmonicPartialFreq(
                expectedF0, safeB, harmonicNumber);
            float bestCents = std::numeric_limits<float>::infinity();
            for (int candidate = 1; candidate <= 64; ++candidate) {
                const float candidateFrequency = inharmonicPartialFreq(
                    expectedF0, safeB, candidate);
                if (!std::isfinite(candidateFrequency) ||
                    candidateFrequency <= 0.0f)
                    continue;
                const float cents = std::abs(1200.0f * std::log2(
                    r.frequency / candidateFrequency));
                if (cents < bestCents) {
                    bestCents = cents;
                    harmonicNumber = candidate;
                    modelFreq = candidateFrequency;
                }
            }

            // The measured frequency remains authoritative. The model only
            // contributes a small correction when it independently agrees
            // with the observation; a poor B fit cannot pull a valid partial
            // onto a different resonant frequency.
            const float modelRatio = modelFreq / expectedF0;
            const float modelConfidence = bestCents <= 90.0f
                ? clamp(1.0f - bestCents / 90.0f, 0.0f, 1.0f)
                : 0.0f;
            const float modelBlend = 0.20f *
                clamp(r.confidence, 0.0f, 1.0f) * modelConfidence;

            Partial p;
            p.frequencyRatio = lerp(
                measuredRatio, modelRatio, modelBlend);
            p.amplitude = r.amplitude;
            p.phase = std::isfinite(r.phase) ? r.phase : 0.0f;
            p.decayRate = std::isfinite(r.decayRate) && r.decayRate > 0.0f
                ? clamp(r.decayRate, 0.05f, 120.0f)
                : (0.6f + 0.2f * static_cast<float>(harmonicNumber));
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
