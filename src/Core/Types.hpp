#pragma once

#include <cstdint>
#include <cstddef>
#include <array>
#include <vector>
#include <string>
#include <optional>
#include <cmath>
#include <limits>
#include <algorithm>

namespace sfs {

using Sample = float;
using Sample64 = double;
using FrameIndex = int64_t;
using SampleRate = double;

constexpr SampleRate kDefaultSampleRate = 48000.0;
constexpr size_t kMaxPolyphony = 384;
constexpr size_t kDefaultPolyphony = 128;
constexpr size_t kMaxPartialsPerVoice = 64;
constexpr size_t kMaxModes = 32;
constexpr size_t kNumKeys = 88;
constexpr int kMidiNoteMin = 21;
constexpr int kMidiNoteMax = 108;
constexpr size_t kMaxMicSlots = 4; // Close, Player, Room, Ambient

// Detailed progress snapshot emitted by the sample measurement worker.
// All counters are stage-local; overallProgress remains normalized to 0..1.
struct MeasurementProgressInfo {
    float overallProgress = 0.0f;
    std::string stage;
    std::string detail;
    size_t completed = 0;
    size_t total = 0;
    size_t activeWorkers = 0;
    int keysCompleted = 0;
};

struct VelocityLayer {
    float velocityMin = 0.0f;
    float velocityMax = 1.0f;
    int   roundRobinIndex = 0;
};

struct Partial {
    float frequencyRatio = 1.0f;
    float amplitude      = 0.0f;
    float phase          = 0.0f;
    float decayRate      = 1.0f;
    float bandwidth      = 0.0f;
    float confidence     = 1.0f;
};

// Per-partial envelope residuals at logarithmically spaced times after the
// acoustic onset. Values multiply the existing measured attack, broadband
// decay and exponential partial damping, so this stores only the shape that
// those existing models do not explain.
struct PartialAmplitudeEnvelope {
    static constexpr size_t kKnotCount = 10;
    static constexpr std::array<float, kKnotCount> kTimesSeconds{
        0.02f, 0.04f, 0.08f, 0.16f, 0.32f,
        0.64f, 1.28f, 2.56f, 5.12f, 10.24f
    };

    std::array<float, kKnotCount> residualScale{
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f
    };
    float confidence = 0.0f;
    uint8_t validKnots = 0;
    bool measured = false;

    static void locate(float elapsedSeconds, size_t& lower,
                        float& amount) noexcept {
        lower = 0;
        amount = 0.0f;
        if (!std::isfinite(elapsedSeconds) ||
            elapsedSeconds < kTimesSeconds[0]) {
            // The first measured knot begins at 20 ms. Leave the initial
            // attack untouched rather than applying a future envelope value
            // before the first supported measurement point.
            lower = kKnotCount;
            return;
        }
        const float position = std::log2(
            elapsedSeconds / kTimesSeconds[0]);
        if (!std::isfinite(position) ||
            position >= static_cast<float>(kKnotCount - 1)) {
            lower = kKnotCount - 1;
            return;
        }
        lower = static_cast<size_t>(std::max(0.0f, std::floor(position)));
        amount = std::clamp(
            position - static_cast<float>(lower), 0.0f, 1.0f);
    }

    float evaluateAt(size_t lower, float amount) const noexcept {
        if (!measured || validKnots < 5 || lower >= kKnotCount)
            return 1.0f;
        const size_t count = std::min(
            static_cast<size_t>(validKnots), kKnotCount);
        if (lower >= count - 1)
            return std::clamp(residualScale[count - 1], 0.25f, 4.0f);
        const float a = std::clamp(residualScale[lower], 0.25f, 4.0f);
        const float b = std::clamp(residualScale[lower + 1], 0.25f, 4.0f);
        return a + (b - a) * std::clamp(amount, 0.0f, 1.0f);
    }

    float evaluate(float elapsedSeconds) const noexcept {
        size_t lower = 0;
        float amount = 0.0f;
        locate(elapsedSeconds, lower, amount);
        return evaluateAt(lower, amount);
    }
};

// Per-string complex phasors for one spectral partial. Frequencies are
// multipliers of the parent Partial frequency; squared weights sum to one
// so expanding a normalized partial preserves its total measured energy.
struct UnisonPartialPhasors {
    std::array<float, 3> frequencyRatios{1.0f, 1.0f, 1.0f};
    std::array<float, 3> amplitudeWeights{1.0f, 0.0f, 0.0f};
    std::array<float, 3> phaseRadians{0.0f, 0.0f, 0.0f};
    float confidence = 0.0f;
    uint8_t stringCount = 1;
    bool measured = false;
};

struct DecayStage {
    float timeSeconds = 0.0f;
    float rate        = 1.0f;
};

struct MultiStageDecay {
    std::array<DecayStage, 4> stages{};
    int numStages = 1;

    float evaluate(float t) const noexcept {
        if (numStages <= 0 || !std::isfinite(t) || t <= 0.0f)
            return numStages > 0 ? 1.0f : 0.0f;

        const int count = std::clamp(numStages, 1,
                                     static_cast<int>(stages.size()));
        float amplitude = 1.0f;
        float segmentStart = 0.0f;

        // Each stage's rate is active from its timeSeconds until the next
        // stage begins. The previous implementation integrated the final
        // stage once inside the loop and a second time afterwards, causing
        // the entire late decay slope to be applied twice.
        for (int index = 0; index < count; ++index) {
            const auto& stage = stages[static_cast<size_t>(index)];
            const float start = std::max(
                segmentStart,
                std::isfinite(stage.timeSeconds)
                    ? std::max(0.0f, stage.timeSeconds) : segmentStart);
            const float rate = std::isfinite(stage.rate)
                ? std::max(0.0f, stage.rate) : 0.0f;
            const float nextStart = index + 1 < count
                ? std::max(start, std::isfinite(
                    stages[static_cast<size_t>(index + 1)].timeSeconds)
                    ? stages[static_cast<size_t>(index + 1)].timeSeconds
                    : start)
                : t;
            const float end = std::min(t, nextStart);

            if (end > start)
                amplitude *= std::exp(-rate * (end - start));
            if (t <= nextStart)
                break;
            segmentStart = nextStart;
        }
        return std::clamp(amplitude, 0.0f, 1.0f);
    }
};

struct ModalResonatorParams {
    float frequency = 100.0f;
    float gain      = 0.0f;
    float q         = 10.0f;
    float decay     = 1.0f;
};

struct NoiseStatistics {
    float energy       = 0.0f;
    float spectralTilt = -3.0f;
    float roughness    = 0.0f;
    float attackMs     = 5.0f;
    float decayRate    = 20.0f;  // 1/s for procedural noise burst
    std::array<float, 8> bandEnergy{};
};

struct HammerModel {
    float hardness      = 0.5f;
    float mass          = 0.5f;
    float contactTime   = 0.002f;
    float velocityCurve = 1.0f;
    float hysteresis    = 0.1f;
};

enum class AcousticEventKind : uint8_t {
    KeyPress = 0,
    KeyRelease,
    Hammer,
    Action,
    Damper,
    PedalDown,
    PedalUp,
    Mechanical,
    Count
};
constexpr size_t kNumAcousticEvents =
    static_cast<size_t>(AcousticEventKind::Count);

struct AcousticEventProfile {
    bool measured = false;
    float onsetDelayMs = 0.0f;
    float durationMs = 0.0f;
    float peakLevel = 0.0f;
    float rmsLevel = 0.0f;
    float spectralCentroidHz = 0.0f;
    float decayRate = 0.0f;
    float transientness = 0.0f;
    std::array<float, 8> bandEnergy{};
    std::array<float, 8> bandDecayRates{};
    bool bandDecayMeasured = false;
};

struct MicrophoneProfile {
    std::string name;
    std::string microphoneType;
    std::string position;
    std::string orientation;
    float azimuthDegrees = 0.0f;
    float elevationDegrees = 0.0f;
    bool directionMeasured = false;
    float distanceMeters = -1.0f;
    float relativeDelayMs = 0.0f;
    float stereoPan = 0.0f;
    float stereoWidth = 0.0f;
    float channelCorrelation = 0.0f;
    std::array<float, 16> frequencyResponseDb{};
    bool frequencyResponseMeasured = false;
    bool relativeDelayMeasured = false;
};

struct PedalModel {
    float sustainLevel      = 1.0f;
    float damperReleaseTime = 0.05f;
    float sympatheticGain   = 0.3f;
    float halfPedalCurve    = 0.5f;
};

// One independently measured sample take. Velocity bounds are MIDI values
// (inclusive, 1..127); representativeVelocity is the layer's measured center.
struct VelocityTakeProfile {
    // Zero means no MIDI velocity measurement/hint was available.
    int midiVelocity = 0;
    int midiVelocityMin = 1;
    int midiVelocityMax = 127;
    int roundRobinIndex = 0;
    int groupId = 0;
    std::string takeId;
    std::string samplePath;
    std::string micName;
    int micSlot = 0;
    float micAzimuthDegrees = 0.0f;
    float micElevationDegrees = 0.0f;
    bool micDirectionMeasured = false;
    // velocityRangeKnown records an annotation. Only explicit SFZ ranges
    // contribute directly to the MIDI 1..127 measured coverage map.
    bool velocityRangeKnown = false;
    bool hasExplicitVelocityMapping = false;
    bool hasVelocityHint = false;
    float fundamentalHz = 440.0f;
    float inharmonicityB = 0.0001f;
    float attackDelayMs = 0.0f;
    float attackTime = 0.005f;
    float releaseTime = 0.1f;
    float rmsLevel = 0.0f;
    float spectralCentroidHz = 0.0f;
    float stereoPan = 0.0f;
    float stereoWidth = 0.0f;
    float interChannelDelayMs = 0.0f;
    float channelCorrelation = 0.0f;
    bool stereoMeasured = false;
    float explicitMicDelayMs = 0.0f;
    std::array<float, 8> bandDecayRates{};
    std::array<float, 16> spectralBandEnergy{};
    std::vector<Partial> partials;
    std::vector<UnisonPartialPhasors> unisonPartials;
    std::vector<PartialAmplitudeEnvelope> partialEnvelopes;
    std::vector<ModalResonatorParams> bodyModes;
    MultiStageDecay decay;
    NoiseStatistics residual;
    float confidence = 0.0f;
    bool measured = false;
};

// Measurement-only data is kept outside KeyProfile so copying a key
// into the real-time voice graph never copies per-Take vectors or 127 maps.
struct KeyVelocityTakes {
    std::vector<VelocityTakeProfile> takes;
    // Allocate the 127 lookup buckets only for keys with mapped Takes. This
    // keeps empty per-key/per-mic maps compact on Windows and off the stack.
    std::vector<std::vector<uint16_t>> midiVelocityMap;
    // Allocated only when explicit velocity coverage exists. This keeps the
    // hundreds of empty per-mic/per-key Take stores small on the stack.
    std::vector<uint8_t> midiVelocityMeasured;

    const std::vector<uint16_t>& takesForVelocity(
        int midiVelocity) const noexcept {
        static const std::vector<uint16_t> empty;
        if (midiVelocity < 1 || midiVelocity > 127 ||
            midiVelocityMap.size() < 127)
            return empty;
        return midiVelocityMap[static_cast<size_t>(midiVelocity - 1)];
    }

    bool isVelocityMeasured(int midiVelocity) const noexcept {
        return midiVelocity >= 1 && midiVelocity <= 127 &&
               midiVelocityMeasured.size() == 127
            ? midiVelocityMeasured[static_cast<size_t>(midiVelocity - 1)] != 0
            : false;
    }

    void completeMissingVelocities() {
        if (takes.empty())
            return;
        // A SFZ region without lovel/hivel has the format-defined
        // full MIDI velocity range (1..127). It is a usable fallback mapping,
        // even though no velocity layer boundary was explicitly authored.
        // Filename-only hints remain non-authoritative until mapped by SFZ.
        const bool hasMappedVelocityRange = std::any_of(
            takes.begin(), takes.end(),
            [](const VelocityTakeProfile& take) {
                return take.velocityRangeKnown && !take.hasVelocityHint;
            });
        if (!hasMappedVelocityRange)
            return;
        if (midiVelocityMap.size() != 127)
            midiVelocityMap.resize(127);
        if (midiVelocityMeasured.size() != 127)
            midiVelocityMeasured.assign(127, 0);
        for (int velocity = 1; velocity <= 127; ++velocity) {
            auto& bucket = midiVelocityMap[static_cast<size_t>(velocity - 1)];
            if (!bucket.empty())
                continue;

            int bestDistance = std::numeric_limits<int>::max();
            std::vector<uint16_t> nearest;
            for (size_t takeIndex = 0; takeIndex < takes.size(); ++takeIndex) {
                const auto& take = takes[takeIndex];
                if (!take.velocityRangeKnown || take.hasVelocityHint)
                    continue;
                const int low = std::clamp(take.midiVelocityMin, 1, 127);
                const int high = std::clamp(take.midiVelocityMax, low, 127);
                const int distance = velocity < low ? low - velocity
                    : (velocity > high ? velocity - high : 0);
                if (distance < bestDistance) {
                    bestDistance = distance;
                    nearest.clear();
                    nearest.push_back(static_cast<uint16_t>(takeIndex));
                } else if (distance == bestDistance) {
                    nearest.push_back(static_cast<uint16_t>(takeIndex));
                }
            }
            bucket = std::move(nearest);
        }
    }
};

struct KeyProfile {
    float fundamentalHz = 440.0f;
    float inharmonicityB = 0.0001f;
    int   numStrings = 1;
    std::array<float, 3> stringDetuneCents{0.0f, 0.0f, 0.0f};

    std::vector<Partial> partials;
    std::vector<UnisonPartialPhasors> unisonPartials;
    std::vector<PartialAmplitudeEnvelope> partialEnvelopes;
    MultiStageDecay decay;
    NoiseStatistics residual;
    HammerModel hammer;
    std::vector<ModalResonatorParams> bodyModes;

    // Runtime delay to the measured 10%-of-peak acoustic onset, separate
    // from the 10%-to-90% envelope attack duration. Populated by single-sample
    // analysis and by the selected velocity Take when a Take is available.
    float onsetDelayMs = 0.0f;
    float attackTime = 0.005f;
    float releaseTime = 0.1f;
    float keyOffNoiseGain = 0.05f;
    float confidence = 1.0f;

    // True when onsetDelayMs and attackTime were obtained from acoustic
    // measurement. Independent of whether a velocity-specific Take was selected.
    bool hasMeasuredAttackTiming = false;

    // Runtime-only marker: the selected velocity Take already carries its
    // measured layer loudness. Do not apply the legacy velocity amplitude
    // multiplier a second time in the voice renderer.
    bool hasMeasuredVelocityTake = false;
};

// One tonal profile per microphone slot
enum class MicSlot : int {
    Close = 0,
    Player = 1,
    Room = 2,
    Ambient = 3
};

struct MicBlendSettings {
    float close = 1.0f;
    float player = 0.0f;
    float room = 0.0f;
    float ambient = 0.0f;

    void normalize() {
        float s = close + player + room + ambient;
        if (s < 1e-6f) { close = 1.0f; return; }
        close /= s; player /= s; room /= s; ambient /= s;
    }

    float weight(MicSlot m) const {
        switch (m) {
            case MicSlot::Close: return close;
            case MicSlot::Player: return player;
            case MicSlot::Room: return room;
            case MicSlot::Ambient: return ambient;
        }
        return 0.0f;
    }
};

enum class SampleEventType : uint8_t {
    NoteRelease = 0,
    HammerAction = 1,
    DamperAction = 2,
    SustainPedal = 3,
    SoftPedal = 4,
    MechanicalNoise = 5,
    Staccato = 6,
    Harmonic = 7,
    KeyPress = 8,
    KeyRelease = 9,
    Action = 10,
    PedalDown = 11,
    PedalUp = 12,
    Unknown = 13
};

// One independently retained non-sustain source recording. The source PCM
// remains external; this stores provenance and measured acoustic features.
struct SampleEventProfile {
    SampleEventType eventType = SampleEventType::Unknown;
    int16_t midiNote = -1;
    uint8_t velocityMin = 1;
    uint8_t velocityMax = 127;
    uint8_t measuredVelocity = 0;
    bool hasExplicitVelocityMapping = false;
    bool hasVelocityHint = false;
    uint16_t takeIndex = 0;
    uint16_t roundRobinIndex = 0;
    uint32_t groupId = 0;
    MicSlot microphone = MicSlot::Close;
    bool hasMicrophoneMapping = false;
    std::string sourcePath;
    AcousticEventProfile audioFeatures;
    bool hasAudioFeatures = false;
    float stereoPan = 0.0f;
    float stereoWidth = 0.0f;
    float interChannelDelayMs = 0.0f;
    float channelCorrelation = 0.0f;
    bool hasStereoFeatures = false;
    bool hasTonalFeatures = false;
    KeyProfile tonalFeatures;
};

struct InstrumentProfile {
    std::string name;
    std::string manufacturer;
    std::string model;
    std::string measurementEngineVersion = "0.1.0";
    std::string formatVersion = "6.0";
    uint64_t    profileId = 0;

    float sampleRateUsed = 48000.0f;
    int   numKeys = kNumKeys;
    int   lowestMidiNote = kMidiNoteMin;

    // Primary (backward compatible) – usually Close or blended
    std::array<KeyProfile, kNumKeys> keys{};

    // Per-mic key data (optional; empty partials = unused)
    std::array<std::array<KeyProfile, kNumKeys>, kMaxMicSlots> micKeys{};
    // Variable-length Take data is kept beside, not inside, the real-time key
    // records. This also preserves independent round robins across mic slots.
    std::array<KeyVelocityTakes, kNumKeys> keyVelocityTakes{};
    std::array<std::array<KeyVelocityTakes, kNumKeys>, kMaxMicSlots>
        micKeyVelocityTakes{};
    bool hasMicProfiles = false;
    MicBlendSettings defaultMicBlend{};
    std::vector<MicrophoneProfile> microphones;
    std::array<AcousticEventProfile, kNumAcousticEvents> eventProfiles{};
    // Full event-by-event recordings are retained separately from the
    // per-kind aggregate above. This keeps every hammer/damper/pedal take.
    std::vector<SampleEventProfile> sampleEventTakes;

    // Learned mechanical / noise models (from dedicated noise samples)
    NoiseStatistics hammerNoise;
    NoiseStatistics pedalNoise;
    NoiseStatistics keyOffNoise;
    NoiseStatistics generalMechNoise;
    bool hasLearnedNoise = false;

    PedalModel pedal;
    std::vector<ModalResonatorParams> soundboardModes;
    float stereoWidth = 0.7f;
    float roomSize = 0.3f;

    float overallConfidence = 1.0f;
    bool  isValidated = false;

    KeyProfile& getKey(int midiNote) noexcept {
        int idx = midiNote - lowestMidiNote;
        if (idx < 0) idx = 0;
        if (idx >= numKeys) idx = numKeys - 1;
        return keys[static_cast<size_t>(idx)];
    }
    const KeyProfile& getKey(int midiNote) const noexcept {
        int idx = midiNote - lowestMidiNote;
        if (idx < 0) idx = 0;
        if (idx >= numKeys) idx = numKeys - 1;
        return keys[static_cast<size_t>(idx)];
    }

    KeyProfile& getMicKey(MicSlot mic, int midiNote) noexcept {
        int idx = midiNote - lowestMidiNote;
        if (idx < 0) idx = 0;
        if (idx >= numKeys) idx = numKeys - 1;
        return micKeys[static_cast<size_t>(mic)][static_cast<size_t>(idx)];
    }
    const KeyProfile& getMicKey(MicSlot mic, int midiNote) const noexcept {
        int idx = midiNote - lowestMidiNote;
        if (idx < 0) idx = 0;
        if (idx >= numKeys) idx = numKeys - 1;
        return micKeys[static_cast<size_t>(mic)][static_cast<size_t>(idx)];
    }
};

struct NoteOnEvent {
    int   midiNote = 60;
    float velocity = 0.8f;
    float detuneCents = 0.0f;
    int64_t samplePosition = 0;
};

struct NoteOffEvent {
    int   midiNote = 60;
    float releaseVelocity = 0.5f;
    int64_t samplePosition = 0;
};

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kEpsilon = 1e-12f;

inline float midiNoteToHz(int note, float a4 = 440.0f) noexcept {
    return a4 * std::pow(2.0f, (note - 69) / 12.0f);
}
inline float dbToGain(float db) noexcept { return std::pow(10.0f, db * 0.05f); }
inline float gainToDb(float g) noexcept { return 20.0f * std::log10(std::max(g, kEpsilon)); }
inline float centsToRatio(float cents) noexcept { return std::pow(2.0f, cents / 1200.0f); }
inline float clamp(float x, float lo, float hi) noexcept {
    return std::max(lo, std::min(hi, x));
}
inline float lerp(float a, float b, float t) noexcept { return a + (b - a) * t; }

} // namespace sfs
