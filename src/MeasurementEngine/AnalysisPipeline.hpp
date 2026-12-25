#pragma once

#include "Core/Types.hpp"
#include "InharmonicityEstimator.hpp"
#include "DecayModel.hpp"
#include "CQT.hpp"
#include "HPSS.hpp"
#include "PartialRefiner.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

class AnalysisPipeline {
public:
    struct AnalysisResult {
        float fundamentalHz = 0.0f;
        float inharmonicityB = 0.0001f;
        float confidence = 0.0f;
        std::vector<Partial> partials;
        MultiStageDecay decay;
        NoiseStatistics residual;
        float attackTime = 0.005f;
        float onsetDelaySeconds = 0.0f;
        std::array<float, 8> frequencyBandDecayRates{};
        float percussiveEnergy = 0.0f;
        float harmonicEnergy = 0.0f;
    };

    static AnalysisResult analyze(const float* samples, size_t numSamples,
                                  float sampleRate, float expectedF0) {
        AnalysisResult result;
        result.fundamentalHz = expectedF0;

        if (!samples || numSamples < 1024 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            sampleRate > 384000.0f || !std::isfinite(expectedF0) ||
            expectedF0 < 10.0f || expectedF0 > sampleRate * 0.45f) {
            result.confidence = 0.0f;
            return result;
        }

        // 1. Envelope → attack + multi-stage decay. Reject invalid or silent
        // source material before it reaches CQT/partial tracking.
        const size_t hop = 256;
        std::vector<float> envelope;
        envelope.reserve(numSamples / hop + 1);
        for (size_t i = 0; i + hop <= numSamples; i += hop) {
            double sum = 0.0;
            for (size_t j = 0; j < hop; ++j) {
                const float sample = samples[i + j];
                if (!std::isfinite(sample)) {
                    result.confidence = 0.0f;
                    return result;
                }
                sum += static_cast<double>(sample) * sample;
            }
            envelope.push_back(static_cast<float>(
                std::sqrt(sum / static_cast<double>(hop))));
        }
        if (envelope.empty()) {
            result.confidence = 0.0f;
            return result;
        }

        const float peak = *std::max_element(envelope.begin(), envelope.end());
        if (!std::isfinite(peak) || peak < 1.0e-8f) {
            result.confidence = 0.0f;
            return result;
        }
        size_t onsetIdx = 0;
        for (size_t i = 0; i < envelope.size(); ++i) {
            if (envelope[i] >= peak * 0.01f) { onsetIdx = i; break; }
        }
        size_t attackIdx = onsetIdx;
        for (size_t i = onsetIdx; i < envelope.size(); ++i) {
            if (envelope[i] >= peak * 0.9f) { attackIdx = i; break; }
        }
        result.onsetDelaySeconds =
            static_cast<float>(onsetIdx * hop) / sampleRate;
        result.attackTime = clamp(
            static_cast<float>((attackIdx - onsetIdx) * hop) / sampleRate,
            0.001f, 0.05f);
        result.decay = DecayFitter::fit(envelope, sampleRate / static_cast<float>(hop));

        // 2. CQT
        CQT cqt;
        CQT::Params cp;
        cp.minFreq = std::max(20.0f, expectedF0 * 0.7f);
        cp.maxFreq = std::min(sampleRate * 0.45f, expectedF0 * 48.0f);
        cp.binsPerOctave = 36;
        cp.sampleRate = sampleRate;
        cqt.prepare(cp);

        auto spectrogram = cqt.process(samples, numSamples);
        if (spectrogram.empty()) {
            result.confidence = 0.2f;
            return result;
        }

        // 3. HPSS
        auto hpss = HPSS::separate(spectrogram, 17, 17);

        float hEnergy = 0.0f, pEnergy = 0.0f;
        for (const auto& fr : hpss.harmonic)
            for (float v : fr) hEnergy += v * v;
        for (const auto& fr : hpss.percussive)
            for (float v : fr) pEnergy += v * v;
        result.harmonicEnergy = hEnergy;
        result.percussiveEnergy = pEnergy;

        // Estimate independent decay slopes for eight CQT frequency bands.
        // Each rate is fitted after that band's peak, avoiding attack frames.
        if (!hpss.harmonic.empty() && !hpss.harmonic.front().empty()) {
            const size_t frameCount = hpss.harmonic.size();
            const size_t binCount = hpss.harmonic.front().size();
            std::array<std::vector<float>, 8> bandEnvelopes;
            for (auto& band : bandEnvelopes)
                band.assign(frameCount, 0.0f);
            for (size_t frame = 0; frame < frameCount; ++frame) {
                const auto& values = hpss.harmonic[frame];
                for (size_t bin = 0; bin < std::min(binCount, values.size()); ++bin) {
                    const size_t band = std::min<size_t>(7, bin * 8 / binCount);
                    bandEnvelopes[band][frame] += values[bin] * values[bin];
                }
            }
            const float secondsPerFrame = static_cast<float>(cqt.hopSize()) /
                                          std::max(sampleRate, 1.0f);
            for (size_t band = 0; band < bandEnvelopes.size(); ++band) {
                auto& values = bandEnvelopes[band];
                for (float& value : values)
                    value = std::sqrt(std::max(0.0f, value));
                const auto peakIt = std::max_element(values.begin(), values.end());
                const float peakValue = peakIt == values.end() ? 0.0f : *peakIt;
                if (!std::isfinite(peakValue) || peakValue < 1.0e-8f)
                    continue;
                const size_t firstFrame =
                    static_cast<size_t>(peakIt - values.begin());
                double sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
                size_t count = 0;
                for (size_t frame = firstFrame; frame < frameCount; ++frame) {
                    const float amplitude = values[frame];
                    if (!std::isfinite(amplitude) ||
                        amplitude < peakValue * 0.01f)
                        continue;
                    const double time = static_cast<double>(
                        frame - firstFrame) * secondsPerFrame;
                    const double logAmplitude = std::log(
                        std::max(static_cast<double>(amplitude), 1.0e-12));
                    sumX += time;
                    sumY += logAmplitude;
                    sumXX += time * time;
                    sumXY += time * logAmplitude;
                    ++count;
                }
                const double denominator =
                    static_cast<double>(count) * sumXX - sumX * sumX;
                if (count >= 3 && std::abs(denominator) > 1.0e-12) {
                    const double slope =
                        (static_cast<double>(count) * sumXY - sumX * sumY) /
                        denominator;
                    result.frequencyBandDecayRates[band] = clamp(
                        static_cast<float>(-slope), 0.0f, 100.0f);
                }
            }
        }

        // 4. Peak picking on harmonic spectrogram
        auto tracked = PartialTracker::track(hpss.harmonic, cqt.frequencies(), expectedF0, sampleRate);

        std::vector<std::pair<float, float>> rawPeaks;
        for (const auto& t : tracked)
            rawPeaks.emplace_back(t.frequency, t.amplitude);

        // 5. Refine partials
        auto refined = PartialRefiner::refine(rawPeaks, expectedF0, sampleRate, 40);

        // 6. Inharmonicity from refined peaks
        std::vector<std::pair<float, float>> peaksForInh;
        for (const auto& r : refined)
            peaksForInh.emplace_back(r.frequency, r.amplitude);

        auto inh = InharmonicityEstimator::estimate(peaksForInh, expectedF0);
        result.inharmonicityB = inh.B;

        // 7. Convert to engine Partials (blend measured + model)
        result.partials = PartialRefiner::toEnginePartials(refined, expectedF0, inh.B);

        // Confidence
        float sepQuality = (hEnergy + pEnergy > 1e-8f) ? hEnergy / (hEnergy + pEnergy) : 0.5f;
        result.confidence = clamp(
            inh.confidence * 0.45f +
            (result.partials.size() >= 12 ? 0.30f : result.partials.size() * 0.02f) +
            sepQuality * 0.25f,
            0.1f, 0.98f);

        // Residual from percussive
        result.residual.energy = clamp(pEnergy / (hEnergy + pEnergy + 1e-8f) * 0.45f, 0.01f, 0.35f);
        result.residual.spectralTilt = -3.0f - 2.5f * sepQuality;

        if (!hpss.percussive.empty()) {
            size_t nBins = hpss.percussive[0].size();
            std::vector<float> avgP(nBins, 0.0f);
            for (const auto& fr : hpss.percussive)
                for (size_t b = 0; b < nBins; ++b) avgP[b] += fr[b];
            float inv = 1.0f / hpss.percussive.size();
            for (auto& v : avgP) v *= inv;
            for (int band = 0; band < 8; ++band) {
                size_t b0 = band * nBins / 8;
                size_t b1 = (band + 1) * nBins / 8;
                float e = 0.0f;
                for (size_t b = b0; b < b1 && b < nBins; ++b) e += avgP[b];
                result.residual.bandEnergy[band] = e;
            }
        }

        return result;
    }
};

} // namespace sfs
