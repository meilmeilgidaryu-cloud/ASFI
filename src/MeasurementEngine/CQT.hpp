#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <complex>
#include <cmath>
#include <algorithm>

namespace sfs {

// Constant-Q Transform (simplified but real implementation)
// 36 bins/octave foundation. Full optimized VQT can replace later.
class CQT {
public:
    struct Params {
        float minFreq = 27.5f;          // A0
        float maxFreq = 5000.0f;
        int   binsPerOctave = 36;
        float sampleRate = 48000.0f;
        float hopFactor = 0.25f;        // hop = window / 4
    };

    void prepare(const Params& p) {
        params_ = p;
        // Calculate number of bins
        float octaves = std::log2(params_.maxFreq / params_.minFreq);
        numBins_ = static_cast<int>(std::ceil(octaves * params_.binsPerOctave)) + 1;
        freqs_.resize(numBins_);
        Q_ = 1.0f / (std::pow(2.0f, 1.0f / params_.binsPerOctave) - 1.0f);

        for (int k = 0; k < numBins_; ++k) {
            freqs_[k] = params_.minFreq * std::pow(2.0f, static_cast<float>(k) / params_.binsPerOctave);
        }
    }

    // Process a mono buffer → magnitude spectrogram (frames x bins)
    // Returns vector of frames, each frame is vector of magnitudes
    std::vector<std::vector<float>> process(const float* samples, size_t numSamples) {
        std::vector<std::vector<float>> spectrogram;
        if (!samples || numBins_ == 0 || numSamples < 512)
            return spectrogram;

        const size_t theoreticalMaxWindow = static_cast<size_t>(
            params_.sampleRate * Q_ / params_.minFreq);
        const size_t effectiveMaxWindow = std::min(
            {theoreticalMaxWindow, numSamples, size_t(8192)});
        const float hopFactor = std::isfinite(params_.hopFactor)
            ? clamp(params_.hopFactor, 0.0625f, 1.0f) : 0.25f;
        // Use the actual capped window. The previous hop used the uncapped
        // theoretical low-frequency window, so low-note frames could skip
        // several entire 8192-sample analysis windows.
        lastHopSize_ = std::max<size_t>(64,
            static_cast<size_t>(std::lround(effectiveMaxWindow * hopFactor)));

        struct BinKernel {
            std::vector<float> real;
            std::vector<float> imag;
        };
        std::vector<BinKernel> kernels(static_cast<size_t>(numBins_));
        std::vector<size_t> windowSizes(static_cast<size_t>(numBins_), 0);

        for (int k = 0; k < numBins_; ++k) {
            const float freq = freqs_[static_cast<size_t>(k)];
            size_t windowSize = static_cast<size_t>(
                params_.sampleRate * Q_ / freq);
            windowSize = std::min(windowSize, numSamples);
            windowSize = std::min(windowSize, size_t(8192));
            if (windowSize < 32)
                continue;

            windowSizes[static_cast<size_t>(k)] = windowSize;
            auto& kernel = kernels[static_cast<size_t>(k)];
            kernel.real.resize(windowSize);
            kernel.imag.resize(windowSize);
            const float omega = kTwoPi * freq / params_.sampleRate;
            const float denominator = static_cast<float>(windowSize - 1);
            for (size_t n = 0; n < windowSize; ++n) {
                const float window = 0.5f * (1.0f - std::cos(
                    kTwoPi * static_cast<float>(n) / denominator));
                kernel.real[n] = window * std::cos(omega * static_cast<float>(n));
                kernel.imag[n] = window * std::sin(omega * static_cast<float>(n));
            }
        }

        spectrogram.reserve((numSamples + lastHopSize_ - 1) / lastHopSize_);
        for (size_t pos = 0; pos + 512 < numSamples; pos += lastHopSize_) {
            std::vector<float> frameMags(static_cast<size_t>(numBins_), 0.0f);
            const size_t remaining = numSamples - pos;

            for (int k = 0; k < numBins_; ++k) {
                const size_t index = static_cast<size_t>(k);
                const size_t baseWindowSize = windowSizes[index];
                if (baseWindowSize < 32)
                    continue;

                // Match the original truncated-tail behavior exactly: when
                // fewer samples remain than the nominal window, its Hann
                // window must be recomputed for that shorter N.
                const size_t windowSize = std::min(baseWindowSize, remaining);
                if (windowSize < 32)
                    continue;

                float re = 0.0f;
                float im = 0.0f;
                if (windowSize == baseWindowSize) {
                    const auto& kernel = kernels[index];
                    for (size_t n = 0; n < windowSize; ++n) {
                        const float sample = samples[pos + n];
                        re += sample * kernel.real[n];
                        im += sample * kernel.imag[n];
                    }
                } else {
                    const float freq = freqs_[index];
                    const float omega = kTwoPi * freq / params_.sampleRate;
                    const float denominator = static_cast<float>(windowSize - 1);
                    for (size_t n = 0; n < windowSize; ++n) {
                        const float window = 0.5f * (1.0f - std::cos(
                            kTwoPi * static_cast<float>(n) / denominator));
                        const float sample = samples[pos + n] * window;
                        re += sample * std::cos(omega * static_cast<float>(n));
                        im += sample * std::sin(omega * static_cast<float>(n));
                    }
                }

                const float norm = 1.0f / static_cast<float>(windowSize);
                frameMags[index] = std::sqrt(re * re + im * im) * norm;
            }
            spectrogram.push_back(std::move(frameMags));
        }
        return spectrogram;
    }

    const std::vector<float>& frequencies() const { return freqs_; }
    int numBins() const { return numBins_; }
    size_t frameHop() const noexcept { return lastHopSize_; }

private:
    Params params_;
    int numBins_ = 0;
    float Q_ = 34.0f;
    size_t lastHopSize_ = 0;
    std::vector<float> freqs_;
};

// Simple peak picking + partial tracking from CQT spectrogram
class PartialTracker {
public:
    struct TrackedPartial {
        float frequency = 0.0f;
        float amplitude = 0.0f;
        float confidence = 0.0f;
        int   harmonicNumber = 0;
    };

    static std::vector<TrackedPartial> track(const std::vector<std::vector<float>>& spectrogram,
                                             const std::vector<float>& freqs,
                                             float expectedF0,
                                             float sampleRate) {
        std::vector<TrackedPartial> result;
        if (spectrogram.empty() || freqs.empty()) return result;

        // Average magnitude across time for stability
        std::vector<float> avgMag(freqs.size(), 0.0f);
        for (const auto& frame : spectrogram) {
            for (size_t k = 0; k < std::min(frame.size(), avgMag.size()); ++k) {
                avgMag[k] += frame[k];
            }
        }
        float inv = 1.0f / spectrogram.size();
        for (auto& m : avgMag) m *= inv;

        // Use a relative threshold rather than an absolute amplitude
        // gate. Quiet piano layers and long decaying samples can have low
        // whole-file average magnitudes even when their harmonic peaks are
        // clearly measurable relative to the same recording.
        const float maximumMagnitude = avgMag.empty() ? 0.0f :
            *std::max_element(avgMag.begin(), avgMag.end());
        const float minimumPeakMagnitude =
            std::max(1.0e-7f, maximumMagnitude * 0.015f);

        // Find local peaks
        for (size_t k = 2; k + 2 < avgMag.size(); ++k) {
            if (avgMag[k] > avgMag[k-1] && avgMag[k] > avgMag[k+1] &&
                avgMag[k] > avgMag[k-2] && avgMag[k] > avgMag[k+2] &&
                avgMag[k] > minimumPeakMagnitude) {

                TrackedPartial p;

                // CQT bins are uniformly spaced in log-frequency. A
                // three-point parabolic interpolation in log magnitude gives
                // a sub-bin estimate instead of snapping every piano partial
                // to one of only 36 bins per octave.
                const float leftMagnitude =
                    std::max(avgMag[k - 1], 1.0e-12f);
                const float centerMagnitude =
                    std::max(avgMag[k], 1.0e-12f);
                const float rightMagnitude =
                    std::max(avgMag[k + 1], 1.0e-12f);
                const float leftLog = std::log(leftMagnitude);
                const float centerLog = std::log(centerMagnitude);
                const float rightLog = std::log(rightMagnitude);
                const float curvature =
                    leftLog - 2.0f * centerLog + rightLog;
                const float fractionalBin = std::abs(curvature) > 1.0e-8f
                    ? clamp(0.5f * (leftLog - rightLog) / curvature,
                            -0.5f, 0.5f)
                    : 0.0f;
                const float logBinWidth =
                    std::log(freqs[k + 1] / freqs[k]);
                p.frequency = freqs[k] *
                    std::exp(fractionalBin * logBinWidth);
                p.amplitude = std::exp(
                    centerLog - 0.25f * (leftLog - rightLog) * fractionalBin);
                p.harmonicNumber = static_cast<int>(
                    std::round(p.frequency / expectedF0));
                if (p.harmonicNumber < 1) p.harmonicNumber = 1;
                const float peakContrast = std::max(
                    0.0f, centerMagnitude -
                        0.5f * (leftMagnitude + rightMagnitude));
                p.confidence = clamp(
                    std::min(1.0f, p.amplitude * 10.0f) *
                        (0.5f + 0.5f * peakContrast /
                            std::max(centerMagnitude, 1.0e-12f)),
                    0.0f, 1.0f);
                result.push_back(p);
            }
        }

        // Sort by amplitude and keep strongest
        std::sort(result.begin(), result.end(),
                  [](const auto& a, const auto& b) { return a.amplitude > b.amplitude; });
        if (result.size() > 40) result.resize(40);

        return result;
    }
};

} // namespace sfs
