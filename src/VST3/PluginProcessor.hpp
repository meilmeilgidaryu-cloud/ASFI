#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "VoiceManager/VoiceManager.hpp"
#include "DSP/FDNReverb.hpp"
#include <string>
#include <array>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cmath>

namespace sfs {

// Host-independent synthesis engine adapter used by the VST3 processor.
// The audio path uses fixed scratch storage and bounded VoiceManager blocks.

class PluginProcessor {
public:
    PluginProcessor() {
        // The host provides the real sample rate/block size in setupProcessing.
        // Do not allocate voice state or create worker threads in the constructor.
        // Build the large profile in heap storage. Returning it by value
        // materializes a large InstrumentProfile temporary in this constructor
        // on some Debug/MSVC configurations.
        auto profileStorage = createDefaultPianoProfileStorage();
        if (profileStorage)
            profile_ = std::move(*profileStorage);
    }

    void prepare(double sampleRate, int maxBlockSize) {
        prepared_ = false;
        if (!std::isfinite(sampleRate) || sampleRate < 8000.0 ||
            sampleRate > 384000.0 || maxBlockSize <= 0)
            return;

        sampleRate_ = sampleRate;
        maxBlockSize_ = maxBlockSize;
        voiceManager_.prepare(static_cast<float>(sampleRate), maxVoices_);
        voiceManager_.setProfile(&profile_);
        voiceManager_.setMasterGain(masterVolume_);
        voiceManager_.setBrightness(brightness_);
        voiceManager_.setPitchBend(0.0f);
        voiceManager_.setSympatheticGain(sympathetic_ / 0.35f);
        voiceManager_.setAttackScale(attackScaleFromNormalized_(attackScale_));
        voiceManager_.setDecayTimeScale(decayScaleFromNormalized_(decayScale_));
        voiceManager_.setReleaseScale(releaseScaleFromNormalized_(releaseScale_));
        voiceManager_.setInharmonicityScale(inharmonicity_ * 2.0f);
        voiceManager_.setDetuneCents(detune_ * 40.0f - 20.0f);
        voiceManager_.setResonanceScale(resonance_ / 0.35f);
        voiceManager_.setHammerNoiseGain(hammerNoise_ / 0.4f);
        voiceManager_.setMechanicalNoiseGain(mechanicalNoise_ / 0.3f);
        voiceManager_.setStereoWidth(stereoWidth_);
        reverb_.prepare(static_cast<float>(sampleRate));
        reverb_.setMix(reverbMix_);
        prepared_ = true;
    }

    bool isPrepared() const noexcept { return prepared_; }

    void reset() noexcept {
        if (!prepared_) return;
        voiceManager_.allNotesOff();
        reverb_.reset();
    }

    void process(float** outputs, int numChannels, int numSamples,
                 const float* /*midiIn*/ = nullptr, int /*numMidi*/ = 0) {
        if (!outputs || numChannels <= 0 || numSamples <= 0)
            return;

        if (!prepared_) {
            for (int channel = 0; channel < numChannels; ++channel)
                if (outputs[channel])
                    std::fill_n(outputs[channel], numSamples, 0.0f);
            return;
        }
        if (!outputs[0]) return;

        float* left = outputs[0];
        const bool hasStereoOutput =
            numChannels > 1 && outputs[1] && outputs[1] != left;

        int offset = 0;
        while (offset < numSamples) {
            const int blockFrames = std::min<int>(
                static_cast<int>(VoiceManager::kMaxBlock), numSamples - offset);
            float* blockLeft = left + offset;
            float* blockRight = hasStereoOutput
                ? outputs[1] + offset : scratchRight_.data();

            voiceManager_.processBlock(blockLeft, blockRight,
                                       static_cast<size_t>(blockFrames));
            for (int frame = 0; frame < blockFrames; ++frame)
                reverb_.process(blockLeft[frame], blockRight[frame]);

            if (!hasStereoOutput) {
                for (int frame = 0; frame < blockFrames; ++frame)
                    blockLeft[frame] = 0.5f * (blockLeft[frame] + blockRight[frame]);
            }
            offset += blockFrames;
        }

        // Clear any additional output channels deterministically.
        for (int channel = 2; channel < numChannels; ++channel)
            if (outputs[channel])
                std::fill_n(outputs[channel], numSamples, 0.0f);
    }

    // MIDI event injection (called from VST3 process)
    void handleNoteOn(int note, float velocity) {
        if (!prepared_) return;
        NoteOnEvent ev;
        ev.midiNote = note;
        ev.velocity = velocity;
        voiceManager_.noteOn(ev);
    }

    void handleNoteOff(int note, float releaseVelocity = 0.5f) {
        if (!prepared_) return;
        NoteOffEvent ev;
        ev.midiNote = note;
        ev.releaseVelocity = clamp(releaseVelocity, 0.0f, 1.0f);
        voiceManager_.noteOff(ev);
    }

    void handleAllNotesOff() {
        if (prepared_) voiceManager_.allNotesOff();
    }

    void handleSustainPedal(float value) {
        if (prepared_) voiceManager_.setSustainPedal(value);
    }

    void handlePitchBend(float semitones) {
        if (prepared_) voiceManager_.setPitchBend(semitones);
    }

    void handleCC(int controller, float value) {
        if (controller == 64) handleSustainPedal(value);
        // Additional CCs can be mapped to parameters later
    }

    // Parameter interface (for host automation)
    enum ParamId {
        kMasterVolume = 0,
        kBrightness,
        kReverb,
        kSympathetic,
        kAttackScale,
        kDecayScale,
        kReleaseScale,
        kInharmonicity,
        kDetune,
        kResonance,
        kHammerNoise,
        kMechanicalNoise,
        kStereoWidth,
        kNumParams
    };

    float getParameter(int index) const {
        switch (index) {
            case kMasterVolume: return masterVolume_;
            case kBrightness: return brightness_;
            case kReverb: return reverbMix_;
            case kSympathetic: return sympathetic_;
            case kAttackScale: return attackScale_;
            case kDecayScale: return decayScale_;
            case kReleaseScale: return releaseScale_;
            case kInharmonicity: return inharmonicity_;
            case kDetune: return detune_;
            case kResonance: return resonance_;
            case kHammerNoise: return hammerNoise_;
            case kMechanicalNoise: return mechanicalNoise_;
            case kStereoWidth: return stereoWidth_;
            default: return 0.0f;
        }
    }

    void setParameter(int index, float value) {
        if (!std::isfinite(value))
            return;
        value = clamp(value, 0.0f, 1.0f);
        switch (index) {
            case kMasterVolume:
                masterVolume_ = value;
                if (prepared_) voiceManager_.setMasterGain(value);
                break;
            case kBrightness:
                brightness_ = value;
                if (prepared_) voiceManager_.setBrightness(value);
                break;
            case kReverb:
                reverbMix_ = value;
                if (prepared_) reverb_.setMix(value);
                break;
            case kSympathetic:
                sympathetic_ = value;
                if (prepared_) voiceManager_.setSympatheticGain(value / 0.35f);
                break;
            case kAttackScale:
                attackScale_ = value;
                if (prepared_) voiceManager_.setAttackScale(attackScaleFromNormalized_(value));
                break;
            case kDecayScale:
                decayScale_ = value;
                if (prepared_) voiceManager_.setDecayTimeScale(decayScaleFromNormalized_(value));
                break;
            case kReleaseScale:
                releaseScale_ = value;
                if (prepared_) voiceManager_.setReleaseScale(releaseScaleFromNormalized_(value));
                break;
            case kInharmonicity:
                inharmonicity_ = value;
                if (prepared_) voiceManager_.setInharmonicityScale(value * 2.0f);
                break;
            case kDetune:
                detune_ = value;
                if (prepared_) voiceManager_.setDetuneCents(value * 40.0f - 20.0f);
                break;
            case kResonance:
                resonance_ = value;
                if (prepared_) voiceManager_.setResonanceScale(value / 0.35f);
                break;
            case kHammerNoise:
                hammerNoise_ = value;
                if (prepared_) voiceManager_.setHammerNoiseGain(value / 0.4f);
                break;
            case kMechanicalNoise:
                mechanicalNoise_ = value;
                if (prepared_) voiceManager_.setMechanicalNoiseGain(value / 0.3f);
                break;
            case kStereoWidth:
                stereoWidth_ = value;
                if (prepared_) voiceManager_.setStereoWidth(value);
                break;
        }
    }

    int numParameters() const { return kNumParams; }
    std::string parameterName(int index) const {
        switch (index) {
            case kMasterVolume: return "Master Volume";
            case kBrightness:   return "Brightness";
            case kReverb:       return "Reverb";
            case kSympathetic: return "Sympathetic";
            case kAttackScale: return "Attack Time Scale";
            case kDecayScale: return "Decay Time Scale";
            case kReleaseScale: return "Release Time Scale";
            case kInharmonicity: return "Inharmonicity";
            case kDetune: return "Tuning Offset";
            case kResonance: return "Resonance";
            case kHammerNoise: return "Hammer Noise";
            case kMechanicalNoise: return "Mechanical Noise";
            case kStereoWidth: return "Stereo Width";
            default: return "Param";
        }
    }

    // State save/restore (simple)
    void getState(std::vector<uint8_t>& data) const {
        std::array<float, kNumParams> params{};
        for (int index = 0; index < kNumParams; ++index)
            params[static_cast<size_t>(index)] = getParameter(index);
        data.resize(sizeof(params));
        std::memcpy(data.data(), params.data(), sizeof(params));
    }

    void setState(const uint8_t* data, size_t size) {
        if (!data || size < sizeof(float) * 4)
            return;

        if (size >= sizeof(float) * kNumParams) {
            std::array<float, kNumParams> params{};
            std::memcpy(params.data(), data, sizeof(params));
            for (float value : params)
                if (!std::isfinite(value))
                    return;
            for (int index = 0; index < kNumParams; ++index)
                setParameter(index, params[static_cast<size_t>(index)]);
            return;
        }

        // Backward compatibility with the original four-parameter state.
        // Reset the added controls as well, even when restoring into an
        // already-used processor instance from a previous, newer session.
        std::array<float, kNumParams> legacyExpanded{
            0.35f, 0.5f, 0.18f, 0.35f,
            0.04040404f, 0.19191919f, 0.05527638f, 0.5f, 0.575f,
            0.35f, 0.4f, 0.3f, 0.75f
        };
        std::array<float, 4> legacy{};
        std::memcpy(legacy.data(), data, sizeof(legacy));
        for (float value : legacy)
            if (!std::isfinite(value))
                return;
        std::copy(legacy.begin(), legacy.end(), legacyExpanded.begin());
        for (int index = 0; index < kNumParams; ++index)
            setParameter(index, legacyExpanded[static_cast<size_t>(index)]);
    }

    void setMaxVoices(size_t n) {
        maxVoices_ = std::max<size_t>(1, std::min(n, kMaxPolyphony));
        if (prepared_) voiceManager_.setMaxVoices(maxVoices_);
    }

    size_t activeVoices() const { return voiceManager_.activeVoices(); }
    const InstrumentProfile& profile() const { return profile_; }

private:
    static float attackScaleFromNormalized_(float value) noexcept {
        const float seconds = 0.001f + 0.099f * clamp(value, 0.0f, 1.0f);
        return seconds / 0.005f;
    }

    static float decayScaleFromNormalized_(float value) noexcept {
        const float seconds = 0.1f + 9.9f * clamp(value, 0.0f, 1.0f);
        return seconds / 2.0f;
    }

    static float releaseScaleFromNormalized_(float value) noexcept {
        const float seconds = 0.01f + 1.99f * clamp(value, 0.0f, 1.0f);
        return seconds / 0.12f;
    }

    InstrumentProfile profile_;
    VoiceManager voiceManager_;
    FDNReverb reverb_;
    std::array<float, VoiceManager::kMaxBlock> scratchRight_{};
    bool prepared_ = false;

    double sampleRate_ = 48000.0;
    int maxBlockSize_ = 512;
    size_t maxVoices_ = 128;

    float masterVolume_ = 0.35f;
    float brightness_ = 0.5f;
    float reverbMix_ = 0.18f;
    float sympathetic_ = 0.35f;
    float attackScale_ = 0.04040404f;
    float decayScale_ = 0.19191919f;
    float releaseScale_ = 0.05527638f;
    float inharmonicity_ = 0.5f;
    float detune_ = 0.575f;
    float resonance_ = 0.35f;
    float hammerNoise_ = 0.4f;
    float mechanicalNoise_ = 0.3f;
    float stereoWidth_ = 0.75f;
};

} // namespace sfs
