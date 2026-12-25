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

namespace sfs {

// Host-independent synthesis engine adapter used by the VST3 processor.
// The audio path uses fixed scratch storage and bounded VoiceManager blocks.

class PluginProcessor {
public:
    PluginProcessor() {
        // The host provides the real sample rate/block size in setupProcessing.
        // Do not allocate voice state or create worker threads in the constructor.
        profile_ = createDefaultPianoProfile();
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
        voiceManager_.setSympatheticGain(sympathetic_);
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
                 const float* /*midiIn*/ = nullptr, int /*numMidi*/ = 0) noexcept {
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
        kNumParams
    };

    float getParameter(int index) const {
        switch (index) {
            case kMasterVolume: return masterVolume_;
            case kBrightness:   return brightness_;
            case kReverb:       return reverbMix_;
            case kSympathetic:  return sympathetic_;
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
                if (prepared_) voiceManager_.setSympatheticGain(value);
                break;
        }
    }

    int numParameters() const { return kNumParams; }
    std::string parameterName(int index) const {
        switch (index) {
            case kMasterVolume: return "Master Volume";
            case kBrightness:   return "Brightness";
            case kReverb:       return "Reverb";
            case kSympathetic:  return "Sympathetic";
            default: return "Param";
        }
    }

    // State save/restore (simple)
    void getState(std::vector<uint8_t>& data) const {
        data.clear();
        // Minimal: just the four parameters
        float params[4] = {masterVolume_, brightness_, reverbMix_, sympathetic_};
        data.resize(sizeof(params));
        std::memcpy(data.data(), params, sizeof(params));
    }

    void setState(const uint8_t* data, size_t size) {
        if (data && size >= sizeof(float) * 4) {
            float params[4]{};
            std::memcpy(params, data, sizeof(params));
            for (float value : params)
                if (!std::isfinite(value))
                    return;
            setParameter(kMasterVolume, params[0]);
            setParameter(kBrightness, params[1]);
            setParameter(kReverb, params[2]);
            setParameter(kSympathetic, params[3]);
        }
    }

    void setMaxVoices(size_t n) {
        maxVoices_ = std::max<size_t>(1, std::min(n, kMaxPolyphony));
        if (prepared_) voiceManager_.setMaxVoices(maxVoices_);
    }

    size_t activeVoices() const { return voiceManager_.activeVoices(); }
    const InstrumentProfile& profile() const { return profile_; }

private:
    InstrumentProfile profile_;
    VoiceManager voiceManager_;
    FDNReverb reverb_;
    std::array<float, VoiceManager::kMaxBlock> scratchRight_{};
    bool prepared_ = false;

    double sampleRate_ = 48000.0;
    int maxBlockSize_ = 512;
    size_t maxVoices_ = 128;

    float masterVolume_ = 0.4f;
    float brightness_ = 0.5f;
    float reverbMix_ = 0.15f;
    float sympathetic_ = 0.35f;
};

} // namespace sfs
