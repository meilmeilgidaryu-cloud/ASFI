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
#include <algorithm>
#include <cmath>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <cwchar>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#include <ShlObj.h>
#include "GUI/Win32Window.hpp"
#endif

namespace sfs {

class StandaloneApp {
private:
    struct MeasurementUiMessage {
        MeasurementProgressInfo progress;
        bool complete = false;
        bool cancelled = false;
        std::string status;
        std::vector<std::string> pitchDiagnostics;
        std::string savedProfilePath;
        std::string savedReportPath;
        std::shared_ptr<InstrumentProfile> profile;
    };

    struct MeasurementSaveResult {
        std::filesystem::path profilePath;
        std::filesystem::path reportPath;
        std::string reportError;
        std::string error;
    };

    struct MeasurementTarget {
        std::string sampleDirectory;
        std::string sfzFile;
        std::string profileName;
        bool isVcslKawai = false;
    };

public:
    ~StandaloneApp() { shutdown(); }

    bool initialize(bool createGui = true) {
        mediaFoundationInitialized_ = initializeMediaFoundation();
        if (!mediaFoundationInitialized_)
            gui_.measurement().addLog(
                "Windows media codecs unavailable; WAV/AIFF/FLAC native decoding remains available.");

        profileOwner_ = createDefaultPianoProfileStorage();
        profileHistory_.push_back(profileOwner_);
        publishedProfile_.store(profileOwner_.get(), std::memory_order_release);
        initializePresetLibrary_();

        gui_.setCurrentProfileName(profileOwner_->name);
        lastUiProfile_ = profileOwner_.get();
        gui_.statusText = "Initialized";
        gui_.polyphonySetting = 128;

        // UI controls publish commands; the audio callback applies them at
        // a block boundary so the GUI never mutates live DSP state directly.
        gui_.setParameterChangedCallback([this](const std::string& id, float v) {
            RtMessage msg;
            msg.type = RtMessageType::Param;
            msg.value = v;

            if (id == "master_volume") msg.paramId = 0;
            else if (id == "brightness") msg.paramId = 1;
            else if (id == "reverb") msg.paramId = 2;
            else if (id == "mic_close") msg.paramId = 3;
            else if (id == "mic_player") msg.paramId = 4;
            else if (id == "mic_room") msg.paramId = 5;
            else if (id == "mic_ambient") msg.paramId = 6;
            else if (id == "polyphony") {
                msg.paramId = 7;
                gui_.polyphonySetting = static_cast<int>(clamp(v, 1.0f,
                    static_cast<float>(kMaxPolyphony)));
            } else if (id == "attack") msg.paramId = 8;
            else if (id == "decay") msg.paramId = 9;
            else if (id == "release") msg.paramId = 10;
            else if (id == "inharmonicity") msg.paramId = 11;
            else if (id == "detune") msg.paramId = 12;
            else if (id == "resonance") msg.paramId = 13;
            else if (id == "sympathetic") msg.paramId = 14;
            else if (id == "hammer_noise") msg.paramId = 15;
            else if (id == "mech_noise") msg.paramId = 16;
            else if (id == "stereo_width") msg.paramId = 17;
            else {
                return;
            }

            pushUiMessage(msg);
        });

        audioCallback_ = [this](float* left, float* right, size_t n) {
            applyPendingProfile_();
            float peakL = 0.0f;
            float peakR = 0.0f;

            // VoiceManager has a fixed maximum block size. Split larger
            // WASAPI packets instead of rendering only the first 512 frames.
            size_t offset = 0;
            while (offset < n) {
                drainMidiQueue();
                const size_t blockFrames = std::min(
                    VoiceManager::kMaxBlock, n - offset);
                float* blockLeft = left + offset;
                float* blockRight = right + offset;
                voiceManager_.processBlock(blockLeft, blockRight, blockFrames);

                for (size_t i = 0; i < blockFrames; ++i) {
                    reverb_.process(blockLeft[i], blockRight[i]);
                    peakL = std::max(peakL, std::abs(blockLeft[i]));
                    peakR = std::max(peakR, std::abs(blockRight[i]));
                }
                offset += blockFrames;
            }

            outputPeakLeft_.store(peakL, std::memory_order_relaxed);
            outputPeakRight_.store(peakR, std::memory_order_relaxed);
            activeVoiceCount_.store(static_cast<int>(voiceManager_.activeVoices()),
                                     std::memory_order_relaxed);
            audioCpuLoad_.store(audio_.getCpuLoad(), std::memory_order_relaxed);
        };

        audioSettings_.deviceId = "default";
        audioSettings_.sampleRate = 48000;
        audioSettings_.bufferSize = 256;
        audioFormatCallback_ = [this](int sampleRate, int /*bufferFrames*/) {
            // Prepare every possible voice before starting the callback. The
            // selected polyphony is then restored without realtime allocation.
            const float rate = static_cast<float>(sampleRate);
            voiceManager_.prepare(rate, kMaxPolyphony);
            voiceManager_.setMaxVoices(static_cast<size_t>(
                clamp(gui_.polyphonySetting, 1, static_cast<int>(kMaxPolyphony))));
            voiceManager_.setProfile(profileOwner_.get());
            voiceManager_.setMasterGain(0.35f);
            reverb_.prepare(rate);
            reverb_.setMix(0.18f);
            reverb_.setDecay(2.2f);
        };
        if (!audio_.initialize(audioSettings_, audioCallback_,
                               audioFormatCallback_))
            return false;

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
        midi_.setPitchBendCallback([this](float semitones) {
            RtMessage msg;
            msg.type = RtMessageType::PitchBend;
            msg.value = semitones;
            pushMidi(msg);
        });

        // Populate the Standalone Settings page with real Windows endpoints.
        audioEndpointInfo_ = audio_.enumerateDevices();
        const auto& adevs = audioEndpointInfo_;
        gui_.audioDeviceChoices.clear();
        gui_.audioDeviceChoices.push_back(
            {"default", "Windows Default Output", true});
        for (const auto& device : adevs) {
            if (device.id.empty()) continue;
            gui_.audioDeviceChoices.push_back(
                {device.id, device.name, device.isDefault});
        }
        gui_.selectedAudioDeviceId = audioSettings_.deviceId;
        gui_.audioDriverChoices = {
            {"shared", "WASAPI Shared", true},
            {"exclusive", "WASAPI Exclusive", false}
        };
        refreshAudioSampleRateChoices_();
        gui_.audioBufferSizeChoices = {
            {"64", "64 frames", false},
            {"128", "128 frames", false},
            {"256", "256 frames", true},
            {"512", "512 frames", false},
            {"1024", "1024 frames", false},
            {"2048", "2048 frames", false},
            {"4096", "4096 frames", false},
            {"6912", "6912 frames", false}
        };
        updateAudioSettingsUi_();

        auto mdevs = midi_.enumerateDevices();
        gui_.midiDeviceChoices.clear();
        gui_.midiDeviceChoices.push_back(
            {"none", "No MIDI Input", false});
        for (const auto& device : mdevs) {
            gui_.midiDeviceChoices.push_back(
                {device.id, device.name, false});
        }
        if (!mdevs.empty()) {
            const bool midiOpened = midi_.open(mdevs.front().id);
            gui_.selectedMidiDeviceId = midiOpened ? mdevs.front().id : "none";
            gui_.midiDeviceName = midiOpened
                ? mdevs.front().name : (mdevs.front().name + " (unavailable)");
        } else {
            gui_.selectedMidiDeviceId = "none";
            gui_.midiDeviceName = "No MIDI Input";
        }

        measurement_.setProgressCallback(
            [this](const MeasurementProgressInfo& progress) {
                MeasurementUiMessage message;
                message.progress = progress;
                // The engine's final 100% notification is followed by profile
                // publication in this worker. Only the terminal message below
                // marks the UI phase complete after that handoff is queued.
                message.complete = false;
                message.status = progress.detail;
                // Measurement runs on one worker thread; the UI thread owns
                // all MainComponent state and drains this queue.
                measurementUiQueue_.tryPush(std::move(message));
            });

#ifdef _WIN32
        if (createGui) {
            if (window_.create("ASFI", 1120, 780, &gui_)) {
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
                window_.setSustainCallback([this](float value) {
                    RtMessage msg;
                    msg.type = RtMessageType::Sustain;
                    msg.value = value;
                    pushUiMessage(msg);
                });
                window_.setMeasureCallback([this](const std::string& path) {
                    startMeasurementAsync(path);
                });
                window_.setResultDirectoryCallback([this](const std::string& path) {
                    setMeasurementResultDirectory_(path);
                });
                window_.setCancelMeasureCallback([this]() {
                    cancelMeasurement();
                });
                window_.setAudioDeviceCallback([this](const std::string& id) {
                    selectAudioOutputDevice_(id);
                });
                window_.setAudioDriverCallback([this](const std::string& id) {
                    selectAudioDriver_(id);
                });
                window_.setAudioSampleRateCallback([this](const std::string& id) {
                    selectAudioSampleRate_(id);
                });
                window_.setAudioBufferSizeCallback([this](const std::string& id) {
                    selectAudioBufferSize_(id);
                });
                window_.setMidiDeviceCallback([this](const std::string& id) {
                    selectMidiInputDevice_(id);
                });
                window_.setLoadPresetCallback([this](int index) {
                    loadPreset_(index);
                });
                window_.setDeletePresetCallback([this](int index) {
                    deletePreset_(index);
                });
                hasGui_ = true;
            }
        }
#endif
        return true;
    }

    void startMeasurementAsync(const std::string& path) {
        if (measuring_.exchange(true, std::memory_order_acq_rel))
            return;
        if (measurementThread_.joinable())
            measurementThread_.join();

        const MeasurementTarget target = resolveMeasurementTarget_(path);
        const std::string resultDirectory =
            gui_.measurement().resultDirectory.empty()
                ? pathToUtf8_(presetDirectory_)
                : gui_.measurement().resultDirectory;
        measurement_.resetCancel();
        gui_.measurement().cancelRequested = false;
        gui_.measurement().progress = 0.0f;
        gui_.measurement().stageCompleted = 0;
        gui_.measurement().stageTotal = 0;
        gui_.measurement().activeWorkers = 0;
        gui_.measurement().keysCompleted = 0;
        gui_.measurement().stageMessage = "Starting measurement";
        gui_.measurement().detailMessage = target.isVcslKawai
            ? "VCSL Kawai Grand: measuring the selected SFZ and its own sample folder."
            : path;
        gui_.measurement().lastProgressLogBucket = -1;
        gui_.measurement().lastProgressLogStage.clear();
        gui_.measurement().lastProgressLogAt = {};
        gui_.measurement().lastProgressWatchdogLogAt =
            std::chrono::steady_clock::now();
        gui_.measurement().hasProgressLogTimestamp = false;
        gui_.measurement().lastProgressAt =
            gui_.measurement().lastProgressWatchdogLogAt;
        gui_.measurement().hasProgressTimestamp = true;
        gui_.measurement().libraryPath = path;
        gui_.measurement().phase = MeasurementStudioState::Phase::SelectingLibrary;
        gui_.measurement().statusMessage = "Starting measurement...";
        gui_.measurement().addLog("Measurement source: " + path);
        gui_.measurement().addLog("Measurement output directory: " + resultDirectory);
        if (target.isVcslKawai) {
            gui_.measurement().addLog("Instrument scope: " + target.sfzFile);
            gui_.measurement().addLog("Instrument samples: " + target.sampleDirectory);
        }
        gui_.statusText = "Measuring...";

        measurementThread_ = std::thread([this, target, resultDirectory]() {
            try {
                auto measured = measurement_.measureLibrary(
                    target.sampleDirectory, target.profileName, target.sfzFile);

                // Transfer only the concise SFZ pitch warnings to the UI
                // completion message. The engine report also contains scanner
                // and progress text; avoid duplicating that entire report in
                // the scrollable Measurement Studio log.
                std::vector<std::string> pitchDiagnostics;
                {
                    std::istringstream reportStream(measurement_.lastReport());
                    std::string reportLine;
                    while (std::getline(reportStream, reportLine)) {
                        if (reportLine.rfind(
                                "SFZ VELOCITY PITCH WARNING:", 0) == 0 ||
                            reportLine.rfind("  VELOCITY TAKE:", 0) == 0 ||
                            reportLine.find(
                                "additional SFZ velocity pitch warnings omitted") !=
                                std::string::npos) {
                            pitchDiagnostics.push_back(std::move(reportLine));
                        }
                    }
                }
                if (measurement_.cancellationRequested())
                    throw std::runtime_error("Measurement cancelled");
                auto newProfile =
                    std::make_shared<InstrumentProfile>(std::move(measured));
                if (target.isVcslKawai) {
                    newProfile->name = "VCSL Kawai Grand";
                    newProfile->manufacturer = "Versilian Studios LLC / VCSL";
                    newProfile->model = "Grand Piano, Kawai";
                }

                const MeasurementSaveResult saved = saveMeasuredResults_(
                    *newProfile, std::filesystem::u8path(resultDirectory),
                    target.sampleDirectory, measurement_.lastReport(),
                    pitchDiagnostics);
                const std::string savedStatus = saved.profilePath.empty()
                    ? "Result save failed: " + saved.error
                    : "Profile saved: " + pathToUtf8_(saved.profilePath) +
                      (saved.reportPath.empty()
                          ? " | report unavailable: " + saved.reportError
                          : " | report saved: " + pathToUtf8_(saved.reportPath));
                const std::string completedStatus =
                    "Measurement done – confidence " +
                    std::to_string(newProfile->overallConfidence).substr(0, 4) +
                    " | " + savedStatus;

                // The worker sends the new profile to the UI thread. The UI
                // thread is the sole producer for profileQueue_, so preset
                // selection and measurement completion cannot race as SPSC
                // queue producers.
                MeasurementUiMessage message;
                message.progress.overallProgress = 1.0f;
                message.progress.stage = "Measurement complete";
                message.progress.detail = completedStatus;
                message.progress.completed = 1;
                message.progress.total = 1;
                message.progress.keysCompleted = kNumKeys;
                message.complete = true;
                message.status = completedStatus;
                message.pitchDiagnostics = std::move(pitchDiagnostics);
                message.savedProfilePath = saved.profilePath.empty()
                    ? std::string() : pathToUtf8_(saved.profilePath);
                message.savedReportPath = saved.reportPath.empty()
                    ? std::string() : pathToUtf8_(saved.reportPath);
                message.profile = std::move(newProfile);
                measurementUiQueue_.tryPush(std::move(message));
            } catch (const std::exception& error) {
                MeasurementUiMessage message;
                const bool cancelled = measurement_.cancellationRequested();
                message.status = cancelled
                    ? "Measurement cancelled by user."
                    : std::string("Measurement failed: ") + error.what();
                message.progress.overallProgress = 0.0f;
                message.progress.stage = cancelled
                    ? "Measurement cancelled" : "Measurement failed";
                message.progress.detail = message.status;
                message.complete = true;
                message.cancelled = cancelled;
                measurementUiQueue_.tryPush(std::move(message));
            } catch (...) {
                MeasurementUiMessage message;
                message.status = "Measurement failed with an unknown error.";
                message.progress.stage = "Measurement failed";
                message.progress.detail = message.status;
                message.complete = true;
                measurementUiQueue_.tryPush(std::move(message));
            }
            measuring_.store(false, std::memory_order_release);
        });
    }

    void cancelMeasurement() {
        if (!measuring_.load(std::memory_order_acquire))
            return;
        gui_.cancelMeasurement();
        gui_.statusText = "Cancelling measurement...";
        measurement_.requestCancel();
    }

    void shutdown() {
#ifdef _WIN32
        window_.destroy();
#endif
        // Stop work producers before destroying queues/profile state. The
        // measurement worker observes the cancellation token and exits at its
        // next safe scan/analysis boundary.
        measurement_.requestCancel();
        audio_.shutdown();
        if (audioDiagnosticsCsv_.is_open()) {
            audioDiagnosticsCsv_.flush();
            audioDiagnosticsCsv_.close();
        }
        midi_.shutdown();
        if (measurementThread_.joinable())
            measurementThread_.join();
        if (mediaFoundationInitialized_) {
            shutdownMediaFoundation();
            mediaFoundationInitialized_ = false;
        }
    }

    int run() {
#ifdef _WIN32
        if (hasGui_) {
            gui_.statusText = audio_.isHardwareActive()
                ? "Running – play keys / drag sliders / M to measure"
                : "Running offline – no active audio output device";
            std::array<float, VoiceManager::kMaxBlock> offlineLeft{};
            std::array<float, VoiceManager::kMaxBlock> offlineRight{};
            while (window_.processMessages()) {
                // If WASAPI has fallen back to offline mode, keep the same
                // engine callback running so GUI keyboard/MIDI events still
                // advance the synth and update meters (output remains silent).
                if (audio_.canProcessOffline())
                    processOfflineBlock(offlineLeft.data(), offlineRight.data(),
                                        offlineLeft.size());

                // MainComponent is owned by the UI thread. Audio-thread state
                // reaches it only through atomics and the visual SPSC queue.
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
    const InstrumentProfile& profile() const noexcept {
        const auto* current = publishedProfile_.load(std::memory_order_acquire);
        if (current) return *current;
        static const InstrumentProfile emptyProfile{};
        return emptyProfile;
    }

    void processOfflineBlock(float* left, float* right, size_t n) {
        audio_.processOffline(left, right, n);
    }

private:
    std::string deviceName_(const std::vector<GuiDeviceOption>& options,
                            const std::string& id,
                            const std::string& fallback) const {
        const auto found = std::find_if(options.begin(), options.end(),
            [&id](const GuiDeviceOption& item) { return item.id == id; });
        return found != options.end() ? found->name : fallback;
    }

    static std::string audioRateName_(int sampleRate) {
        if (sampleRate > 0 && sampleRate % 1000 == 0)
            return std::to_string(sampleRate / 1000) + " kHz";
        if (sampleRate > 0 && sampleRate % 100 == 0)
            return std::to_string(sampleRate / 1000) + "." +
                   std::to_string((sampleRate % 1000) / 100) + " kHz";
        return std::to_string(sampleRate) + " Hz";
    }

    const AudioDeviceInfo* audioEndpointInfoFor_(
        const std::string& deviceId) const noexcept {
        if (deviceId == "default") {
            const auto found = std::find_if(
                audioEndpointInfo_.begin(), audioEndpointInfo_.end(),
                [](const AudioDeviceInfo& item) { return item.isDefault; });
            return found == audioEndpointInfo_.end() ? nullptr : &*found;
        }
        const auto found = std::find_if(
            audioEndpointInfo_.begin(), audioEndpointInfo_.end(),
            [&deviceId](const AudioDeviceInfo& item) {
                return item.id == deviceId;
            });
        return found == audioEndpointInfo_.end() ? nullptr : &*found;
    }

    const std::vector<int>& supportedSampleRates_(
        const std::string& deviceId, bool exclusiveMode) const noexcept {
        static const std::vector<int> noRates;
        const auto* endpoint = audioEndpointInfoFor_(deviceId);
        if (!endpoint)
            return noRates;
        return endpoint->sampleRatesForMode(exclusiveMode);
    }

    static int closestSupportedSampleRate_(
        const std::vector<int>& supportedRates, int preferredRate) noexcept {
        if (supportedRates.empty())
            return preferredRate;
        if (std::find(supportedRates.begin(), supportedRates.end(),
                      preferredRate) != supportedRates.end())
            return preferredRate;
        if (std::find(supportedRates.begin(), supportedRates.end(), 48000) !=
            supportedRates.end())
            return 48000;
        return *std::min_element(
            supportedRates.begin(), supportedRates.end(),
            [preferredRate](int left, int right) {
                return std::abs(static_cast<long long>(left) - preferredRate) <
                       std::abs(static_cast<long long>(right) - preferredRate);
            });
    }

    void refreshAudioSampleRateChoices_() {
        gui_.audioSampleRateChoices.clear();
        const auto& rates = supportedSampleRates_(
            audioSettings_.deviceId, audioSettings_.exclusiveMode);
        for (const int rate : rates) {
            gui_.audioSampleRateChoices.push_back({
                std::to_string(rate), audioRateName_(rate),
                rate == audioSettings_.sampleRate
            });
        }

        // Preserve the displayed setting when no endpoint is currently
        // discoverable (for example, a disconnected device). The menu then
        // exposes only that retained value rather than claiming unsupported
        // common rates are available.
        const std::string currentRateId =
            std::to_string(audioSettings_.sampleRate);
        const bool currentRateListed = std::any_of(
            gui_.audioSampleRateChoices.begin(),
            gui_.audioSampleRateChoices.end(),
            [&currentRateId](const GuiDeviceOption& option) {
                return option.id == currentRateId;
            });
        if (!currentRateListed && audioSettings_.sampleRate >= 8000 &&
            audioSettings_.sampleRate <= 384000) {
            const std::string statusSuffix = audio_.isHardwareActive()
                ? " (active)"
                : " (unverified)";
            gui_.audioSampleRateChoices.push_back({
                currentRateId,
                audioRateName_(audioSettings_.sampleRate) + statusSuffix,
                true
            });
        }
    }

    void updateAudioSettingsUi_() {
        gui_.selectedAudioDeviceId = audioSettings_.deviceId;
        gui_.selectedAudioDriverId =
            audioSettings_.exclusiveMode ? "exclusive" : "shared";
        gui_.selectedAudioSampleRateId =
            std::to_string(audioSettings_.sampleRate);
        refreshAudioSampleRateChoices_();
        gui_.selectedAudioBufferSizeId =
            std::to_string(audioSettings_.bufferSize);
        gui_.audioDriverName = audioSettings_.exclusiveMode
            ? "WASAPI Exclusive" : "WASAPI Shared";
        gui_.audioSampleRateName = audioRateName_(audioSettings_.sampleRate);
        gui_.audioBufferSizeName =
            std::to_string(audioSettings_.bufferSize) + " frames";

        if (audio_.isHardwareActive()) {
            std::string activeName = deviceName_(
                gui_.audioDeviceChoices, audioSettings_.deviceId,
                "WASAPI output active");
            if (audioSettings_.deviceId == "default") {
                const auto activeDefault = std::find_if(
                    audioEndpointInfo_.begin(), audioEndpointInfo_.end(),
                    [](const AudioDeviceInfo& device) { return device.isDefault; });
                if (activeDefault != audioEndpointInfo_.end())
                    activeName = activeDefault->name;
            }
            gui_.audioDeviceName = std::move(activeName);

            const int actualRate = audio_.getActualSampleRate();
            const int actualFrames = audio_.getActualBufferSize();
            gui_.audioConfigurationStatus =
                "Active: " + audioRateName_(actualRate) + " / " +
                std::to_string(actualFrames) + " frames";
            if (actualRate != audioSettings_.sampleRate ||
                actualFrames != audioSettings_.bufferSize) {
                gui_.audioConfigurationStatus +=
                    " (device period/format adjusted)";
            }
        } else {
            gui_.audioDeviceName = "Offline render (no active WASAPI output)";
            gui_.audioConfigurationStatus =
                "No active hardware output; settings are retained for retry.";
        }
    }

    void applyAudioSettings_(const AudioSettings& requested,
                             const std::string& changeDescription) {
        const AudioSettings previous = audioSettings_;
        const bool endpointOrModeChanged =
            requested.deviceId != previous.deviceId ||
            requested.exclusiveMode != previous.exclusiveMode;
        if (requested.deviceId == previous.deviceId &&
            requested.sampleRate == previous.sampleRate &&
            requested.bufferSize == previous.bufferSize &&
            requested.exclusiveMode == previous.exclusiveMode)
            return;

        gui_.statusText = "Applying audio settings...";
        gui_.allNotesOffVisual();
        audio_.shutdown();
        voiceManager_.allNotesOff();
        voiceManager_.setSustainPedal(0.0f);

        bool applied = false;
        try {
            audio_.initialize(requested, audioCallback_, audioFormatCallback_);
            applied = audio_.isHardwareActive();
        } catch (...) {
            applied = false;
        }

        if (applied) {
            audioSettings_ = requested;
            if (endpointOrModeChanged)
                audioEndpointInfo_ = audio_.enumerateDevices();
            updateAudioSettingsUi_();
            gui_.statusText = changeDescription + " applied";
            gui_.measurement().addLog(
                "[Audio] " + changeDescription + " | " +
                gui_.audioConfigurationStatus);
            return;
        }

        // Reject unsupported sample rates/periods without leaving the user in
        // a silent state. Restore the last working endpoint and format.
        audio_.shutdown();
        bool restored = false;
        try {
            audio_.initialize(previous, audioCallback_, audioFormatCallback_);
            restored = audio_.isHardwareActive();
        } catch (...) {
            restored = false;
        }
        audioSettings_ = previous;
        if (endpointOrModeChanged)
            audioEndpointInfo_ = audio_.enumerateDevices();
        updateAudioSettingsUi_();

        if (restored) {
            gui_.statusText =
                changeDescription + " unavailable; previous settings restored";
            gui_.audioConfigurationStatus =
                "Requested settings were not accepted. " +
                gui_.audioConfigurationStatus;
        } else {
            gui_.statusText =
                changeDescription + " failed; audio output is offline";
        }
        gui_.measurement().addLog(
            "[Audio] " + gui_.statusText + " | " +
            gui_.audioConfigurationStatus);
    }

    void selectAudioOutputDevice_(const std::string& deviceId) {
        if (deviceId.empty())
            return;
        AudioSettings requested = audioSettings_;
        requested.deviceId = deviceId;
        requested.sampleRate = closestSupportedSampleRate_(
            supportedSampleRates_(requested.deviceId, requested.exclusiveMode),
            requested.sampleRate);
        applyAudioSettings_(requested, "Audio output device");
    }

    void selectAudioDriver_(const std::string& driverId) {
        if (driverId != "shared" && driverId != "exclusive")
            return;
        AudioSettings requested = audioSettings_;
        requested.exclusiveMode = driverId == "exclusive";
        requested.sampleRate = closestSupportedSampleRate_(
            supportedSampleRates_(requested.deviceId, requested.exclusiveMode),
            requested.sampleRate);
        applyAudioSettings_(requested,
            requested.exclusiveMode ? "WASAPI Exclusive" : "WASAPI Shared");
    }

    void selectAudioSampleRate_(const std::string& sampleRateId) {
        try {
            const int sampleRate = std::stoi(sampleRateId);
            if (sampleRate < 8000 || sampleRate > 384000)
                return;
            const auto& supportedRates = supportedSampleRates_(
                audioSettings_.deviceId, audioSettings_.exclusiveMode);
            if (!supportedRates.empty() &&
                std::find(supportedRates.begin(), supportedRates.end(),
                          sampleRate) == supportedRates.end())
                return;
            AudioSettings requested = audioSettings_;
            requested.sampleRate = sampleRate;
            applyAudioSettings_(requested, "Sample rate " + audioRateName_(sampleRate));
        } catch (...) {
        }
    }

    void selectAudioBufferSize_(const std::string& bufferSizeId) {
        try {
            const int bufferSize = std::stoi(bufferSizeId);
            if (bufferSize < 16 || bufferSize > 65536)
                return;
            AudioSettings requested = audioSettings_;
            requested.bufferSize = bufferSize;
            applyAudioSettings_(requested,
                "Buffer size " + std::to_string(bufferSize));
        } catch (...) {
        }
    }

    void selectMidiInputDevice_(const std::string& deviceId) {
        if (deviceId.empty() || deviceId == gui_.selectedMidiDeviceId)
            return;

        // A MIDI device change must not leave notes held by the previous port.
        RtMessage panic;
        panic.type = RtMessageType::AllNotesOff;
        pushUiMessage(panic);

        bool opened = true;
        if (deviceId == "none") {
            midi_.close();
            gui_.midiDeviceName = "No MIDI Input";
        } else {
            opened = midi_.open(deviceId);
            gui_.midiDeviceName = deviceName_(
                gui_.midiDeviceChoices, deviceId,
                opened ? "MIDI Input" : "MIDI Input unavailable");
            if (!opened)
                gui_.midiDeviceName += " (unavailable)";
        }

        gui_.selectedMidiDeviceId = opened ? deviceId : "none";
        gui_.statusText = opened ? "MIDI input changed"
                                 : "Could not open selected MIDI input";
    }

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

    std::shared_ptr<InstrumentProfile> profileOwner_; // audio-thread owned after start
    std::vector<std::shared_ptr<InstrumentProfile>> profileHistory_; // pins all published profiles
    std::atomic<const InstrumentProfile*> publishedProfile_{nullptr};
    const InstrumentProfile* lastUiProfile_ = nullptr;
    SpscQueue<std::shared_ptr<InstrumentProfile>, 4> profileQueue_;
    SpscQueue<MeasurementUiMessage, 64> measurementUiQueue_;
    std::thread measurementThread_;

    std::filesystem::path executableDirectory_() const {
#ifdef _WIN32
        std::vector<wchar_t> buffer(32768, L'\\0');
        const DWORD length = GetModuleFileNameW(
            nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length > 0 && length < buffer.size())
            return std::filesystem::path(
                std::wstring(buffer.data(), static_cast<size_t>(length))).parent_path();
#endif
        return std::filesystem::current_path();
    }

    static std::string pathToUtf8_(const std::filesystem::path& path) {
        const auto value = path.u8string();
        return std::string(reinterpret_cast<const char*>(value.data()), value.size());
    }

    void initializePresetLibrary_() {
#ifdef _WIN32
        PWSTR localAppData = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(
                FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) &&
            localAppData) {
            presetDirectory_ = std::filesystem::path(localAppData) /
                               L"ASFI" / L"Presets";
            CoTaskMemFree(localAppData);
        }
#endif
        if (presetDirectory_.empty()) {
            const char* local = std::getenv("LOCALAPPDATA");
            presetDirectory_ = local && *local
                ? std::filesystem::u8path(local) / "ASFI" / "Presets"
                : std::filesystem::current_path() / "ASFI-Presets";
        }

        std::error_code error;
        std::filesystem::create_directories(presetDirectory_, error);
        if (error) {
            gui_.setPresetStatus("Cannot create preset folder: " + error.message());
            return;
        }
        initializeMeasurementResultDirectory_();

        // Factory presets are copied once into the user's writable data folder.
        // The marker intentionally survives preset deletion, so deleted factory
        // presets are not silently restored on the next launch.
        const auto factoryDirectory = executableDirectory_() / L"FactoryPresets";
        const auto installedMarker = presetDirectory_ / L".factory-presets-installed";
        if (std::filesystem::is_directory(factoryDirectory, error) &&
            !std::filesystem::exists(installedMarker, error)) {
            bool factoryCopyComplete = true;
            for (std::filesystem::directory_iterator it(factoryDirectory, error), end;
                 !error && it != end; it.increment(error)) {
                if (!it->is_regular_file(error) ||
                    it->path().extension() != L".sfsp")
                    continue;
                const auto destination = presetDirectory_ / it->path().filename();
                std::filesystem::copy_file(
                    it->path(), destination,
                    std::filesystem::copy_options::skip_existing, error);
                if (error) {
                    factoryCopyComplete = false;
                    error.clear();
                    continue;
                }
            }
            if (factoryCopyComplete) {
                std::ofstream marker(installedMarker, std::ios::binary);
                if (marker)
                    marker << "Factory presets copied once. User deletions are permanent.\n";
            }
        }
        refreshPresetEntries_();
    }

    void initializeMeasurementResultDirectory_() {
        auto& state = gui_.measurement();
        std::filesystem::path directory = presetDirectory_;
        const auto preferenceFile =
            presetDirectory_.parent_path() / L"measurement-output-directory.txt";
        std::ifstream preference(preferenceFile, std::ios::binary);
        std::string savedPath;
        if (preference && std::getline(preference, savedPath) &&
            !savedPath.empty()) {
            const auto candidate = std::filesystem::u8path(savedPath);
            std::error_code error;
            if (std::filesystem::is_directory(candidate, error))
                directory = candidate;
        }

        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            directory = presetDirectory_;
            error.clear();
        }
        state.resultDirectory = pathToUtf8_(directory.lexically_normal());
    }

    void setMeasurementResultDirectory_(const std::string& selectedPath) {
        if (measuring_.load(std::memory_order_acquire)) {
            gui_.measurement().statusMessage =
                "The measurement output folder cannot change during analysis.";
            gui_.statusText = gui_.measurement().statusMessage;
            return;
        }

        std::error_code error;
        auto directory = std::filesystem::u8path(selectedPath);
        if (selectedPath.empty() ||
            !std::filesystem::is_directory(directory, error)) {
            gui_.measurement().statusMessage =
                "The selected measurement output folder is not available.";
            gui_.statusText = gui_.measurement().statusMessage;
            return;
        }
        directory = std::filesystem::absolute(directory, error);
        if (error)
            directory = std::filesystem::u8path(selectedPath);
        directory = directory.lexically_normal();

        auto& state = gui_.measurement();
        state.resultDirectory = pathToUtf8_(directory);
        const auto preferenceFile =
            presetDirectory_.parent_path() / L"measurement-output-directory.txt";
        std::ofstream preference(preferenceFile, std::ios::binary | std::ios::trunc);
        if (preference) {
            preference << state.resultDirectory << "\n";
            state.addLog("Measurement output directory saved: " +
                         state.resultDirectory);
            state.statusMessage = "Measurement output folder selected.";
        } else {
            state.addLog("WARNING: Could not persist the measurement output folder preference.");
            state.statusMessage =
                "Output folder selected for this session; preference could not be saved.";
        }
        refreshPresetEntries_();
        gui_.statusText = state.statusMessage;
    }

    void refreshPresetEntries_() {
        auto& browser = gui_.presets();
        browser.presets.clear();
        browser.presets.push_back(
            {"Default Acoustic Piano", "Factory", "", false, true});

        std::vector<std::filesystem::path> searchDirectories{presetDirectory_};
        const auto outputDirectory =
            std::filesystem::u8path(gui_.measurement().resultDirectory);
        if (!gui_.measurement().resultDirectory.empty() &&
            outputDirectory.lexically_normal() != presetDirectory_.lexically_normal())
            searchDirectories.push_back(outputDirectory);

        std::vector<std::string> seenPaths;
        for (const auto& directory : searchDirectories) {
            std::error_code error;
            if (!std::filesystem::is_directory(directory, error))
                continue;
            for (std::filesystem::directory_iterator it(directory, error), end;
                 !error && it != end; it.increment(error)) {
                if (error)
                    break;
                if (!it->is_regular_file(error) ||
                    it->path().extension() != L".sfsp")
                    continue;
                const auto fullPath = it->path().lexically_normal();
                const std::string encodedPath = pathToUtf8_(fullPath);
                if (std::find(seenPaths.begin(), seenPaths.end(), encodedPath) !=
                    seenPaths.end())
                    continue;
                seenPaths.push_back(encodedPath);
                const auto stem = fullPath.stem().u8string();
                const std::string name(
                    reinterpret_cast<const char*>(stem.data()), stem.size());
                browser.presets.push_back({
                    name, "Measured instrument", encodedPath, false, false});
            }
        }
        std::sort(browser.presets.begin() + 1, browser.presets.end(),
            [](const PresetEntry& a, const PresetEntry& b) {
                if (a.name != b.name)
                    return a.name < b.name;
                return a.path < b.path;
            });
        if (browser.selectedIndex < 0 ||
            browser.selectedIndex >= static_cast<int>(browser.presets.size()))
            browser.selectedIndex = 0;
        browser.statusMessage = std::to_string(browser.presets.size() - 1) +
            " saved preset(s) | " + pathToUtf8_(presetDirectory_) +
            " | output: " + gui_.measurement().resultDirectory;
    }

    MeasurementTarget resolveMeasurementTarget_(const std::string& selectedPath) const {
        MeasurementTarget target;
        target.sampleDirectory = selectedPath;
        target.profileName = "Measured Instrument";

        std::vector<std::filesystem::path> roots;
        const auto selected = std::filesystem::u8path(selectedPath);
        roots.push_back(selected);
        if (!selected.empty())
            roots.push_back(selected.parent_path());

        std::error_code error;
        for (const auto& root : roots) {
            if (std::filesystem::is_regular_file(root, error)) {
                const auto filename = root.filename().u8string();
                const std::string name(
                    reinterpret_cast<const char*>(filename.data()), filename.size());
                if (name == "Grand Piano, Kawai.sfz") {
                    const auto sampleDir = root.parent_path() / L"Grand Piano, Kawai";
                    if (std::filesystem::is_directory(sampleDir, error)) {
                        target.sfzFile = pathToUtf8_(root);
                        target.sampleDirectory = pathToUtf8_(sampleDir);
                        target.profileName = "VCSL Kawai Grand";
                        target.isVcslKawai = true;
                        return target;
                    }
                }
            }
            if (!std::filesystem::is_directory(root, error)) {
                error.clear();
                continue;
            }
            std::filesystem::recursive_directory_iterator it(
                root, std::filesystem::directory_options::skip_permission_denied,
                error), end;
            for (; !error && it != end; it.increment(error)) {
                if (!it->is_regular_file(error) ||
                    it->path().filename() != L"Grand Piano, Kawai.sfz")
                    continue;
                const auto sfz = it->path();
                const auto sampleDir = sfz.parent_path() / L"Grand Piano, Kawai";
                if (!std::filesystem::is_directory(sampleDir, error)) {
                    error.clear();
                    continue;
                }
                target.sfzFile = pathToUtf8_(sfz);
                target.sampleDirectory = pathToUtf8_(sampleDir);
                target.profileName = "VCSL Kawai Grand";
                target.isVcslKawai = true;
                return target;
            }
            error.clear();
        }

        const auto leaf = selected.filename().u8string();
        target.profileName = leaf.empty()
            ? "Measured Instrument"
            : std::string(reinterpret_cast<const char*>(leaf.data()), leaf.size());
        return target;
    }

    std::string browserPathForProfile_(const std::string& name) const {
        for (const auto& entry : gui_.presets().presets) {
            if (entry.name == name)
                return entry.path;
        }
        return pathToUtf8_(presetDirectory_);
    }

    MeasurementSaveResult saveMeasuredResults_(
        const InstrumentProfile& profile,
        const std::filesystem::path& outputDirectory,
        const std::string& sourceDirectory,
        const std::string& engineReport,
        const std::vector<std::string>& pitchDiagnostics) {
        MeasurementSaveResult result;
        std::lock_guard<std::mutex> lock(presetFileMutex_);
        std::error_code error;
        std::filesystem::create_directories(outputDirectory, error);
        if (error) {
            result.error = "Cannot create output folder: " + error.message();
            return result;
        }

        std::string filename = profile.name;
        for (char& ch : filename) {
            if (ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
                ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*')
                ch = '_';
        }
        if (filename.empty() || filename == "." || filename == "..")
            filename = "Measured Instrument";

        int suffix = 1;
        for (;;) {
            const std::string stem = suffix == 1
                ? filename : filename + " (" + std::to_string(suffix) + ")";
            const auto profilePath = outputDirectory /
                std::filesystem::u8path(stem + ".sfsp");
            auto reportPath = outputDirectory /
                std::filesystem::u8path(stem + ".txt");
            const bool profileExists =
                std::filesystem::exists(profilePath, error);
            if (error) {
                result.error = "Cannot inspect output folder: " + error.message();
                return result;
            }
            const bool reportExists =
                std::filesystem::exists(reportPath, error);
            if (error) {
                result.error = "Cannot inspect output folder: " + error.message();
                return result;
            }
            if (!profileExists && !reportExists) {
                result.profilePath = profilePath;
                result.reportPath = reportPath;
                break;
            }
            ++suffix;
        }

        if (!saveInstrumentProfile(profile, pathToUtf8_(result.profilePath))) {
            result.error = "Measured profile could not be written.";
            result.profilePath.clear();
            result.reportPath.clear();
            return result;
        }

        std::ofstream report(result.reportPath, std::ios::binary | std::ios::trunc);
        if (!report) {
            result.reportError = "Companion text report could not be written.";
            result.reportPath.clear();
            return result;
        }
        report << "ASFI MEASUREMENT REPORT\r\n"
               << "Profile: " << profile.name << "\r\n"
               << "Manufacturer: " << profile.manufacturer << "\r\n"
               << "Model: " << profile.model << "\r\n"
               << "Source directory: " << sourceDirectory << "\r\n"
               << "Overall confidence: " << profile.overallConfidence << "\r\n"
               << "Profile sample rate: " << profile.sampleRateUsed << " Hz\r\n"
               << "\r\n=== SFZ VELOCITY PITCH DIAGNOSTICS ===\r\n";
        if (pitchDiagnostics.empty())
            report << "No SFZ velocity pitch warnings were emitted.\r\n";
        else
            for (const auto& line : pitchDiagnostics)
                report << line << "\r\n";
        report << "\r\n=== MEASUREMENT ENGINE REPORT ===\r\n"
               << engineReport << "\r\n";
        report.flush();
        if (!report.good()) {
            result.reportError = "Text report write failed.";
            std::error_code removeError;
            std::filesystem::remove(result.reportPath, removeError);
            result.reportPath.clear();
        }
        return result;
    }

    void loadPreset_(int index) {
        auto& browser = gui_.presets();
        if (measuring_.load(std::memory_order_acquire)) {
            browser.statusMessage = "Preset loading is disabled during measurement.";
            return;
        }
        if (index < 0 || index >= static_cast<int>(browser.presets.size()))
            return;

        const auto& entry = browser.presets[static_cast<size_t>(index)];
        std::shared_ptr<InstrumentProfile> next;
        if (entry.isBuiltin) {
            next = std::shared_ptr<InstrumentProfile>(
                createDefaultPianoProfileStorage());
        } else {
            next = std::make_shared<InstrumentProfile>();
            if (!loadInstrumentProfile(*next, entry.path)) {
                browser.statusMessage = "Could not load preset: " + entry.name;
                gui_.statusText = browser.statusMessage;
                return;
            }
        }

        if (!next || !profileQueue_.tryPush(next)) {
            browser.statusMessage = "Preset switch queue is busy; retry.";
            gui_.statusText = browser.statusMessage;
            return;
        }
        profileHistory_.push_back(std::move(next));
        browser.selectedIndex = index;
        browser.statusMessage = "Loading preset: " + entry.name;
        gui_.statusText = browser.statusMessage;
    }

    void deletePreset_(int index) {
        auto& browser = gui_.presets();
        if (index < 0 || index >= static_cast<int>(browser.presets.size()))
            return;
        const auto entry = browser.presets[static_cast<size_t>(index)];
        if (!isPresetDeletable(entry)) {
            browser.statusMessage = "The built-in default profile cannot be deleted.";
            gui_.statusText = browser.statusMessage;
            return;
        }

        std::error_code error;
        bool removed = false;
        {
            // Serialize deletion with a background measurement save. If the
            // user deletes a preset while it is being regenerated, the save
            // completes first and the explicit delete wins.
            std::lock_guard<std::mutex> lock(presetFileMutex_);
            removed = std::filesystem::remove(
                std::filesystem::u8path(entry.path), error);
        }
        if (!removed || error) {
            browser.statusMessage = "Preset deletion failed: " +
                (error ? error.message() : entry.name);
            gui_.statusText = browser.statusMessage;
            return;
        }

        refreshPresetEntries_();
        browser.selectedIndex = 0;
        browser.statusMessage = "Deleted preset: " + entry.name;
        gui_.statusText = browser.statusMessage;
        gui_.measurement().addLog("Preset deleted: " + entry.name);
    }

    void applyPendingProfile_() {
        std::shared_ptr<InstrumentProfile> nextProfile;
        while (profileQueue_.tryPop(nextProfile)) {
            profileOwner_ = std::move(nextProfile);
            voiceManager_.setProfile(profileOwner_.get());
            publishedProfile_.store(profileOwner_.get(), std::memory_order_release);
        }
    }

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
        case RtMessageType::PitchBend:
            voiceManager_.setPitchBend(msg.value);
            break;
        case RtMessageType::Param:
            if (msg.paramId == 0) {
                voiceManager_.setMasterGain(msg.value);
            } else if (msg.paramId == 1) {
                voiceManager_.setBrightness(msg.value);
            } else if (msg.paramId == 2) {
                reverb_.setMix(msg.value);
            } else if (msg.paramId >= 3 && msg.paramId <= 6) {
                MicBlendSettings blend = voiceManager_.micBlend();
                if (msg.paramId == 3) blend.close = msg.value;
                else if (msg.paramId == 4) blend.player = msg.value;
                else if (msg.paramId == 5) blend.room = msg.value;
                else blend.ambient = msg.value;
                blend.normalize();
                voiceManager_.setMicBlend(blend);
            } else if (msg.paramId == 7) {
                const size_t voices = static_cast<size_t>(clamp(
                    msg.value, 1.0f, static_cast<float>(kMaxPolyphony)));
                voiceManager_.setMaxVoices(voices);
            } else if (msg.paramId == 8) {
                voiceManager_.setAttackScale(msg.value / 0.005f);
            } else if (msg.paramId == 9) {
                voiceManager_.setDecayTimeScale(msg.value / 2.0f);
            } else if (msg.paramId == 10) {
                voiceManager_.setReleaseScale(msg.value / 0.12f);
            } else if (msg.paramId == 11) {
                voiceManager_.setInharmonicityScale(msg.value);
            } else if (msg.paramId == 12) {
                voiceManager_.setDetuneCents(msg.value);
            } else if (msg.paramId == 13) {
                voiceManager_.setResonanceScale(msg.value / 0.35f);
            } else if (msg.paramId == 14) {
                voiceManager_.setSympatheticGain(msg.value / 0.35f);
            } else if (msg.paramId == 15) {
                voiceManager_.setHammerNoiseGain(msg.value / 0.4f);
            } else if (msg.paramId == 16) {
                voiceManager_.setMechanicalNoiseGain(msg.value / 0.3f);
            } else if (msg.paramId == 17) {
                voiceManager_.setStereoWidth(msg.value);
            }
            break;
        default:
            break;
        }
    }

    void drainMidiQueue() {
        RtMessage msg;
        const bool midiOverflow =
            midiQueueOverflowed_.exchange(false, std::memory_order_acq_rel);
        const bool uiOverflow =
            uiQueueOverflowed_.exchange(false, std::memory_order_acq_rel);

        if (midiOverflow || uiOverflow) {
            // A lost Note Off or sustain transition makes the held-note state
            // unknowable. Drop pending commands and enter a safe all-sounds-off
            // state instead of leaving a note hanging indefinitely.
            while (midiQueue_.tryPop(msg)) {}
            while (uiQueue_.tryPop(msg)) {}
            voiceManager_.allNotesOff();
            voiceManager_.setSustainPedal(0.0f);

            visualResetRequested_.store(true, std::memory_order_release);
            return;
        }

        while (midiQueue_.tryPop(msg))
            applyRtMessage_(msg);
        while (uiQueue_.tryPop(msg))
            applyRtMessage_(msg);
    }

    bool pushMidi(const RtMessage& msg) noexcept {
        if (midiQueue_.tryPush(msg))
            return true;
        midiQueueOverflowed_.store(true, std::memory_order_release);
        return false;
    }

    bool pushUiMessage(const RtMessage& msg) noexcept {
        if (uiQueue_.tryPush(msg))
            return true;
        uiQueueOverflowed_.store(true, std::memory_order_release);
        return false;
    }

    void updateGuiFromAudio_() {
        // When no hardware stream is active, the UI thread is the sole
        // consumer of profile handoff messages (the audio callback is absent).
        if (audio_.canProcessOffline())
            applyPendingProfile_();

        const auto* published = publishedProfile_.load(std::memory_order_acquire);
        if (published && published != lastUiProfile_) {
            gui_.setCurrentProfileName(published->name);
            lastUiProfile_ = published;
        }

        MeasurementUiMessage measurementMessage;
        while (measurementUiQueue_.tryPop(measurementMessage)) {
            auto& state = gui_.measurement();
            // The measurement worker is the SPSC queue producer. Append the
            // diagnostic lines only here, on the UI thread, so the log view
            // and its scroll/selection state have a single owner.
            for (const auto& diagnostic : measurementMessage.pitchDiagnostics)
                state.addLog(diagnostic);
            if (measurementMessage.profile) {
                auto measuredProfile = measurementMessage.profile;
                profileHistory_.push_back(measuredProfile);
                refreshPresetEntries_();
                const std::string profileName = measuredProfile->name;
                if (profileQueue_.tryPush(measuredProfile)) {
                    state.addLog("Measured profile activated: " + profileName);
                    if (!measurementMessage.savedProfilePath.empty())
                        state.addLog("Measured profile saved: " +
                                     measurementMessage.savedProfilePath);
                    if (!measurementMessage.savedReportPath.empty())
                        state.addLog("Measurement report saved: " +
                                     measurementMessage.savedReportPath);
                    auto& entries = gui_.presets().presets;
                    bool savedEntryFound = false;
                    for (size_t index = 0; index < entries.size(); ++index) {
                        if ((!measurementMessage.savedProfilePath.empty() &&
                             entries[index].path == measurementMessage.savedProfilePath) ||
                            (measurementMessage.savedProfilePath.empty() &&
                             entries[index].name == profileName)) {
                            gui_.presets().selectedIndex = static_cast<int>(index);
                            savedEntryFound = true;
                            break;
                        }
                    }
                    // Keep the newly saved profile visible even if the output
                    // folder was changed again before this queued UI message
                    // was processed.
                    if (!savedEntryFound &&
                        !measurementMessage.savedProfilePath.empty()) {
                        gui_.addPreset({profileName, "Measured instrument",
                            measurementMessage.savedProfilePath, false, false});
                        gui_.presets().selectedIndex =
                            static_cast<int>(gui_.presets().presets.size() - 1);
                    }
                } else {
                    measurementMessage.status =
                        "Measurement saved, but profile activation queue is busy.";
                    measurementMessage.progress.detail = measurementMessage.status;
                }
            }
            const auto& progress = measurementMessage.progress;
            state.lastProgressAt = std::chrono::steady_clock::now();
            state.lastProgressWatchdogLogAt = state.lastProgressAt;
            state.hasProgressTimestamp = true;
            state.progress = progress.overallProgress;
            state.stageMessage = progress.stage.empty()
                ? "Analyzing" : progress.stage;
            state.detailMessage = progress.detail.empty()
                ? measurementMessage.status : progress.detail;
            state.statusMessage = state.detailMessage;
            state.stageCompleted = progress.completed;
            state.stageTotal = progress.total;
            state.activeWorkers = progress.activeWorkers;
            state.keysCompleted = progress.keysCompleted;

            // Preserve stage and 10% milestone entries, with a short
            // heartbeat so long-running stages remain visibly active.
            if (state.shouldAppendProgressLog(
                    state.stageMessage, progress.overallProgress,
                    state.lastProgressAt)) {
                std::string entry = "[" + state.stageMessage + "]";
                if (!state.detailMessage.empty())
                    entry += " " + state.detailMessage;
                if (progress.total > 0)
                    entry += " (" + std::to_string(progress.completed) +
                             "/" + std::to_string(progress.total) + ")";
                if (progress.activeWorkers > 0)
                    entry += " | workers=" +
                             std::to_string(progress.activeWorkers);
                state.addLog(entry);
            }

            state.phase = measurementMessage.complete
                ? (progress.overallProgress >= 1.0f
                    ? MeasurementStudioState::Phase::Done
                    : measurementMessage.cancelled
                        ? MeasurementStudioState::Phase::Cancelled
                        : MeasurementStudioState::Phase::Error)
                : MeasurementStudioState::Phase::Analyzing;
            if (measurementMessage.complete)
                gui_.statusText = measurementMessage.status;
        }

        // A progress callback can be absent while a scan or decoder is blocked.
        // Report the quiet interval explicitly instead of implying that the
        // worker is idle or that a hardware audio underrun occurred.
        auto& measurementState = gui_.measurement();
        const auto monitorNow = std::chrono::steady_clock::now();
        if (measuring_.load(std::memory_order_acquire) &&
            measurementState.hasProgressTimestamp &&
            monitorNow - measurementState.lastProgressAt >=
                std::chrono::seconds(5) &&
            monitorNow - measurementState.lastProgressWatchdogLogAt >=
                std::chrono::seconds(5)) {
            const auto quietSeconds =
                std::chrono::duration_cast<std::chrono::seconds>(
                    monitorNow - measurementState.lastProgressAt).count();
            std::string monitorEntry =
                "[Measurement monitor] No progress callback for " +
                std::to_string(quietSeconds) + " s";
            if (!measurementState.stageMessage.empty())
                monitorEntry += " | stage: " +
                                measurementState.stageMessage;
            if (measurementState.stageTotal > 0)
                monitorEntry += " | items: " +
                    std::to_string(measurementState.stageCompleted) + "/" +
                    std::to_string(measurementState.stageTotal);
            if (!measurementState.detailMessage.empty())
                monitorEntry += " | last detail: " +
                                measurementState.detailMessage;
            measurementState.addLog(monitorEntry);
            measurementState.lastProgressWatchdogLogAt = monitorNow;
        }

        gui_.updateOutputMeter(outputPeakLeft_.load(std::memory_order_relaxed),
                               outputPeakRight_.load(std::memory_order_relaxed));
        gui_.activeVoices = activeVoiceCount_.load(std::memory_order_relaxed);
        gui_.cpuUsage = audioCpuLoad_.load(std::memory_order_relaxed);
        gui_.updateCpuMeter(gui_.cpuUsage);

        const AudioPerformanceSnapshot audioStats =
            audio_.getPerformanceSnapshot();
        gui_.audioCallbackCount = audioStats.callbackCount;
        gui_.audioCallbackExceptions = audioStats.callbackExceptions;
        gui_.audioRenderDeadlineMisses = audioStats.renderDeadlineMisses;
        gui_.audioCallbackDeadlineMisses = audioStats.callbackDeadlineMisses;
        gui_.audioNoFramesWakeups = audioStats.noFramesAvailableWakeups;
        gui_.audioGetBufferFailures = audioStats.getBufferFailures;
        gui_.audioReleaseBufferFailures = audioStats.releaseBufferFailures;
        gui_.audioFramesAvailable = audioStats.lastFramesAvailable;
        gui_.audioPaddingFrames = audioStats.lastPaddingFrames;
        gui_.audioSampleRate = audio_.getActualSampleRate();
        gui_.audioBufferSize = audio_.getActualBufferSize();
        gui_.audioBudgetMs = audioStats.lastBudgetMs;
        gui_.audioRenderMs = audioStats.lastRenderMs;
        gui_.audioMaxRenderMs = audioStats.maxRenderMs;
        gui_.audioCallbackMs = audioStats.lastCallbackMs;
        gui_.audioMaxCallbackMs = audioStats.maxCallbackMs;
        gui_.audioRenderLoad = audioStats.lastRenderLoad;
        gui_.audioCallbackLoad = audioStats.lastCallbackLoad;

        const ParallelRenderTimingSnapshot parallelStats =
            voiceManager_.parallelRenderTiming();
        gui_.audioParallelDispatchCount = parallelStats.dispatchCount;
        gui_.audioParallelLastWaitNs = parallelStats.lastWorkerWaitNanoseconds;
        gui_.audioParallelMaxWaitNs = parallelStats.maxWorkerWaitNanoseconds;
        gui_.audioParallelLastDispatchNs = parallelStats.lastDispatchNanoseconds;
        gui_.audioParallelMaxDispatchNs = parallelStats.maxDispatchNanoseconds;
        gui_.audioParallelWorkerCount = parallelStats.workerCount;
        appendAudioDiagnosticsCsv_(audioStats, parallelStats);

        RtMessage visual;
        if (visualResetRequested_.exchange(false, std::memory_order_acq_rel)) {
            gui_.allNotesOffVisual();
            // Discard stale visual events queued before the panic reset.
            while (visualQueue_.tryPop(visual)) {}
        }
        while (visualQueue_.tryPop(visual)) {
            if (visual.type == RtMessageType::NoteOn)
                gui_.noteOnVisual(visual.note, visual.value);
            else if (visual.type == RtMessageType::NoteOff)
                gui_.noteOffVisual(visual.note);
        }
    }

    void appendAudioDiagnosticsCsv_(
        const AudioPerformanceSnapshot& audioStats,
        const ParallelRenderTimingSnapshot& parallelStats) {
#ifdef _WIN32
        const bool hasAudioActivity =
            audioStats.callbackCount > 0 ||
            audioStats.callbackExceptions > 0 ||
            audioStats.noFramesAvailableWakeups > 0 ||
            audioStats.getBufferFailures > 0 ||
            audioStats.releaseBufferFailures > 0;
        if (!hasAudioActivity)
            return;

        const auto now = std::chrono::steady_clock::now();
        if (lastAudioDiagnosticsWrite_ !=
                std::chrono::steady_clock::time_point{} &&
            now - lastAudioDiagnosticsWrite_ <
                std::chrono::milliseconds(250))
            return;
        // WASAPI statistics reset when the output endpoint is reopened.
        if (audioStats.callbackCount < lastAudioDiagnosticsCsvCallbackCount_ ||
            audioStats.callbackExceptions <
                lastAudioDiagnosticsCsvCallbackExceptions_ ||
            audioStats.noFramesAvailableWakeups <
                lastAudioDiagnosticsCsvNoFrameWakeups_ ||
            audioStats.getBufferFailures <
                lastAudioDiagnosticsCsvGetBufferFailures_ ||
            audioStats.releaseBufferFailures <
                lastAudioDiagnosticsCsvReleaseBufferFailures_) {
            // A new WASAPI stream resets its counters. Start the next CSV
            // segment from that stream's counters without truncating history.
            lastAudioDiagnosticsCsvCallbackCount_ = 0;
            lastAudioDiagnosticsCsvCallbackExceptions_ = 0;
            lastAudioDiagnosticsCsvNoFrameWakeups_ = 0;
            lastAudioDiagnosticsCsvGetBufferFailures_ = 0;
            lastAudioDiagnosticsCsvReleaseBufferFailures_ = 0;
        }
        if (audioStats.callbackCount == lastAudioDiagnosticsCsvCallbackCount_ &&
            audioStats.callbackExceptions ==
                lastAudioDiagnosticsCsvCallbackExceptions_ &&
            audioStats.noFramesAvailableWakeups ==
                lastAudioDiagnosticsCsvNoFrameWakeups_ &&
            audioStats.getBufferFailures ==
                lastAudioDiagnosticsCsvGetBufferFailures_ &&
            audioStats.releaseBufferFailures ==
                lastAudioDiagnosticsCsvReleaseBufferFailures_)
            return;

        if (!audioDiagnosticsCsv_.is_open()) {
            wchar_t executablePath[32768]{};
            const DWORD pathLength = GetModuleFileNameW(
                nullptr, executablePath,
                static_cast<DWORD>(sizeof(executablePath) /
                                   sizeof(executablePath[0])));
            if (pathLength == 0 ||
                pathLength >= sizeof(executablePath) / sizeof(executablePath[0])) {
                gui_.audioDiagnosticsFile = "Executable path unavailable";
                return;
            }

            const std::filesystem::path csvPath =
                std::filesystem::path(executablePath).parent_path() /
                L"AudioDiagnostics.csv";
            std::error_code fileError;
            bool writeHeader = true;
            if (std::filesystem::exists(csvPath, fileError) && !fileError) {
                const auto existingSize =
                    std::filesystem::file_size(csvPath, fileError);
                writeHeader = fileError || existingSize == 0;
                if (!writeHeader) {
                    std::ifstream existingHeaderFile(csvPath, std::ios::binary);
                    std::string existingHeader;
                    const bool hasCurrentSchema =
                        std::getline(existingHeaderFile, existingHeader) &&
                        existingHeader.find("callback_exceptions") != std::string::npos;
                    if (!hasCurrentSchema) {
                        // Preserve old diagnostics rather than appending rows
                        // with a different column count under an outdated header.
                        std::filesystem::path legacyPath =
                            csvPath.parent_path() / L"AudioDiagnostics-legacy.csv";
                        std::error_code legacyError;
                        size_t suffix = 1;
                        while (std::filesystem::exists(legacyPath, legacyError) &&
                               !legacyError) {
                            legacyPath = csvPath.parent_path() /
                                (L"AudioDiagnostics-legacy-" +
                                 std::to_wstring(suffix++) + L".csv");
                            legacyError.clear();
                        }
                        if (legacyError) {
                            gui_.audioDiagnosticsFile =
                                "Older CSV could not be archived";
                            return;
                        }
                        fileError.clear();
                        std::filesystem::rename(csvPath, legacyPath, fileError);
                        if (fileError) {
                            gui_.audioDiagnosticsFile =
                                "Older CSV could not be archived";
                            return;
                        }
                        writeHeader = true;
                    }
                }
            }

            audioDiagnosticsCsv_.open(
                csvPath, std::ios::out | std::ios::app);
            if (!audioDiagnosticsCsv_) {
                gui_.audioDiagnosticsFile = "CSV file could not be opened";
                return;
            }
            if (writeHeader) {
                audioDiagnosticsCsv_
                    << "timestamp_epoch_ms,sample_rate,device_buffer_frames,"
                    << "callback_count,frames_available,padding_frames,"
                    << "budget_ms,render_ms,render_max_ms,callback_total_ms,"
                    << "callback_total_max_ms,render_load,callback_total_load,"
                    << "render_deadline_misses,callback_deadline_misses,"
                    << "no_frames_available_wakeups,callback_exceptions,get_buffer_failures,"
                    << "release_buffer_failures,parallel_workers,"
                    << "parallel_dispatch_count,worker_wait_ms,worker_wait_max_ms,"
                    << "parallel_dispatch_ms,parallel_dispatch_max_ms\n";
            }
            gui_.audioDiagnosticsFile = "AudioDiagnostics.csv";
        }

        const auto epochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        audioDiagnosticsCsv_
            << epochMs << ','
            << audio_.getActualSampleRate() << ','
            << audio_.getActualBufferSize() << ','
            << audioStats.callbackCount << ','
            << audioStats.lastFramesAvailable << ','
            << audioStats.lastPaddingFrames << ','
            << audioStats.lastBudgetMs << ','
            << audioStats.lastRenderMs << ','
            << audioStats.maxRenderMs << ','
            << audioStats.lastCallbackMs << ','
            << audioStats.maxCallbackMs << ','
            << audioStats.lastRenderLoad << ','
            << audioStats.lastCallbackLoad << ','
            << audioStats.renderDeadlineMisses << ','
            << audioStats.callbackDeadlineMisses << ','
            << audioStats.noFramesAvailableWakeups << ','
            << audioStats.callbackExceptions << ','
            << audioStats.getBufferFailures << ','
            << audioStats.releaseBufferFailures << ','
            << parallelStats.workerCount << ','
            << parallelStats.dispatchCount << ','
            << (static_cast<double>(parallelStats.lastWorkerWaitNanoseconds) /
                1000000.0) << ','
            << (static_cast<double>(parallelStats.maxWorkerWaitNanoseconds) /
                1000000.0) << ','
            << (static_cast<double>(parallelStats.lastDispatchNanoseconds) /
                1000000.0) << ','
            << (static_cast<double>(parallelStats.maxDispatchNanoseconds) /
                1000000.0) << '\n';
        audioDiagnosticsCsv_.flush();
        lastAudioDiagnosticsCsvCallbackCount_ = audioStats.callbackCount;
        lastAudioDiagnosticsCsvCallbackExceptions_ = audioStats.callbackExceptions;
        lastAudioDiagnosticsCsvNoFrameWakeups_ =
            audioStats.noFramesAvailableWakeups;
        lastAudioDiagnosticsCsvGetBufferFailures_ =
            audioStats.getBufferFailures;
        lastAudioDiagnosticsCsvReleaseBufferFailures_ =
            audioStats.releaseBufferFailures;
        lastAudioDiagnosticsWrite_ = now;
#else
        (void)audioStats;
        (void)parallelStats;
#endif
    }

    VoiceManager voiceManager_;
    AudioSettings audioSettings_{};
    std::vector<AudioDeviceInfo> audioEndpointInfo_;
    AudioCallback audioCallback_;
    AudioFormatCallback audioFormatCallback_;
    MidiSpscQueue midiQueue_;   // WinMM callback thread -> audio thread
    MidiSpscQueue uiQueue_;     // UI/headless producer -> audio thread
    MidiSpscQueue visualQueue_; // audio thread -> UI thread
    std::atomic<bool> midiQueueOverflowed_{false};
    std::atomic<bool> uiQueueOverflowed_{false};
    std::atomic<bool> visualResetRequested_{false};
    std::atomic<float> outputPeakLeft_{0.0f};
    std::atomic<float> outputPeakRight_{0.0f};
    std::atomic<float> audioCpuLoad_{0.0f};
    std::atomic<int> activeVoiceCount_{0};
    std::ofstream audioDiagnosticsCsv_;
    std::chrono::steady_clock::time_point lastAudioDiagnosticsWrite_{};
    uint64_t lastAudioDiagnosticsCsvCallbackCount_ = 0;
    uint64_t lastAudioDiagnosticsCsvCallbackExceptions_ = 0;
    uint64_t lastAudioDiagnosticsCsvNoFrameWakeups_ = 0;
    uint64_t lastAudioDiagnosticsCsvGetBufferFailures_ = 0;
    uint64_t lastAudioDiagnosticsCsvReleaseBufferFailures_ = 0;
    WasapiDevice audio_;
    MidiHandler midi_;
    FDNReverb reverb_;
    MainComponent gui_;
    MeasurementEngine measurement_;
    std::filesystem::path presetDirectory_;
    std::mutex presetFileMutex_;
    std::atomic<bool> measuring_{false};
    bool mediaFoundationInitialized_ = false;
#ifdef _WIN32
    Win32Window window_;
    bool hasGui_ = false;
#endif
};

} // namespace sfs
