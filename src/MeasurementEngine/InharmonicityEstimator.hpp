#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <array>
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

// Estimates f0 and piano-string inharmonicity from measured spectral partials.
// f_n = n * f0 * sqrt(1 + B * n^2)
// Squaring f_n / n turns the model into a weighted linear regression.
class InharmonicityEstimator {
public:
    struct Result {
        float B = 0.0001f;
        float f0 = 0.0f;
        float confidence = 0.0f;
        int numPartialsUsed = 0;
        float fitErrorCents = 0.0f;
    };

    static Result estimate(
        const std::vector<std::pair<float, float>>& partials,
        float expectedF0) {
        Result result;
        result.f0 = expectedF0;
        if (!std::isfinite(expectedF0) || expectedF0 < 10.0f ||
            partials.size() < 3) {
            result.confidence = 0.05f;
            return result;
        }

        struct Observation {
            double x = 0.0;
            double y = 0.0;
            double baseWeight = 0.0;
            double weight = 0.0;
            int harmonic = 0;
        };
        std::array<Observation, 64> observations{};
        const size_t maximum = std::min(partials.size(), observations.size());
        float maximumAmplitude = 0.0f;
        for (size_t i = 0; i < maximum; ++i) {
            const auto [frequency, amplitude] = partials[i];
            if (std::isfinite(frequency) && std::isfinite(amplitude))
                maximumAmplitude = std::max(maximumAmplitude, amplitude);
        }
        if (maximumAmplitude <= 1.0e-9f) {
            result.confidence = 0.05f;
            return result;
        }

        size_t count = 0;
        int minimumHarmonic = 64;
        int maximumHarmonic = 0;
        for (size_t i = 0; i < maximum; ++i) {
            const auto [frequency, amplitude] = partials[i];
            if (!std::isfinite(frequency) || !std::isfinite(amplitude) ||
                frequency <= 0.0f || amplitude < maximumAmplitude * 0.005f)
                continue;

            const int harmonic = static_cast<int>(
                std::lround(frequency / expectedF0));
            if (harmonic < 1 || harmonic > 12)
                continue;
            const double ratio = static_cast<double>(frequency) /
                (static_cast<double>(harmonic) * expectedF0);
            if (ratio < 0.90 || ratio > 1.10)
                continue;

            const double n = static_cast<double>(harmonic);
            const double normalizedAmplitude =
                std::max(0.0, static_cast<double>(amplitude) /
                                maximumAmplitude);
            const double weight = std::sqrt(normalizedAmplitude);
            auto& observation = observations[count++];
            observation.x = n * n;
            observation.y = std::pow(
                static_cast<double>(frequency) / n, 2.0);
            observation.baseWeight = weight;
            observation.weight = weight;
            observation.harmonic = harmonic;
            minimumHarmonic = std::min(minimumHarmonic, harmonic);
            maximumHarmonic = std::max(maximumHarmonic, harmonic);
        }

        if (count < 3) {
            result.B = 0.0001f;
            result.confidence = 0.10f;
            return result;
        }

        double intercept = 0.0;
        double slope = 0.0;
        for (int pass = 0; pass < 3; ++pass) {
            double sumW = 0.0, sumX = 0.0, sumY = 0.0;
            double sumXX = 0.0, sumXY = 0.0;
            for (size_t i = 0; i < count; ++i) {
                const auto& observation = observations[i];
                const double weight = observation.weight;
                sumW += weight;
                sumX += weight * observation.x;
                sumY += weight * observation.y;
                sumXX += weight * observation.x * observation.x;
                sumXY += weight * observation.x * observation.y;
            }
            const double denominator = sumW * sumXX - sumX * sumX;
            if (sumW <= 1.0e-12 || std::abs(denominator) <= 1.0e-16) {
                result.B = 0.0001f;
                result.confidence = 0.10f;
                return result;
            }
            slope = (sumW * sumXY - sumX * sumY) / denominator;
            intercept = (sumY - slope * sumX) / sumW;
            if (pass == 2)
                break;

            std::array<double, 64> residuals{};
            for (size_t i = 0; i < count; ++i) {
                const auto& observation = observations[i];
                residuals[i] = std::abs(
                    observation.y -
                    (intercept + slope * observation.x));
            }
            std::sort(residuals.begin(), residuals.begin() +
                      static_cast<std::ptrdiff_t>(count));
            const double median = residuals[count / 2];
            const double robustScale = std::max(1.0e-10, 1.4826 * median);
            const double huberLimit = 2.5 * robustScale;
            for (size_t i = 0; i < count; ++i) {
                const auto& observation = observations[i];
                const double residual = std::abs(
                    observation.y -
                    (intercept + slope * observation.x));
                const double robustWeight = residual <= huberLimit
                    ? 1.0 : huberLimit / std::max(residual, 1.0e-15);
                observations[i].weight =
                    observations[i].baseWeight * robustWeight;
            }
        }

        if (!std::isfinite(intercept) || !std::isfinite(slope) ||
            intercept <= 0.0) {
            result.B = 0.0001f;
            result.confidence = 0.10f;
            return result;
        }

        const double estimatedF0 = std::sqrt(intercept);
        const double estimatedB = std::max(0.0, slope / intercept);
        if (!std::isfinite(estimatedF0) ||
            estimatedF0 < expectedF0 * 0.90 ||
            estimatedF0 > expectedF0 * 1.10 ||
            !std::isfinite(estimatedB) || estimatedB > 0.02) {
            result.B = 0.0001f;
            result.confidence = 0.10f;
            return result;
        }

        double weightedSquaredCents = 0.0;
        double totalWeight = 0.0;
        for (size_t i = 0; i < count; ++i) {
            const auto& observation = observations[i];
            const double n = static_cast<double>(observation.harmonic);
            const double predicted = n * std::sqrt(
                intercept + slope * observation.x);
            const double measured = n * std::sqrt(observation.y);
            const double cents = 1200.0 * std::log2(
                measured / std::max(predicted, 1.0e-12));
            weightedSquaredCents += observation.weight * cents * cents;
            totalWeight += observation.weight;
        }
        const double rmsCents = totalWeight > 1.0e-12
            ? std::sqrt(weightedSquaredCents / totalWeight) : 100.0;
        const double fitQuality = std::exp(-rmsCents / 12.0);
        const double support = std::clamp(
            static_cast<double>(count - 2) / 8.0, 0.0, 1.0);
        const double span = std::clamp(
            static_cast<double>(maximumHarmonic - minimumHarmonic) / 8.0,
            0.0, 1.0);

        result.f0 = static_cast<float>(estimatedF0);
        result.B = static_cast<float>(estimatedB);
        result.numPartialsUsed = static_cast<int>(count);
        result.fitErrorCents = static_cast<float>(rmsCents);
        result.confidence = clamp(
            static_cast<float>(0.20 + 0.45 * fitQuality +
                               0.20 * support + 0.15 * span),
            0.0f, 0.99f);
        return result;
    }
};

} // namespace sfs
