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
        if (numBins_ == 0 || numSamples < 512) return spectrogram;

        // For each bin we use a different window length (CQT property)
        // Simplified: process with overlapping frames using Goertzel-like kernels
        const size_t maxWindow = static_cast<size_t>(params_.sampleRate * Q_ / params_.minFreq);
        const size_t hop = std::max(size_t(64), maxWindow / 8);
        lastHopSize_ = hop;

        for (size_t pos = 0; pos + 512 < numSamples; pos += hop) {
            std::vector<float> frameMags(numBins_, 0.0f);

            for (int k = 0; k < numBins_; ++k) {
                float freq = freqs_[k];
                // Window length proportional to period * Q
                size_t N = static_cast<size_t>(params_.sampleRate * Q_ / freq);
                N = std::min(N, numSamples - pos);
                N = std::min(N, size_t(8192));
                if (N < 32) continue;

                float re = 0.0f, im = 0.0f;
                float w = kTwoPi * freq / params_.sampleRate;
                for (size_t n = 0; n < N; ++n) {
                    float window = 0.5f * (1.0f - std::cos(kTwoPi * n / (N - 1))); // Hann
                    float s = samples[pos + n] * window;
                    re += s * std::cos(w * n);
                    im += s * std::sin(w * n);
                }
                float norm = 1.0f / static_cast<float>(N);
                frameMags[k] = std::sqrt(re * re + im * im) * norm;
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

        // Find local peaks
        for (size_t k = 2; k + 2 < avgMag.size(); ++k) {
            if (avgMag[k] > avgMag[k-1] && avgMag[k] > avgMag[k+1] &&
                avgMag[k] > avgMag[k-2] && avgMag[k] > avgMag[k+2] &&
                avgMag[k] > 0.001f) {

                TrackedPartial p;
                p.frequency = freqs[k];
                p.amplitude = avgMag[k];
                p.harmonicNumber = static_cast<int>(std::round(p.frequency / expectedF0));
                if (p.harmonicNumber < 1) p.harmonicNumber = 1;
                p.confidence = std::min(1.0f, avgMag[k] * 10.0f);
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
