#pragma once

#include "Core/Types.hpp"
#include "InharmonicityEstimator.hpp"
#include "DecayModel.hpp"
#include "CQT.hpp"
#include "HPSS.hpp"
#include "PartialRefiner.hpp"
#include "UnisonDetuneEstimator.hpp"
#include "UnisonPartialPhasorEstimator.hpp"
#include "PartialEnvelopeEstimator.hpp"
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
        int numStrings = 1;
        std::array<float, 3> stringDetuneCents{0.0f, 0.0f, 0.0f};
        bool stringDetuningMeasured = false;
        std::vector<Partial> partials;
        std::vector<UnisonPartialPhasors> unisonPartials;
        std::vector<PartialAmplitudeEnvelope> partialEnvelopes;
        std::vector<ModalResonatorParams> bodyModes;
        MultiStageDecay decay;
        NoiseStatistics residual;
        float onsetDelayMs = 0.0f; // Time to first 10%-of-peak envelope crossing.
        float attackTime = 0.005f; // Measured interval from 10% to 90% of peak.
        float releaseTime = 0.1f;
        float rmsLevel = 0.0f;
        float spectralCentroidHz = 0.0f;
        float stereoPan = 0.0f;
        float stereoWidth = 0.0f;
        float interChannelDelayMs = 0.0f;
        float channelCorrelation = 0.0f;
        bool stereoMeasured = false;
        std::array<float, 8> bandDecayRates{};
        std::array<float, 16> spectralBandEnergy{};
        float percussiveEnergy = 0.0f;
        float harmonicEnergy = 0.0f;
    };

    static AnalysisResult analyze(const float* samples, size_t numSamples,
                                  float sampleRate, float expectedF0,
                                  const float* leftSamples = nullptr,
                                  const float* rightSamples = nullptr) {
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
        double totalSquare = 0.0;
        for (size_t i = 0; i < numSamples; ++i)
            totalSquare += static_cast<double>(samples[i]) * samples[i];
        result.rmsLevel = static_cast<float>(
            std::sqrt(totalSquare / static_cast<double>(numSamples)));

        size_t onsetIdx = 0;
        size_t attackIdx = 0;
        size_t releaseIdx = 0;
        bool foundOnset = false;
        bool foundAttack = false;
        for (size_t i = 0; i < envelope.size(); ++i) {
            if (!foundOnset && envelope[i] >= peak * 0.10f) {
                onsetIdx = i;
                foundOnset = true;
            }
            if (!foundAttack && envelope[i] >= peak * 0.90f) {
                attackIdx = i;
                foundAttack = true;
            }
            if (envelope[i] >= peak * 0.10f)
                releaseIdx = i;
        }
        const float coarseOnsetDelayMs = 1000.0f *
            static_cast<float>(onsetIdx * hop) / sampleRate;
        // onsetIdx is the first 10%-of-peak frame; attackIdx is the
        // first 90%-of-peak frame. Preserve the two intervals independently
        // for sample-start latency and the envelope's 10%-to-90% rise.
        result.onsetDelayMs = estimateOnsetDelayMs_(
            samples, numSamples, sampleRate, peak, coarseOnsetDelayMs);
        result.attackTime = clamp(
            static_cast<float>((attackIdx > onsetIdx ? attackIdx - onsetIdx : 0) * hop) /
                sampleRate,
            0.001f, 0.25f);
        const float activeDuration = static_cast<float>(
            (releaseIdx >= onsetIdx ? releaseIdx - onsetIdx : 0) * hop) / sampleRate;
        result.releaseTime = clamp(std::max(0.02f, activeDuration * 0.15f),
                                   0.02f, 3.0f);

        // The voice clock starts at the measured acoustic onset and its
        // independent attack ramp reaches 90% at attackTime. Fit broadband
        // decay only after that rise, then offset its stages by attackTime.
        // This excludes leading file silence and avoids applying decay while
        // the measured attack envelope is still rising.
        const size_t decayStartIndex = std::min(
            foundAttack ? attackIdx : onsetIdx, envelope.size() - 1);
        const std::vector<float> decayEnvelope(
            envelope.begin() + decayStartIndex,
            envelope.end());
        result.decay = DecayFitter::fit(
            decayEnvelope, sampleRate / static_cast<float>(hop),
            3, result.attackTime);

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

        // Record a stable 16-band response curve and 8-band decay estimates
        // before HPSS changes the spectral balance. Bands are logarithmic and
        // remain comparable across notes and sample rates.
        const auto& frequencies = cqt.frequencies();
        constexpr float kBandMinHz = 30.0f;
        constexpr float kBandMaxHz = 18000.0f;
        const float logBandRange = std::log(kBandMaxHz / kBandMinHz);
        std::vector<std::array<double, 8>> frameBandEnergy(spectrogram.size());
        double centroidNumerator = 0.0;
        double centroidDenominator = 0.0;
        for (size_t frame = 0; frame < spectrogram.size(); ++frame) {
            for (size_t bin = 0; bin < std::min(
                     spectrogram[frame].size(), frequencies.size()); ++bin) {
                const float hz = frequencies[bin];
                const double magnitude = spectrogram[frame][bin];
                if (!std::isfinite(magnitude) || magnitude <= 0.0)
                    continue;
                const double energy = magnitude * magnitude;
                centroidNumerator += hz * magnitude;
                centroidDenominator += magnitude;
                if (hz < kBandMinHz || hz > kBandMaxHz)
                    continue;
                const float normalized = std::log(hz / kBandMinHz) / logBandRange;
                const size_t band8 = std::min<size_t>(
                    7, static_cast<size_t>(std::max(0.0f, normalized) * 8.0f));
                const size_t band16 = std::min<size_t>(
                    15, static_cast<size_t>(std::max(0.0f, normalized) * 16.0f));
                frameBandEnergy[frame][band8] += energy;
                result.spectralBandEnergy[band16] += static_cast<float>(energy);
            }
        }
        result.spectralCentroidHz = centroidDenominator > 1.0e-12
            ? static_cast<float>(centroidNumerator / centroidDenominator) : 0.0f;
        const float invSpectralFrames = 1.0f /
            static_cast<float>(std::max<size_t>(1, spectrogram.size()));

        // Identify non-harmonic, persistent spectral peaks as candidate
        // soundboard/cabinet resonances. Peaks that coincide with the key's
        // harmonic series are kept in the partial model rather than duplicated
        // as body modes.
        std::vector<float> averageMagnitude(frequencies.size(), 0.0f);
        std::vector<float> earlyMagnitude(frequencies.size(), 0.0f);
        std::vector<float> lateMagnitude(frequencies.size(), 0.0f);
        const size_t earlyFrames = std::max<size_t>(
            1, spectrogram.size() / 4);
        const size_t lateStart = std::min(
            spectrogram.size() - 1, spectrogram.size() * 3 / 4);
        for (size_t frame = 0; frame < spectrogram.size(); ++frame) {
            for (size_t bin = 0; bin < std::min(
                     frequencies.size(), spectrogram[frame].size()); ++bin) {
                const float magnitude = spectrogram[frame][bin];
                averageMagnitude[bin] += magnitude * invSpectralFrames;
                if (frame < earlyFrames)
                    earlyMagnitude[bin] += magnitude /
                        static_cast<float>(earlyFrames);
                if (frame >= lateStart)
                    lateMagnitude[bin] += magnitude /
                        static_cast<float>(spectrogram.size() - lateStart);
            }
        }
        const float maximumMagnitude = averageMagnitude.empty() ? 0.0f :
            *std::max_element(averageMagnitude.begin(), averageMagnitude.end());
        struct ResonanceCandidate {
            ModalResonatorParams mode;
            float strength = 0.0f;
        };
        std::vector<ResonanceCandidate> resonanceCandidates;
        const float upperResonanceHz = std::min(5000.0f, sampleRate * 0.35f);
        if (maximumMagnitude > 1.0e-7f && frequencies.size() > 4) {
            for (size_t bin = 2; bin + 2 < frequencies.size(); ++bin) {
                const float frequency = frequencies[bin];
                const float magnitude = averageMagnitude[bin];
                if (frequency < 50.0f || frequency > upperResonanceHz ||
                    magnitude < maximumMagnitude * 0.05f ||
                    magnitude <= averageMagnitude[bin - 1] ||
                    magnitude <= averageMagnitude[bin + 1])
                    continue;

                // Do not classify peaks against integer harmonics here.
                // Piano strings follow the stiff-string series and can be
                // more than 85 cents above an integer harmonic at high order.
                // The final string-vs-body decision is made after B is fitted.
                const float bandwidth = std::max(
                    1.0f, frequencies[bin + 1] - frequencies[bin - 1]);
                const float q = clamp(frequency / bandwidth, 1.0f, 30.0f);
                const float early = std::max(earlyMagnitude[bin], 1.0e-8f);
                const float late = std::max(lateMagnitude[bin], 1.0e-8f);
                const float tailSeconds = static_cast<float>(
                    std::max<size_t>(1, spectrogram.size() - lateStart) *
                    std::max<size_t>(1, cqt.frameHop())) / sampleRate;
                // A mode is only retained when the late recording segment is
                // measurably quieter than the early segment. An invalid or
                // rising tail used to be clamped to zero and then converted
                // into a 20-second pure-tone resonator in ModalBank.
                if (tailSeconds <= 1.0e-5f || late >= early * 0.97f ||
                    early < maximumMagnitude * 0.015f)
                    continue;
                const float decayRate =
                    -std::log(late / early) / tailSeconds;
                if (!std::isfinite(decayRate) ||
                    decayRate < 0.35f || decayRate > 45.0f)
                    continue;

                ResonanceCandidate candidate;
                candidate.mode.frequency = frequency;
                candidate.mode.gain = clamp(
                    magnitude / maximumMagnitude * 0.30f, 0.0f, 0.20f);
                candidate.mode.q = q;
                candidate.mode.decay = decayRate;
                candidate.strength = magnitude / maximumMagnitude;
                resonanceCandidates.push_back(candidate);
            }
        }
        for (float& energy : result.spectralBandEnergy)
            energy *= invSpectralFrames;

        const size_t frameHop = std::max<size_t>(1, cqt.frameHop());
        if (spectrogram.size() >= 4) {
            const size_t firstFrameEnd = std::clamp(
                spectrogram.size() / 5, size_t{1}, spectrogram.size() - 2);
            const size_t lastFrameStart = std::clamp(
                spectrogram.size() * 3 / 4, firstFrameEnd + 1,
                spectrogram.size() - 1);
            const double decayIntervalSeconds =
                static_cast<double>(lastFrameStart - firstFrameEnd) *
                frameHop / sampleRate;
            if (decayIntervalSeconds > 1.0e-5) {
                for (size_t band = 0; band < 8; ++band) {
                    double earlyEnergy = 0.0;
                    double lateEnergy = 0.0;
                    for (size_t frame = 0; frame < firstFrameEnd; ++frame)
                        earlyEnergy += frameBandEnergy[frame][band];
                    for (size_t frame = lastFrameStart;
                         frame < frameBandEnergy.size(); ++frame)
                        lateEnergy += frameBandEnergy[frame][band];
                    const double earlyRms = std::sqrt(
                        earlyEnergy / firstFrameEnd);
                    const size_t lateFrames =
                        frameBandEnergy.size() - lastFrameStart;
                    const double lateRms = std::sqrt(
                        lateEnergy / std::max<size_t>(1, lateFrames));
                    const double ratio = std::max(1.0e-8, lateRms) /
                                         std::max(1.0e-8, earlyRms);
                    result.bandDecayRates[band] = clamp(
                        static_cast<float>(-std::log(ratio) /
                                           decayIntervalSeconds),
                        0.0f, 120.0f);
                }
            }
        }

        if (leftSamples && rightSamples)
            measureStereo(leftSamples, rightSamples, numSamples, sampleRate,
                          result);

        // 3. HPSS
        auto hpss = HPSS::separate(spectrogram, 17, 17);

        float hEnergy = 0.0f, pEnergy = 0.0f;
        for (const auto& fr : hpss.harmonic)
            for (float v : fr) hEnergy += v * v;
        for (const auto& fr : hpss.percussive)
            for (float v : fr) pEnergy += v * v;
        result.harmonicEnergy = hEnergy;
        result.percussiveEnergy = pEnergy;

        // 4. Peak picking on harmonic spectrogram
        auto tracked = PartialTracker::track(hpss.harmonic, cqt.frequencies(), expectedF0, sampleRate);

        std::vector<std::pair<float, float>> rawPeaks;
        for (const auto& t : tracked)
            rawPeaks.emplace_back(t.frequency, t.amplitude);

        // Estimate a coarse source fundamental from the complete harmonic
        // peak set before applying the per-partial deviation gate. A sample
        // can legitimately be more than 50 cents away from its SFZ key center;
        // using the MIDI key center here used to discard its fundamental and
        // low harmonics before the robust inharmonicity fit could correct them.
        // The coarse estimate is accepted only with multiple supporting peaks,
        // adequate robust-fit confidence, a physically bounded piano B, and a
        // bounded tuning range. Otherwise keep the declared MIDI reference.
        const auto coarsePitch = InharmonicityEstimator::estimate(
            rawPeaks, expectedF0);
        float partialReferenceF0 = expectedF0;
        if (coarsePitch.numPartialsUsed >= 3 &&
            coarsePitch.confidence >= 0.45f &&
            std::isfinite(coarsePitch.f0) &&
            coarsePitch.f0 >= expectedF0 * 0.90f &&
            coarsePitch.f0 <= expectedF0 * 1.10f &&
            std::isfinite(coarsePitch.B) &&
            coarsePitch.B >= 0.0f && coarsePitch.B <= 0.02f) {
            partialReferenceF0 = coarsePitch.f0;
        }

        // 5. Refine partials against the measured source pitch rather than
        // rejecting valid low harmonics merely because the SFZ key-center
        // annotation is not equal to the sample's physical tuning.
        auto refined = PartialRefiner::refine(
            rawPeaks, partialReferenceF0, sampleRate, 40);
        PartialRefiner::refineFrequenciesFromWaveform(
            refined, samples, numSamples, sampleRate,
            result.onsetDelayMs, result.attackTime);

        // Measure damping independently for each partial using its CQT ridge.
        // This replaces the old harmonic-index-only decay heuristic.
        const size_t partialFrameHop = std::max<size_t>(1, cqt.frameHop());
        const float framesPerSecond =
            sampleRate / static_cast<float>(partialFrameHop);
        const size_t requestedDecayStart = static_cast<size_t>(std::llround(
            (result.onsetDelayMs * 0.001f + result.attackTime) *
            framesPerSecond));
        // Estimate string damping from the harmonic-separated ridge, not the
        // original mixture. Percussive attacks and mechanical clicks can share
        // a CQT bin with a string partial; measuring the raw spectrogram lets
        // those short bursts bias the fitted decay toward an artificially long
        // sustain. Fall back only if HPSS could not produce a frame-aligned
        // harmonic matrix.
        const auto& decaySpectrogram =
            hpss.harmonic.size() == spectrogram.size()
                ? hpss.harmonic : spectrogram;
        const size_t decayStart = decaySpectrogram.size() > 8
            ? std::min(requestedDecayStart, decaySpectrogram.size() / 3) : 0;
        for (auto& partial : refined) {
            const auto binIt = std::lower_bound(
                frequencies.begin(), frequencies.end(), partial.frequency);
            size_t centerBin = static_cast<size_t>(
                std::distance(frequencies.begin(), binIt));
            if (centerBin >= frequencies.size())
                centerBin = frequencies.size() - 1;
            if (centerBin > 0 &&
                std::abs(frequencies[centerBin - 1] - partial.frequency) <
                std::abs(frequencies[centerBin] - partial.frequency))
                --centerBin;

            std::vector<float> partialEnvelope;
            partialEnvelope.reserve(decaySpectrogram.size() - decayStart);
            for (size_t frame = decayStart;
                 frame < decaySpectrogram.size(); ++frame) {
                const auto& magnitudes = decaySpectrogram[frame];
                const size_t firstBin = centerBin > 0 ? centerBin - 1 : centerBin;
                const size_t lastBin = std::min(
                    centerBin + 1, magnitudes.size() - 1);
                double localEnergy = 0.0;
                size_t localCount = 0;
                for (size_t bin = firstBin; bin <= lastBin; ++bin) {
                    const double magnitude = magnitudes[bin];
                    if (std::isfinite(magnitude) && magnitude > 0.0) {
                        localEnergy += magnitude * magnitude;
                        ++localCount;
                    }
                }
                partialEnvelope.push_back(localCount > 0
                    ? static_cast<float>(std::sqrt(localEnergy / localCount))
                    : 0.0f);
            }
            partial.decayRate = DecayFitter::estimateRate(
                partialEnvelope, 0, partialEnvelope.size(),
                framesPerSecond);
        }

        // Fit measured partials jointly to estimate the actual tuning and
        // stiff-string inharmonicity coefficient.
        std::vector<std::pair<float, float>> peaksForInh;
        std::vector<std::pair<float, float>> lowerStringPeaks;
        for (const auto& partial : refined) {
            peaksForInh.emplace_back(partial.frequency, partial.amplitude);
            // A strong non-harmonic body peak can lie within +/-10% of a
            // high integer harmonic and pull the joint fit toward B=0.
            // Fit the low string modes separately first; they provide a
            // cleaner tuning anchor before high partials/body modes are used.
            const float expectedRatio = partial.frequency / partialReferenceF0;
            if (std::isfinite(expectedRatio) &&
                expectedRatio >= 0.70f && expectedRatio <= 5.5f)
                lowerStringPeaks.emplace_back(
                    partial.frequency, partial.amplitude);
        }

        auto inh = InharmonicityEstimator::estimate(
            peaksForInh, partialReferenceF0);
        const auto lowerStringFit = InharmonicityEstimator::estimate(
            lowerStringPeaks, partialReferenceF0);
        if (lowerStringFit.numPartialsUsed >= 3 &&
            lowerStringFit.confidence >= 0.45f &&
            std::isfinite(lowerStringFit.B) &&
            lowerStringFit.B >= 0.0f && lowerStringFit.B <= 0.02f) {
            inh = lowerStringFit;
        }
        result.inharmonicityB = inh.B;
        const float measuredF0 = std::isfinite(inh.f0) && inh.f0 > 0.0f
            ? inh.f0 : expectedF0;
        result.fundamentalHz = measuredF0;

        // Convert using the fitted fundamental and estimate phase at the exact
        // render frequency after the inharmonic model has been applied.
        result.partials = PartialRefiner::toEnginePartials(
            refined, measuredF0, inh.B);
        PartialRefiner::estimateEnginePhases(
            result.partials, samples, numSamples, sampleRate,
            measuredF0, result.onsetDelayMs);

        // Filter independent body resonances against the fitted stiff-string
        // series, not integer harmonics. For a piano partial
        // f(n)=n*f0*sqrt(1+B*n^2), upper modes can be shifted by more than
        // 85 cents from n*f0. Those real string peaks previously became
        // separately excited pure-tone body modes and sounded like whistles.
        const auto matchesStiffStringPartial = [&](float candidateHz) {
            if (!std::isfinite(candidateHz) || candidateHz <= 0.0f ||
                !std::isfinite(measuredF0) || measuredF0 <= 0.0f)
                return false;

            const auto matchesAtB = [&](float b) {
                for (int harmonic = 1; harmonic <= 64; ++harmonic) {
                    const float expected = inharmonicPartialFreq(
                        measuredF0, b, harmonic);
                    if (!std::isfinite(expected) || expected <= 0.0f)
                        continue;
                    const float cents = 1200.0f * std::log2(
                        candidateHz / expected);
                    if (std::abs(cents) <= 68.0f)
                        return true;
                    if (expected > candidateHz * 1.10f)
                        break;
                }
                return false;
            };

            if (std::isfinite(inh.B) && inh.confidence >= 0.35f)
                return matchesAtB(std::clamp(inh.B, 0.0f, 0.02f));

            // If B cannot be fitted reliably (short/quiet note), be
            // conservative: do not excite a narrow body mode if it could
            // plausibly be a piano string partial over the bounded B range.
            // This deliberately prefers omitting an uncertain body resonance
            // over creating a long-lived electronic whistle.
            constexpr float kMaximumFallbackInharmonicity = 0.02f;
            constexpr float kFallbackBStep = 0.00025f;
            for (float b = 0.0f; b <=
                 kMaximumFallbackInharmonicity + 0.5f * kFallbackBStep;
                 b += kFallbackBStep) {
                if (matchesAtB(b))
                    return true;
            }
            return false;
        };

        std::vector<ResonanceCandidate> bodyOnlyCandidates;
        bodyOnlyCandidates.reserve(resonanceCandidates.size());
        for (const auto& candidate : resonanceCandidates) {
            if (!matchesStiffStringPartial(candidate.mode.frequency))
                bodyOnlyCandidates.push_back(candidate);
        }
        std::sort(bodyOnlyCandidates.begin(), bodyOnlyCandidates.end(),
            [](const auto& left, const auto& right) {
                return left.strength > right.strength;
            });
        constexpr size_t kMaximumMeasuredBodyModes = 6;
        if (bodyOnlyCandidates.size() > kMaximumMeasuredBodyModes)
            bodyOnlyCandidates.resize(kMaximumMeasuredBodyModes);
        result.bodyModes.reserve(bodyOnlyCandidates.size());
        for (const auto& candidate : bodyOnlyCandidates)
            result.bodyModes.push_back(candidate.mode);

        // String count is a physical piano register estimate; independent
        // string detuning is enabled only when the source waveform resolves
        // every string in a sustained upper partial. Otherwise retain the
        // already-measured composite partial and do not fabricate unison lanes.
        const int estimatedMidi = static_cast<int>(std::lround(
            69.0f + 12.0f * std::log2(expectedF0 / 440.0f)));
        result.numStrings = estimatedMidi < 30 ? 1
            : (estimatedMidi < 50 ? 2 : 3);
        if (result.numStrings > 1) {
            // Require the same split-string tuning to be visible in two
            // independent upper partials. A lone close peak can be a body
            // resonance or transient sideband rather than a piano string.
            std::array<const PartialRefiner::RefinedPartial*, 2> probes{};
            std::array<float, 2> probeScores{};
            for (const auto& partial : refined) {
                const float ratio = partial.frequency / measuredF0;
                if (!std::isfinite(ratio) || ratio < 2.5f || ratio > 8.5f ||
                    partial.frequency >= sampleRate * 0.35f ||
                    !std::isfinite(partial.amplitude) ||
                    !std::isfinite(partial.confidence))
                    continue;
                const float score = partial.amplitude *
                    clamp(partial.confidence, 0.0f, 1.0f);
                if (score <= 0.0f)
                    continue;

                const bool distinctFromFirst = !probes[0] ||
                    std::abs(partial.frequency - probes[0]->frequency) >
                        measuredF0 * 0.35f;
                if (distinctFromFirst && score > probeScores[0]) {
                    probes[1] = probes[0];
                    probeScores[1] = probeScores[0];
                    probes[0] = &partial;
                    probeScores[0] = score;
                } else if (distinctFromFirst && score > probeScores[1]) {
                    probes[1] = &partial;
                    probeScores[1] = score;
                } else if (!distinctFromFirst && score > probeScores[0]) {
                    probes[0] = &partial;
                    probeScores[0] = score;
                }
            }

            if (probes[0] && probes[1]) {
                const auto firstUnison = UnisonDetuneEstimator::estimate(
                    samples, numSamples, sampleRate, probes[0]->frequency,
                    result.numStrings, result.onsetDelayMs, result.attackTime);
                const auto secondUnison = UnisonDetuneEstimator::estimate(
                    samples, numSamples, sampleRate, probes[1]->frequency,
                    result.numStrings, result.onsetDelayMs, result.attackTime);
                if (firstUnison.measured && secondUnison.measured) {
                    float maximumOffsetMismatch = 0.0f;
                    std::array<float, 3> averagedOffsets{};
                    for (size_t stringIndex = 0;
                         stringIndex < averagedOffsets.size(); ++stringIndex) {
                        maximumOffsetMismatch = std::max(
                            maximumOffsetMismatch,
                            std::abs(firstUnison.detuneCents[stringIndex] -
                                     secondUnison.detuneCents[stringIndex]));
                        averagedOffsets[stringIndex] = 0.5f *
                            (firstUnison.detuneCents[stringIndex] +
                             secondUnison.detuneCents[stringIndex]);
                    }
                    if (maximumOffsetMismatch <= 1.0f) {
                        result.stringDetuneCents = averagedOffsets;
                        result.stringDetuningMeasured = true;
                    }
                }
            }
        }

        // Estimate each string's complex contribution at every usable partial.
        // Only retain a complete, well-conditioned fit; otherwise the renderer
        // keeps the original measured composite partial unchanged.
        if (result.stringDetuningMeasured && result.numStrings >= 2) {
            std::vector<UnisonPartialPhasors> perPartial(result.partials.size());
            std::vector<size_t> candidateIndices;
            candidateIndices.reserve(result.partials.size());
            for (size_t partialIndex = 0;
                 partialIndex < result.partials.size(); ++partialIndex) {
                const auto& partial = result.partials[partialIndex];
                if (std::isfinite(partial.frequencyRatio) &&
                    partial.frequencyRatio >= 0.5f &&
                    partial.frequencyRatio <= 48.0f &&
                    std::isfinite(partial.amplitude) &&
                    partial.amplitude > 0.0f &&
                    std::isfinite(partial.confidence) &&
                    partial.confidence >= 0.10f)
                    candidateIndices.push_back(partialIndex);
            }
            // The split search is the expensive part of measurement. Spend
            // it on the strongest, best-supported partials first, with a
            // hard cap per note so large SFZ banks remain tractable.
            std::sort(candidateIndices.begin(), candidateIndices.end(),
                [&](size_t left, size_t right) {
                    const auto& a = result.partials[left];
                    const auto& b = result.partials[right];
                    return a.amplitude * a.confidence >
                           b.amplitude * b.confidence;
                });
            constexpr size_t kMaximumPhasorFitsPerNote = 12;
            if (candidateIndices.size() > kMaximumPhasorFitsPerNote)
                candidateIndices.resize(kMaximumPhasorFitsPerNote);

            bool anyMeasuredPhasor = false;
            for (const size_t partialIndex : candidateIndices) {
                const auto& partial = result.partials[partialIndex];

                const float partialFrequency =
                    measuredF0 * partial.frequencyRatio;
                // Re-estimate the local split around this exact partial. The
                // global key split is a consensus from two probe harmonics;
                // local fitting avoids imposing their small center-frequency
                // bias on a differently weighted partial.
                const auto localDetuning = UnisonDetuneEstimator::estimate(
                    samples, numSamples, sampleRate, partialFrequency,
                    result.numStrings, result.onsetDelayMs, result.attackTime);
                if (!localDetuning.measured)
                    continue;
                float detuningMismatch = 0.0f;
                for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex) {
                    detuningMismatch = std::max(
                        detuningMismatch,
                        std::abs(localDetuning.detuneCents[stringIndex] -
                                 result.stringDetuneCents[stringIndex]));
                }
                if (detuningMismatch > 1.5f)
                    continue;

                const auto fit = UnisonPartialPhasorEstimator::estimate(
                    samples, numSamples, sampleRate, partialFrequency,
                    result.numStrings, localDetuning.detuneCents,
                    result.onsetDelayMs, result.attackTime,
                    partial.decayRate);
                if (!fit.measured)
                    continue;

                auto& stored = perPartial[partialIndex];
                stored.frequencyRatios = fit.frequencyRatios;
                stored.amplitudeWeights = fit.amplitudeWeights;
                stored.phaseRadians = fit.phaseRadians;
                stored.confidence = fit.confidence;
                stored.stringCount = static_cast<uint8_t>(fit.stringCount);
                stored.measured = true;
                anyMeasuredPhasor = true;
            }
            if (anyMeasuredPhasor)
                result.unisonPartials = std::move(perPartial);
        }

        // Store only the residual shape not already explained by the
        // measured 10%-to-90% attack, broadband decay curve, and each
        // partial's exponential resonator damping.
        result.partialEnvelopes = PartialEnvelopeEstimator::estimate(
            samples, numSamples, sampleRate, measuredF0,
            result.onsetDelayMs, result.attackTime,
            result.decay, result.partials);
        // The aggregate Partial represents a sum of the individual strings.
        // Measuring its beating as a common gain curve and then applying that
        // curve to every separately rendered string would double-modulate
        // unison beating. Wait for independent per-string envelope fits.
        for (size_t partialIndex = 0;
             partialIndex < result.unisonPartials.size() &&
             partialIndex < result.partialEnvelopes.size(); ++partialIndex) {
            if (result.unisonPartials[partialIndex].measured)
                result.partialEnvelopes[partialIndex] =
                    PartialAmplitudeEnvelope{};
        }

        const float separationRatio = hEnergy + pEnergy > 1.0e-8f
            ? hEnergy / (hEnergy + pEnergy) : 0.5f;
        const float partialSupport = clamp(
            static_cast<float>(result.partials.size()) / 16.0f,
            0.0f, 1.0f);
        float measuredPartialConfidence = 0.0f;
        for (const auto& partial : refined)
            measuredPartialConfidence += clamp(partial.confidence, 0.0f, 1.0f);
        if (!refined.empty())
            measuredPartialConfidence /= static_cast<float>(refined.size());
        result.confidence = clamp(
            0.45f * inh.confidence +
            0.30f * partialSupport +
            0.15f * measuredPartialConfidence +
            0.10f * separationRatio,
            0.0f, 0.99f);

        // Residual from the HPSS percussive component is a measured transient,
        // not a sustained noise bed. Do not force a non-zero floor when the
        // analyzed note contains no measurable percussive energy.
        const float totalSeparatedEnergy = hEnergy + pEnergy;
        const float percussiveRatio = totalSeparatedEnergy > 1.0e-12f
            ? pEnergy / totalSeparatedEnergy : 0.0f;
        result.residual.energy = std::isfinite(percussiveRatio)
            ? clamp(percussiveRatio * 0.45f, 0.0f, 0.35f) : 0.0f;
        result.residual.spectralTilt = -3.0f - 2.5f * separationRatio;
        result.residual.attackMs = clamp(
            result.attackTime * 1000.0f, 0.1f, 100.0f);
        result.residual.decayRate = 20.0f;

        if (!hpss.percussive.empty()) {
            const size_t nBins = hpss.percussive[0].size();
            std::vector<float> avgP(nBins, 0.0f);
            std::vector<double> percussiveFrameEnergy(
                hpss.percussive.size(), 0.0);
            size_t peakFrame = 0;
            double peakFrameEnergy = 0.0;
            for (size_t frame = 0; frame < hpss.percussive.size(); ++frame) {
                const auto& values = hpss.percussive[frame];
                for (size_t bin = 0; bin < std::min(nBins, values.size()); ++bin) {
                    const float value = values[bin];
                    if (!std::isfinite(value))
                        continue;
                    avgP[bin] += value;
                    percussiveFrameEnergy[frame] +=
                        static_cast<double>(value) * value;
                }
                if (percussiveFrameEnergy[frame] > peakFrameEnergy) {
                    peakFrameEnergy = percussiveFrameEnergy[frame];
                    peakFrame = frame;
                }
            }
            const float inverseFrames =
                1.0f / static_cast<float>(hpss.percussive.size());
            for (float& value : avgP)
                value *= inverseFrames;

            // Find the transient's 10%-to-peak rise interval, then fit the
            // falling log-amplitude envelope. A non-decaying/ambiguous tail
            // uses a conservative transient fallback instead of sustaining
            // uncorrelated noise throughout the note.
            if (peakFrameEnergy > 1.0e-18) {
                const double onsetThreshold = peakFrameEnergy * 0.01; // 10% in amplitude (energy ratio 1%)
                size_t onsetFrame = peakFrame;
                for (size_t frame = 0; frame <= peakFrame; ++frame) {
                    if (percussiveFrameEnergy[frame] >= onsetThreshold) {
                        onsetFrame = frame;
                        break;
                    }
                }
                const double frameInterval =
                    static_cast<double>(std::max<size_t>(1, cqt.frameHop())) /
                    sampleRate;
                const double measuredAttack = static_cast<double>(
                    peakFrame - onsetFrame) * frameInterval;
                if (std::isfinite(measuredAttack) && measuredAttack > 0.0) {
                    result.residual.attackMs = clamp(
                        static_cast<float>(measuredAttack * 1000.0),
                        0.1f, 100.0f);
                }

                double sumTime = 0.0;
                double sumLogAmplitude = 0.0;
                double sumTimeSquared = 0.0;
                double sumTimeLogAmplitude = 0.0;
                size_t fitCount = 0;
                for (size_t frame = peakFrame + 1;
                     frame < percussiveFrameEnergy.size(); ++frame) {
                    const double energy = percussiveFrameEnergy[frame];
                    if (!std::isfinite(energy) ||
                        energy < peakFrameEnergy * 1.0e-4)
                        continue;
                    const double time =
                        static_cast<double>(frame - peakFrame) * frameInterval;
                    const double logAmplitude =
                        0.5 * std::log(energy / peakFrameEnergy);
                    sumTime += time;
                    sumLogAmplitude += logAmplitude;
                    sumTimeSquared += time * time;
                    sumTimeLogAmplitude += time * logAmplitude;
                    ++fitCount;
                }
                if (fitCount >= 3) {
                    const double count = static_cast<double>(fitCount);
                    const double denominator =
                        count * sumTimeSquared - sumTime * sumTime;
                    if (denominator > 1.0e-12) {
                        const double slope =
                            (count * sumTimeLogAmplitude -
                             sumTime * sumLogAmplitude) / denominator;
                        if (std::isfinite(slope) && slope < -0.1) {
                            result.residual.decayRate = clamp(
                                static_cast<float>(-slope), 5.0f, 120.0f);
                        }
                    }
                }
            }

            for (size_t band = 0; band < 8; ++band) {
                const size_t b0 = band * nBins / 8;
                const size_t b1 = (band + 1) * nBins / 8;
                float energy = 0.0f;
                for (size_t bin = b0; bin < b1 && bin < nBins; ++bin)
                    energy += avgP[bin];
                result.residual.bandEnergy[band] = energy;
            }
        }

        return result;
    }

    // Classify mechanical recordings independently of the pitched-note CQT
    // path; event files need not contain a stable fundamental.
    static AcousticEventProfile analyzeEvent(const float* samples,
                                              size_t numSamples,
                                              float sampleRate) {
        AcousticEventProfile event;
        if (!samples || numSamples < 128 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            sampleRate > 384000.0f)
            return event;

        double squareSum = 0.0;
        float peak = 0.0f;
        for (size_t i = 0; i < numSamples; ++i) {
            if (!std::isfinite(samples[i]))
                return event;
            const float magnitude = std::abs(samples[i]);
            peak = std::max(peak, magnitude);
            squareSum += static_cast<double>(samples[i]) * samples[i];
        }
        if (peak < 1.0e-8f)
            return event;
        event.peakLevel = peak;
        event.rmsLevel = static_cast<float>(
            std::sqrt(squareSum / static_cast<double>(numSamples)));

        constexpr size_t envelopeHop = 128;
        std::vector<float> envelope;
        envelope.reserve(numSamples / envelopeHop + 1);
        for (size_t start = 0; start + envelopeHop <= numSamples;
             start += envelopeHop) {
            double blockEnergy = 0.0;
            for (size_t i = 0; i < envelopeHop; ++i)
                blockEnergy += static_cast<double>(samples[start + i]) *
                               samples[start + i];
            envelope.push_back(static_cast<float>(
                std::sqrt(blockEnergy / envelopeHop)));
        }
        size_t firstActive = 0;
        size_t lastActive = 0;
        bool active = false;
        for (size_t i = 0; i < envelope.size(); ++i) {
            if (envelope[i] >= peak * 0.08f) {
                if (!active) firstActive = i;
                lastActive = i;
                active = true;
            }
        }
        if (!active)
            return event;
        event.onsetDelayMs = 1000.0f * firstActive * envelopeHop / sampleRate;
        event.durationMs = 1000.0f *
            (lastActive - firstActive + 1) * envelopeHop / sampleRate;
        const size_t decayStart = std::min(lastActive, firstActive + 1);
        const size_t decayFrames = lastActive > decayStart
            ? lastActive - decayStart + 1 : 0;
        if (decayFrames > 2) {
            const float startLevel = std::max(envelope[decayStart], 1.0e-8f);
            const float endLevel = std::max(envelope[lastActive], 1.0e-8f);
            const float duration = static_cast<float>(
                (lastActive - decayStart) * envelopeHop) / sampleRate;
            if (duration > 1.0e-5f)
                event.decayRate = clamp(
                    -std::log(endLevel / startLevel) / duration, 0.0f, 120.0f);
        }
        event.transientness = clamp(
            event.peakLevel / std::max(event.rmsLevel, 1.0e-8f) / 12.0f,
            0.0f, 1.0f);

        CQT cqt;
        CQT::Params params;
        params.minFreq = 120.0f;
        params.maxFreq = std::min(18000.0f, sampleRate * 0.45f);
        params.binsPerOctave = 12;
        params.sampleRate = sampleRate;
        cqt.prepare(params);
        const auto spectrum = cqt.process(samples, numSamples);
        const auto& frequencies = cqt.frequencies();
        constexpr float minHz = 120.0f;
        const float maxHz = std::min(18000.0f, sampleRate * 0.45f);
        const float logRange = std::log(maxHz / minHz);
        double centroidSum = 0.0;
        double magnitudeSum = 0.0;
        std::vector<std::array<double, 8>> frameBandEnergy(spectrum.size());
        for (size_t frameIndex = 0; frameIndex < spectrum.size(); ++frameIndex) {
            const auto& frame = spectrum[frameIndex];
            for (size_t bin = 0; bin < std::min(frame.size(), frequencies.size()); ++bin) {
                const float hz = frequencies[bin];
                const float magnitude = frame[bin];
                if (hz < minHz || hz > maxHz || !std::isfinite(magnitude))
                    continue;
                const float normalized = std::log(hz / minHz) / logRange;
                const size_t band = std::min<size_t>(
                    7, static_cast<size_t>(std::max(0.0f, normalized) * 8.0f));
                const double energy = static_cast<double>(magnitude) * magnitude;
                event.bandEnergy[band] += static_cast<float>(energy);
                frameBandEnergy[frameIndex][band] += energy;
                centroidSum += hz * magnitude;
                magnitudeSum += magnitude;
            }
        }
        if (!spectrum.empty()) {
            const float inverseFrames = 1.0f /
                static_cast<float>(spectrum.size());
            for (float& energy : event.bandEnergy)
                energy *= inverseFrames;
        }
        event.spectralCentroidHz = magnitudeSum > 1.0e-12
            ? static_cast<float>(centroidSum / magnitudeSum) : 0.0f;

        // Event-specific frequency-dependent tails complement the broadband
        // envelope slope above. Short recordings retain valid energy estimates
        // but leave per-band decay unmeasured.
        if (spectrum.size() >= 4) {
            const size_t earlyEnd = std::clamp(
                spectrum.size() / 4, size_t{1}, spectrum.size() - 2);
            const size_t lateStart = std::clamp(
                spectrum.size() * 3 / 4, earlyEnd + 1, spectrum.size() - 1);
            const double interval = static_cast<double>(
                lateStart - earlyEnd) * std::max<size_t>(1, cqt.frameHop()) /
                sampleRate;
            if (interval > 1.0e-5) {
                for (size_t band = 0; band < event.bandDecayRates.size(); ++band) {
                    double earlyEnergy = 0.0;
                    double lateEnergy = 0.0;
                    for (size_t frame = 0; frame < earlyEnd; ++frame)
                        earlyEnergy += frameBandEnergy[frame][band];
                    for (size_t frame = lateStart; frame < spectrum.size(); ++frame)
                        lateEnergy += frameBandEnergy[frame][band];
                    const double earlyRms = std::sqrt(
                        earlyEnergy / std::max<size_t>(1, earlyEnd));
                    const size_t lateFrames = spectrum.size() - lateStart;
                    const double lateRms = std::sqrt(
                        lateEnergy / std::max<size_t>(1, lateFrames));
                    const double ratio = std::max(1.0e-8, lateRms) /
                                         std::max(1.0e-8, earlyRms);
                    event.bandDecayRates[band] = clamp(
                        static_cast<float>(-std::log(ratio) / interval),
                        0.0f, 120.0f);
                }
                event.bandDecayMeasured = true;
            }
        }
        event.measured = true;
        return event;
    }

private:
    // Refine acoustic onset independently of the 256-sample decay-analysis
    // hop. A short trailing RMS window gives sub-millisecond timing while the
    // look-ahead persistence check rejects isolated clicks before a note.
    static float estimateOnsetDelayMs_(
        const float* samples, size_t numSamples, float sampleRate,
        float referencePeak, float coarseFallbackMs) {
        if (!samples || numSamples < 16 ||
            !std::isfinite(sampleRate) || sampleRate <= 0.0f ||
            !std::isfinite(referencePeak) || referencePeak <= 1.0e-8f)
            return coarseFallbackMs;

        const size_t windowSamples = std::clamp<size_t>(
            static_cast<size_t>(std::lround(sampleRate * 0.00025f)),
            4, 64);
        if (numSamples <= windowSamples * 2)
            return coarseFallbackMs;

        std::vector<float> fineEnvelope(numSamples, 0.0f);
        double rollingEnergy = 0.0;
        for (size_t frame = 0; frame < numSamples; ++frame) {
            const float sample = samples[frame];
            if (!std::isfinite(sample))
                return coarseFallbackMs;
            rollingEnergy += static_cast<double>(sample) * sample;
            if (frame >= windowSamples) {
                const double expired = samples[frame - windowSamples];
                rollingEnergy -= expired * expired;
            }
            fineEnvelope[frame] = static_cast<float>(std::sqrt(
                std::max(0.0, rollingEnergy) /
                static_cast<double>(windowSamples)));
        }

        const float threshold = std::max(referencePeak * 0.10f, 1.0e-8f);
        // An isolated click can cross the threshold, but it cannot remain
        // above threshold after one complete rolling window has elapsed.
        for (size_t frame = 0;
             frame + windowSamples < numSamples; ++frame) {
            if (fineEnvelope[frame] < threshold ||
                fineEnvelope[frame + windowSamples] < threshold)
                continue;

            double refinedFrame = static_cast<double>(frame);
            if (frame > 0) {
                const float previous = fineEnvelope[frame - 1];
                const float current = fineEnvelope[frame];
                if (previous < threshold && current > previous) {
                    const double fraction = clamp(
                        static_cast<double>(threshold - previous) /
                            static_cast<double>(current - previous),
                        0.0, 1.0);
                    refinedFrame = static_cast<double>(frame - 1) + fraction;
                }
            }
            return static_cast<float>(
                1000.0 * refinedFrame / static_cast<double>(sampleRate));
        }
        return coarseFallbackMs;
    }

    static void measureStereo(const float* left, const float* right,
                              size_t numSamples, float sampleRate,
                              AnalysisResult& result) {
        if (!left || !right || numSamples < 64)
            return;
        const size_t count = std::min<size_t>(
            numSamples, static_cast<size_t>(sampleRate * 0.1f));
        double leftEnergy = 0.0;
        double rightEnergy = 0.0;
        double monoEnergy = 0.0;
        double sideEnergy = 0.0;
        double crossEnergy = 0.0;
        for (size_t i = 0; i < count; ++i) {
            if (!std::isfinite(left[i]) || !std::isfinite(right[i]))
                return;
            const double l = left[i];
            const double r = right[i];
            const double mid = 0.5 * (l + r);
            const double side = 0.5 * (l - r);
            leftEnergy += l * l;
            rightEnergy += r * r;
            monoEnergy += mid * mid;
            sideEnergy += side * side;
            crossEnergy += l * r;
        }
        const double leftRms = std::sqrt(leftEnergy / count);
        const double rightRms = std::sqrt(rightEnergy / count);
        const double sum = leftRms + rightRms + 1.0e-12;
        result.stereoPan = clamp(
            static_cast<float>((rightRms - leftRms) / sum), -1.0f, 1.0f);
        result.stereoWidth = clamp(static_cast<float>(
            std::sqrt(sideEnergy / (monoEnergy + 1.0e-12))), 0.0f, 2.0f);
        result.channelCorrelation = clamp(static_cast<float>(
            crossEnergy / std::sqrt(leftEnergy * rightEnergy + 1.0e-12)),
            -1.0f, 1.0f);

        const size_t maxLag = std::min<size_t>(
            256, std::max<size_t>(1, static_cast<size_t>(sampleRate * 0.0025f)));
        double bestCorrelation = -std::numeric_limits<double>::infinity();
        int bestLag = 0;
        for (int lag = -static_cast<int>(maxLag);
             lag <= static_cast<int>(maxLag); ++lag) {
            const size_t begin = lag < 0 ? static_cast<size_t>(-lag) : 0;
            const size_t end = lag > 0
                ? count - std::min(count, static_cast<size_t>(lag)) : count;
            if (end <= begin + 32)
                continue;
            double cross = 0.0;
            double lEnergy = 0.0;
            double rEnergy = 0.0;
            for (size_t i = begin; i < end; i += 2) {
                const size_t j = static_cast<size_t>(
                    static_cast<int64_t>(i) + lag);
                const double l = left[i];
                const double r = right[j];
                cross += l * r;
                lEnergy += l * l;
                rEnergy += r * r;
            }
            const double correlation = cross /
                std::sqrt(lEnergy * rEnergy + 1.0e-12);
            if (correlation > bestCorrelation) {
                bestCorrelation = correlation;
                bestLag = lag;
            }
        }
        result.interChannelDelayMs =
            1000.0f * static_cast<float>(bestLag) / sampleRate;
        result.stereoMeasured = true;
    }
};

} // namespace sfs
