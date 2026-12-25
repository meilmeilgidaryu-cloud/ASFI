#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Estimates inharmonicity coefficient B from a set of measured partial frequencies.
// Model: f_n = n * f0 * sqrt(1 + B * n^2)
class InharmonicityEstimator {
public:
    struct Result {
        float B = 0.0f;
        float f0 = 0.0f;
        float confidence = 0.0f;
        int   numPartialsUsed = 0;
    };

    // partials: list of {frequencyHz, amplitude}
    static Result estimate(const std::vector<std::pair<float, float>>& partials,
                           float expectedF0) {
        Result r;
        r.f0 = expectedF0;
        if (partials.size() < 3) {
            r.confidence = 0.1f;
            return r;
        }

        // Simple least-squares fit for B
        // For each partial n ≈ freq / f0, solve for B
        std::vector<float> Bcandidates;
        Bcandidates.reserve(partials.size());

        for (size_t i = 0; i < partials.size(); ++i) {
            float freq = partials[i].first;
            float amp  = partials[i].second;
            if (amp < 0.01f) continue;

            // Estimate harmonic number
            float nApprox = freq / expectedF0;
            int n = static_cast<int>(std::round(nApprox));
            if (n < 1 || n > 40) continue;

            // f_n / (n * f0) = sqrt(1 + B n^2)
            float ratio = freq / (static_cast<float>(n) * expectedF0);
            if (ratio < 1.0f) continue;
            float inside = ratio * ratio - 1.0f;
            float n2 = static_cast<float>(n * n);
            if (n2 < 1.0f) continue;
            float B = inside / n2;
            if (B > 0.0f && B < 0.01f) { // realistic range for piano
                Bcandidates.push_back(B);
            }
        }

        if (Bcandidates.empty()) {
            r.confidence = 0.2f;
            r.B = 0.0001f;
            return r;
        }

        // Median for robustness
        std::sort(Bcandidates.begin(), Bcandidates.end());
        r.B = Bcandidates[Bcandidates.size() / 2];
        r.numPartialsUsed = static_cast<int>(Bcandidates.size());
        r.confidence = clamp(static_cast<float>(Bcandidates.size()) / 12.0f, 0.2f, 0.95f);
        return r;
    }
};

} // namespace sfs
