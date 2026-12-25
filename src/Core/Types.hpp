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

struct DecayStage {
    float timeSeconds = 0.0f;
    float rate        = 1.0f;
};

struct MultiStageDecay {
    std::array<DecayStage, 4> stages{};
    int numStages = 1;

    float evaluate(float t) const noexcept {
        if (numStages <= 0) return 0.0f;
        float amp = 1.0f;
        float prevT = 0.0f;
        for (int i = 0; i < numStages; ++i) {
            const auto& s = stages[i];
            if (t < s.timeSeconds) break;
            const float dt = std::min(t, (i + 1 < numStages) ? stages[i + 1].timeSeconds : t) - prevT;
            amp *= std::exp(-s.rate * dt);
            prevT = s.timeSeconds;
        }
        if (t > stages[numStages - 1].timeSeconds) {
            const float dt = t - stages[numStages - 1].timeSeconds;
            amp *= std::exp(-stages[numStages - 1].rate * dt);
        }
        return amp;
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

struct PedalModel {
    float sustainLevel      = 1.0f;
    float damperReleaseTime = 0.05f;
    float sympatheticGain   = 0.3f;
    float halfPedalCurve    = 0.5f;
};

struct KeyProfile {
    float fundamentalHz = 440.0f;
    float inharmonicityB = 0.0001f;
    int   numStrings = 1;
    std::array<float, 3> stringDetuneCents{0.0f, 0.0f, 0.0f};

    std::vector<Partial> partials;
    MultiStageDecay decay;
    NoiseStatistics residual;
    HammerModel hammer;
    std::vector<ModalResonatorParams> bodyModes;

    float attackTime = 0.005f;
    float attackDelaySeconds = 0.0f;
    float stereoPosition = 0.0f; // -1 = left, +1 = right; zero when not measured
    float stereoWidth = 0.0f;    // 0..1; zero when not measured
    bool hasStereoMeasurement = false;
    std::array<float, 8> frequencyBandDecayRates{};
    float releaseTime = 0.1f;
    float keyOffNoiseGain = 0.05f;
    float confidence = 1.0f;
};

// One tonal profile per microphone slot
enum class MicSlot : int {
    Close = 0,
    Player = 1,
    Room = 2,
    Ambient = 3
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
    Unknown = 8
};

// A measured sample/take is retained independently. Velocity bounds are
// inclusive MIDI velocities (1..127), not normalized 0..1 values.
struct VelocityTakeProfile {
    uint8_t velocityMin = 1;
    uint8_t velocityMax = 127;
    uint8_t measuredVelocity = 64;
    bool hasExplicitVelocityMapping = false;
    bool hasVelocityHint = false;
    uint16_t takeIndex = 0;
    uint16_t roundRobinIndex = 0;
    uint32_t groupId = 0;
    MicSlot microphone = MicSlot::Close;
    bool hasMicrophoneMapping = false;
    std::string sourcePath;
    KeyProfile parameters;
};

// Event samples are kept as distinct measurements rather than being folded
// into the sustained-note profile. Audio features are stored; original PCM is
// never copied into an InstrumentProfile.
struct SampleEventProfile {
    SampleEventType eventType = SampleEventType::Unknown;
    int16_t midiNote = -1;
    uint8_t velocityMin = 0;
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
    NoiseStatistics audioFeatures;
    bool hasTonalFeatures = false;
    KeyProfile tonalFeatures;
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

struct InstrumentProfile {
    std::string name;
    std::string manufacturer;
    std::string model;
    std::string measurementEngineVersion = "0.1.0";
    std::string formatVersion = "2.0";
    uint64_t    profileId = 0;

    float sampleRateUsed = 48000.0f;
    int   numKeys = kNumKeys;
    int   lowestMidiNote = kMidiNoteMin;

    // Primary (backward compatible) – usually Close or blended
    std::array<KeyProfile, kNumKeys> keys{};

    // Per-mic key data (optional; empty partials = unused)
    std::array<std::array<KeyProfile, kNumKeys>, kMaxMicSlots> micKeys{};
    // Exact per-take observations for each key; no take is averaged away.
    std::array<std::vector<VelocityTakeProfile>, kNumKeys> velocityTakes{};
    std::vector<SampleEventProfile> eventProfiles;
    bool hasMicProfiles = false;
    MicBlendSettings defaultMicBlend{};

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
