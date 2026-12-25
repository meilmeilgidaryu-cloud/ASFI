#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Harmonic-Percussive Source Separation (median-filter based, classic Fitzgerald style)
// Applied on a magnitude spectrogram (frames x frequency bins)
class HPSS {
public:
    struct Result {
        std::vector<std::vector<float>> harmonic;   // same shape as input
        std::vector<std::vector<float>> percussive;
    };

    // harmFilterLen / percFilterLen in frames / bins
    static Result separate(const std::vector<std::vector<float>>& mag,
                           int harmFilterLen = 17,
                           int percFilterLen = 17) {
        Result r;
        if (mag.empty() || mag[0].empty()) return r;

        const size_t nFrames = mag.size();
        const size_t nBins   = mag[0].size();

        r.harmonic.assign(nFrames, std::vector<float>(nBins, 0.0f));
        r.percussive.assign(nFrames, std::vector<float>(nBins, 0.0f));

        // Horizontal median (harmonic) – across time for each bin
        std::vector<float> temp(nFrames);
        for (size_t b = 0; b < nBins; ++b) {
            for (size_t f = 0; f < nFrames; ++f) temp[f] = mag[f][b];
            for (size_t f = 0; f < nFrames; ++f) {
                r.harmonic[f][b] = medianFilter1D(temp, f, harmFilterLen);
            }
        }

        // Vertical median (percussive) – across frequency for each frame
        std::vector<float> tempB(nBins);
        for (size_t f = 0; f < nFrames; ++f) {
            for (size_t b = 0; b < nBins; ++b) tempB[b] = mag[f][b];
            for (size_t b = 0; b < nBins; ++b) {
                r.percussive[f][b] = medianFilter1D(tempB, b, percFilterLen);
            }
        }

        // Soft mask
        for (size_t f = 0; f < nFrames; ++f) {
            for (size_t b = 0; b < nBins; ++b) {
                float h = r.harmonic[f][b];
                float p = r.percussive[f][b];
                float eps = 1e-8f;
                float maskH = h / (h + p + eps);
                float maskP = p / (h + p + eps);
                r.harmonic[f][b]   = mag[f][b] * maskH;
                r.percussive[f][b] = mag[f][b] * maskP;
            }
        }
        return r;
    }

private:
    static float medianFilter1D(const std::vector<float>& x, size_t center, int win) {
        int half = win / 2;
        std::vector<float> window;
        window.reserve(win);
        int start = std::max(0, static_cast<int>(center) - half);
        int end   = std::min(static_cast<int>(x.size()), static_cast<int>(center) + half + 1);
        for (int i = start; i < end; ++i) window.push_back(x[i]);
        if (window.empty()) return 0.0f;
        std::nth_element(window.begin(), window.begin() + window.size() / 2, window.end());
        return window[window.size() / 2];
    }
};

} // namespace sfs
