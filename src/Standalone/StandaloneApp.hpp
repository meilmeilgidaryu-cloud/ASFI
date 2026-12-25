#pragma once

#include "Core/InstrumentProfile.hpp"
#include "VoiceManager/VoiceManager.hpp"
#include "Core/SpscQueue.hpp"
#include "Audio/WasapiDevice.hpp"
#include "MIDI/MidiHandler.hpp"
#include "DSP/FDNReverb.hpp"
#include "GUI/MainComponent.hpp"
#include "MeasurementEngine/MeasurementEngine.hpp"
#include "Core/Types.hpp"
#include <thread>
#include <chrono>

#ifdef _WIN32
#include "GUI/Win32Window.hpp"
#endif

namespace sfs {

class StandaloneApp {
public:
    bool initialize(bool createGui = true) {
        profile_ = createDefaultPianoProfile();

        gui_.setCurrentProfileName(profile_.name);
        gui_.statusText = "Initialized";
        gui_.polyphonySetting = 128;

        // Parameter → engine
        gui_.setParameterChangedCallback([this](const std::string& id, float v) {
            if (id == "master_volume") voiceManager_.setMasterGain(v);
            else if (id == "brightness") voiceManager_.setBrightness(v);
            else if (id == "reverb") reverb_.setMix(v);
            else if (id == "polyphony") {
                size_t n = static_cast<size_t>(v);
                voiceManager_.setMaxVoices(n);
                gui_.polyphonySetting = static_cast<int>(n);
            } else if (id == "mic_close" || id == "mic_player" || id == "mic_room" || id == "mic_ambient") {
                MicBlendSettings b;
                b.close   = gui_.getParameter("mic_close");
                b.player  = gui_.getParameter("mic_player");
                b.room    = gui_.getParameter("mic_room");
                b.ambient = gui_.getParameter("mic_ambient");
                // apply the parameter just changed
                if (id == "mic_close") b.close = v;
                if (id == "mic_player") b.player = v;
                if (id == "mic_room") b.room = v;
                if (id == "mic_ambient") b.ambient = v;
                b.normalize();
                voiceManager_.setMicBlend(b);
            }
        });

        auto cb = [this](float* left, float* right, size_t n) {
            drainMidiQueue();
            voiceManager_.processBlock(left, right, n);
            float peakL = 0.f, peakR = 0.f;
            for (size_t i = 0; i < n; ++i) {
                reverb_.process(left[i], right[i]);
                peakL = std::max(peakL, std::abs(left[i]));
                peakR = std::max(peakR, std::abs(right[i]));
            }
            outputPeakLeft_.store(peakL, std::memory_order_relaxed);
            outputPeakRight_.store(peakR, std::memory_order_relaxed);
            activeVoiceCount_.store(static_cast<int>(voiceManager_.activeVoices()),
                                     std::memory_order_relaxed);
            audioCpuLoad_.store(audio_.getCpuLoad(), std::memory_order_relaxed);
        };

        AudioSettings settings;
        settings.sampleRate = 48000;
        settings.bufferSize = 256;
        if (!audio_.initialize(settings, cb,
                [this](int sampleRate, int /*bufferFrames*/) {
                    // WASAPI shared mode normally follows the endpoint mix
                    // format. Prepare every DSP block at that exact rate
                    // before the audio callback thread is started.
                    const float rate = static_cast<float>(sampleRate);
                    voiceManager_.prepare(rate, 128);
                    voiceManager_.setProfile(&profile_);
                    voiceManager_.setMasterGain(0.35f);
                    reverb_.prepare(rate);
                    reverb_.setMix(0.18f);
                    reverb_.setDecay(2.2f);
                })) return false;

        // WinMM invokes these callbacks on its own thread. Keep that thread
        // away from the DSP graph: it only writes compact events to the SPSC
        // queue, which the audio callback drains at the start of each block.
        midi_.setNoteOnCallback([this](const NoteOnEvent& e) {
            RtMessage msg;
            msg.type = RtMessageType::NoteOn;
            msg.note = e.midiNote;
            msg.value = e.velocity;
            pushMidi(msg);
        });
        midi_.setNoteOffCallback([this](const NoteOffEvent& e) {
            RtMessage msg;
            msg.type = RtMessageType::NoteOff;
            msg.note = e.midiNote;
            msg.value = e.releaseVelocity;
            pushMidi(msg);
        });
        midi_.setCcCallback([this](int cc, float v) {
            RtMessage msg;
            if (cc == 64) {
                msg.type = RtMessageType::Sustain;
                msg.value = v;
                pushMidi(msg);
            } else if (cc == 120 || cc == 123) {
                msg.type = RtMessageType::AllNotesOff;
                pushMidi(msg);
            }
        });

        auto mdevs = midi_.enumerateDevices();
        if (!mdevs.empty()) {
            const bool midiOpened = midi_.open(mdevs[0].id);
            gui_.midiDeviceName = midiOpened
                ? mdevs[0].name
                : (mdevs[0].name + " (unavailable)");
        }
        auto adevs = audio_.enumerateDevices();
        if (!adevs.empty()) gui_.audioDeviceName = adevs[0].name;

        measurement_.setProgressCallback([this](float prog, const std::string& status, int keys) {
            gui_.measurement().progress = prog;
            gui_.measurement().statusMessage = status;
            gui_.measurement().keysCompleted = keys;
            if (prog >= 1.0f) gui_.measurement().phase = MeasurementStudioState::Phase::Done;
            else gui_.measurement().phase = MeasurementStudioState::Phase::Analyzing;
            gui_.measurement().addLog(status);
        });

#ifdef _WIN32
        if (createGui) {
            if (window_.create("SampleFreeSynth", 760, 780, &gui_)) {
                window_.setNoteOnCallback([this](int note, float vel) {
                    RtMessage msg;
                    msg.type = RtMessageType::NoteOn;
                    msg.note = note;
                    msg.value = vel;
                    pushUiMessage(msg);
                });
                window_.setNoteOffCallback([this](int note) {
                    RtMessage msg;
                    msg.type = RtMessageType::NoteOff;
                    msg.note = note;
                    msg.value = 0.5f;
                    pushUiMessage(msg);
                });
                window_.setMeasureCallback([this](const std::string& path) {
                    startMeasurementAsync(path);
                });
                hasGui_ = true;
            }
        }
#endif
        return true;
    }

    void startMeasurementAsync(const std::string& path) {
        if (measuring_) return;
        measuring_ = true;
        gui_.measurement().libraryPath = path;
        gui_.measurement().phase = MeasurementStudioState::Phase::SelectingLibrary;
        gui_.measurement().statusMessage = "Starting measurement...";
        gui_.statusText = "Measuring...";

        std::thread([this, path]() {
            auto newProfile = measurement_.measureLibrary(path, "Measured – " + path);
            profile_ = std::move(newProfile);
            voiceManager_.setProfile(&profile_);
            gui_.setCurrentProfileName(profile_.name);
            gui_.statusText = "Measurement done – confidence " +
                std::to_string(profile_.overallConfidence).substr(0, 4);
            gui_.measurement().phase = MeasurementStudioState::Phase::Done;
            measuring_ = false;
        }).detach();
    }

    void shutdown() {
#ifdef _WIN32
        window_.destroy();
#endif
        audio_.shutdown();
        midi_.shutdown();
    }

    int run() {
#ifdef _WIN32
        if (hasGui_) {
            gui_.statusText = "Running – play keys / drag sliders / M to measure";
            while (window_.processMessages()) {
                // Keep all GUI model writes on the UI thread. The audio thread
                // publishes meters and note events through atomics/one SPSC queue.
                updateGuiFromAudio_();
                window_.requestRedraw();
                Sleep(16);
            }
            return 0;
        }
#endif
        return runHeadlessDemo();
    }

    VoiceManager& voiceManager() noexcept { return voiceManager_; }
    MidiHandler& midi() noexcept { return midi_; }
    WasapiDevice& audio() noexcept { return audio_; }
    MainComponent& gui() noexcept { return gui_; }
    const InstrumentProfile& profile() const noexcept { return profile_; }

    void processOfflineBlock(float* left, float* right, size_t n) {
        audio_.processOffline(left, right, n);
    }

private:
    int runHeadlessDemo() {
        std::cout << "Headless demo...\n";
        auto queueDemoNoteOn = [this](int note, float velocity) {
            RtMessage msg;
            msg.type = RtMessageType::NoteOn;
            msg.note = note;
            msg.value = velocity;
            pushUiMessage(msg);
        };
        auto queueDemoNoteOff = [this](int note) {
            RtMessage msg;
            msg.type = RtMessageType::NoteOff;
            msg.note = note;
            msg.value = 0.5f;
            pushUiMessage(msg);
        };
        queueDemoNoteOn(60, 0.85f);
        queueDemoNoteOn(64, 0.75f);
        queueDemoNoteOn(67, 0.80f);
        if (audio_.isHardwareActive()) {
            // The hardware callback owns the DSP graph. Do not run an
            // additional offline render on the main thread at the same time.
            std::this_thread::sleep_for(std::chrono::milliseconds(1700));
            queueDemoNoteOff(60);
            queueDemoNoteOff(64);
            queueDemoNoteOff(67);
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
        } else {
            std::vector<float> L(256), R(256);
            for (int i = 0; i < 300; ++i)
                processOfflineBlock(L.data(), R.data(), 256);
            queueDemoNoteOff(60);
            queueDemoNoteOff(64);
            queueDemoNoteOff(67);
            for (int i = 0; i < 100; ++i)
                processOfflineBlock(L.data(), R.data(), 256);
        }
        std::cout << "Done. Voices: " << voiceManager_.activeVoices() << "\n";
        return 0;
    }

    InstrumentProfile profile_;

    void applyRtMessage_(const RtMessage& msg) {
        switch (msg.type) {
        case RtMessageType::NoteOn:
            voiceManager_.noteOn({msg.note, msg.value, 0.0f, 0});
            visualQueue_.tryPush(msg);
            break;
        case RtMessageType::NoteOff:
            voiceManager_.noteOff({msg.note, msg.value, 0});
            visualQueue_.tryPush(msg);
            break;
        case RtMessageType::Sustain:
            voiceManager_.setSustainPedal(msg.value);
            break;
        case RtMessageType::AllNotesOff:
            voiceManager_.allNotesOff();
            break;
        case RtMessageType::Param:
            if (msg.paramId == 0) voiceManager_.setMasterGain(msg.value);
            else if (msg.paramId == 1) voiceManager_.setBrightness(msg.value);
            break;
        default:
            break;
        }
    }

    void drainMidiQueue() {
        RtMessage msg;
        while (midiQueue_.tryPop(msg))
            applyRtMessage_(msg);
        while (uiQueue_.tryPop(msg))
            applyRtMessage_(msg);
    }

    bool pushMidi(const RtMessage& msg) noexcept {
        return midiQueue_.tryPush(msg);
    }

    bool pushUiMessage(const RtMessage& msg) noexcept {
        return uiQueue_.tryPush(msg);
    }

    void updateGuiFromAudio_() {
        gui_.updateOutputMeter(outputPeakLeft_.load(std::memory_order_relaxed),
                               outputPeakRight_.load(std::memory_order_relaxed));
        gui_.activeVoices = activeVoiceCount_.load(std::memory_order_relaxed);
        gui_.cpuUsage = audioCpuLoad_.load(std::memory_order_relaxed);
        gui_.updateCpuMeter(gui_.cpuUsage);

        RtMessage visual;
        while (visualQueue_.tryPop(visual)) {
            if (visual.type == RtMessageType::NoteOn)
                gui_.noteOnVisual(visual.note, visual.value);
            else if (visual.type == RtMessageType::NoteOff)
                gui_.noteOffVisual(visual.note);
        }
    }

    VoiceManager voiceManager_;
    MidiSpscQueue midiQueue_;   // WinMM callback thread -> audio thread
    MidiSpscQueue uiQueue_;     // UI/headless producer -> audio thread
    MidiSpscQueue visualQueue_; // audio thread -> UI thread
    std::atomic<float> outputPeakLeft_{0.0f};
    std::atomic<float> outputPeakRight_{0.0f};
    std::atomic<float> audioCpuLoad_{0.0f};
    std::atomic<int> activeVoiceCount_{0};
    WasapiDevice audio_;
    MidiHandler midi_;
    FDNReverb reverb_;
    MainComponent gui_;
    MeasurementEngine measurement_;
    std::atomic<bool> measuring_{false};
#ifdef _WIN32
    Win32Window window_;
    bool hasGui_ = false;
#endif
};

} // namespace sfs
