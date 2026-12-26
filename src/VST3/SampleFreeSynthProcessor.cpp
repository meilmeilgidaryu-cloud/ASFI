#include "SampleFreeSynthProcessor.hpp"

#include "base/source/fstreamer.h"
#include "Vst3EditorEvent.hpp"
#include "pluginterfaces/vst/ivstmessage.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

namespace sfs::vst3 {
namespace {
constexpr Steinberg::int32 kMaxOutputChannels = 16;

void clearOutputRemainder(Steinberg::Vst::ProcessData& data,
                          Steinberg::int32 start,
                          Steinberg::int32 frames) {
    if (!data.outputs || frames <= 0) return;
    for (Steinberg::int32 bus = 0; bus < data.numOutputs; ++bus) {
        auto& output = data.outputs[bus];
        for (Steinberg::int32 channel = 0; channel < output.numChannels; ++channel) {
            if (output.channelBuffers32 && output.channelBuffers32[channel])
                std::fill_n(output.channelBuffers32[channel] + start, frames, 0.0f);
        }
    }
}
} // namespace

SampleFreeSynthProcessor::SampleFreeSynthProcessor() {
    setControllerClass(kControllerUid);
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::initialize(
    Steinberg::FUnknown* context) {
    const auto result = AudioEffect::initialize(context);
    if (result != Steinberg::kResultOk)
        return result;

    addAudioOutput(STR16("Stereo Output"), Steinberg::Vst::SpeakerArr::kStereo);
    addEventInput(STR16("MIDI Input"), 16);
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::terminate() {
    engine_.reset();
    return AudioEffect::terminate();
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::setActive(
    Steinberg::TBool state) {
    const auto result = AudioEffect::setActive(state);
    if (result == Steinberg::kResultOk && !state) {
        engine_.reset();
        editorEventOverflowed_.store(true, std::memory_order_release);
    }
    return result;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::setupProcessing(
    Steinberg::Vst::ProcessSetup& setup) {
    if (!std::isfinite(setup.sampleRate) || setup.sampleRate < 8000.0 ||
        setup.sampleRate > 384000.0 || setup.maxSamplesPerBlock <= 0)
        return Steinberg::kInvalidArgument;

    const auto result = AudioEffect::setupProcessing(setup);
    if (result != Steinberg::kResultOk)
        return result;

    engine_.prepare(setup.sampleRate, setup.maxSamplesPerBlock);
    return engine_.isPrepared()
        ? Steinberg::kResultOk : Steinberg::kInvalidArgument;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::canProcessSampleSize(
    Steinberg::int32 symbolicSampleSize) {
    return symbolicSampleSize == Steinberg::Vst::kSample32
        ? Steinberg::kResultTrue : Steinberg::kResultFalse;
}

bool SampleFreeSynthProcessor::advanceParameter(ParameterCursor& cursor) noexcept {
    cursor.valid = false;
    while (cursor.queue && cursor.pointIndex < cursor.pointCount) {
        Steinberg::int32 offset = 0;
        Steinberg::Vst::ParamValue value = 0.0;
        const auto result = cursor.queue->getPoint(cursor.pointIndex++, offset, value);
        if (result == Steinberg::kResultTrue) {
            if (!std::isfinite(value))
                continue;
            cursor.sampleOffset = std::max<Steinberg::int32>(0, offset);
            cursor.value = std::clamp(value, 0.0, 1.0);
            cursor.valid = true;
            return true;
        }
    }
    return false;
}

void SampleFreeSynthProcessor::applyEvent(
    SampleFreeSynthProcessor& self,
    const Steinberg::Vst::Event& event) {
    using namespace Steinberg;
    using namespace Steinberg::Vst;

    switch (event.type) {
    case Event::kNoteOnEvent:
        self.engine_.handleNoteOn(
            std::clamp<int>(event.noteOn.pitch, 0, 127), event.noteOn.velocity);
        break;
    case Event::kNoteOffEvent:
        self.engine_.handleNoteOff(
            std::clamp<int>(event.noteOff.pitch, 0, 127), event.noteOff.velocity);
        break;
    case Event::kLegacyMIDICCOutEvent: {
        const auto& midi = event.midiCCOut;
        const int controller = midi.controlNumber;
        if (controller == 64) {
            self.engine_.handleSustainPedal(
                static_cast<float>(midi.value) / 127.0f);
        } else if (controller == 120 || controller == 123) {
            self.engine_.handleAllNotesOff();
        } else if (controller == 128) { // MIDI pitch bend
            const int raw = (static_cast<int>(midi.value) & 0x7f) |
                            ((static_cast<int>(midi.value2) & 0x7f) << 7);
            const float semitones =
                (static_cast<float>(raw) - 8192.0f) / 8192.0f * 2.0f;
            self.engine_.handlePitchBend(semitones);
        }
        break;
    }
    default:
        break;
    }
}

void SampleFreeSynthProcessor::renderRange(
    Steinberg::Vst::ProcessData& data,
    Steinberg::int32 start,
    Steinberg::int32 frames) {
    using namespace Steinberg;
    if (frames <= 0 || data.numOutputs <= 0 || !data.outputs)
        return;

    auto& output = data.outputs[0];
    const int32 channelCount = output.numChannels;
    if (channelCount <= 0 || !output.channelBuffers32 ||
        !output.channelBuffers32[0]) {
        clearOutputRemainder(data, start, frames);
        return;
    }

    const int32 channelsToProcess =
        std::min<int32>(channelCount, kMaxOutputChannels);
    std::array<float*, kMaxOutputChannels> channelPointers{};
    for (int32 channel = 0; channel < channelsToProcess; ++channel) {
        if (output.channelBuffers32[channel])
            channelPointers[static_cast<size_t>(channel)] =
                output.channelBuffers32[channel] + start;
    }

    if (!channelPointers[0]) {
        clearOutputRemainder(data, start, frames);
        return;
    }

    engine_.process(channelPointers.data(), channelsToProcess, frames);
    for (int32 channel = channelsToProcess; channel < channelCount; ++channel) {
        if (output.channelBuffers32[channel])
            std::fill_n(output.channelBuffers32[channel] + start, frames, 0.0f);
    }
    for (int32 bus = 1; bus < data.numOutputs; ++bus) {
        auto& extra = data.outputs[bus];
        for (int32 channel = 0; channel < extra.numChannels; ++channel) {
            if (extra.channelBuffers32 && extra.channelBuffers32[channel])
                std::fill_n(extra.channelBuffers32[channel] + start, frames, 0.0f);
        }
    }
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::notify(
    Steinberg::Vst::IMessage* message) {
    if (!message)
        return Steinberg::kInvalidArgument;

    const auto* messageId = message->getMessageID();
    if (messageId && std::strcmp(messageId, kEditorEventMessageId) == 0) {
        auto* attributes = message->getAttributes();
        const void* payload = nullptr;
        Steinberg::uint32 payloadSize = 0;
        if (!attributes ||
            attributes->getBinary(kEditorEventAttributeId, payload,
                                  payloadSize) != Steinberg::kResultTrue ||
            !payload || payloadSize != sizeof(EditorEvent))
            return Steinberg::kInvalidArgument;

        EditorEvent event{};
        std::memcpy(&event, payload, sizeof(event));
        if (event.note < 0 || event.note > 127 ||
            !std::isfinite(event.value))
            return Steinberg::kInvalidArgument;

        switch (event.type) {
        case EditorEventType::NoteOn:
        case EditorEventType::NoteOff:
        case EditorEventType::Sustain:
        case EditorEventType::AllNotesOff:
            break;
        default:
            return Steinberg::kInvalidArgument;
        }

        if (!editorEventQueue_.tryPush(std::move(event)))
            editorEventOverflowed_.store(true, std::memory_order_release);
        return Steinberg::kResultOk;
    }
    return AudioEffect::notify(message);
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::process(
    Steinberg::Vst::ProcessData& data) {
    using namespace Steinberg;
    using namespace Steinberg::Vst;

    if (data.symbolicSampleSize != kSample32) {
        clearOutputRemainder(data, 0, data.numSamples);
        return kResultFalse;
    }
    if (data.numSamples <= 0 || data.numOutputs <= 0 || !data.outputs)
        return kResultOk;

    // VST3 hosts call process() from their realtime audio thread. Never allow
    // a DSP/worker exception to escape into the host (or into a noexcept helper).
    // The affected block is replaced with silence and the failure is counted
    // for diagnostics. A best-effort all-notes-off reset prevents stuck notes.
    try {
        if (editorEventOverflowed_.exchange(false, std::memory_order_acq_rel)) {
            EditorEvent discarded{};
            while (editorEventQueue_.tryPop(discarded)) {}
            engine_.handleAllNotesOff();
            engine_.handleSustainPedal(0.0f);
        } else {
            EditorEvent editorEvent{};
            while (editorEventQueue_.tryPop(editorEvent)) {
                switch (editorEvent.type) {
                case EditorEventType::NoteOn:
                    engine_.handleNoteOn(editorEvent.note, editorEvent.value);
                    break;
                case EditorEventType::NoteOff:
                    engine_.handleNoteOff(editorEvent.note, editorEvent.value);
                    break;
                case EditorEventType::Sustain:
                    engine_.handleSustainPedal(editorEvent.value);
                    break;
                case EditorEventType::AllNotesOff:
                    engine_.handleAllNotesOff();
                    break;
                default:
                    break;
                }
            }
        }

        std::array<ParameterCursor, PluginProcessor::kNumParams> parameters{};
        if (data.inputParameterChanges) {
            const int32 queueCount = data.inputParameterChanges->getParameterCount();
            for (int32 queueIndex = 0; queueIndex < queueCount; ++queueIndex) {
                auto* queue = data.inputParameterChanges->getParameterData(queueIndex);
                if (!queue) continue;
                const int engineIndex = parameterIndex(queue->getParameterId());
                if (engineIndex < 0 ||
                    engineIndex >= static_cast<int>(parameters.size()))
                    continue;

                auto& cursor = parameters[static_cast<size_t>(engineIndex)];
                cursor.queue = queue;
                cursor.pointCount = queue->getPointCount();
                cursor.pointIndex = 0;
                advanceParameter(cursor);
                if (cursor.valid)
                    cursor.sampleOffset = std::clamp<Steinberg::int32>(
                        cursor.sampleOffset, 0, data.numSamples);
            }
        }

        const int32 eventCount = data.inputEvents
            ? data.inputEvents->getEventCount() : 0;
        int32 eventIndex = 0;
        int32 currentOffset = 0;
        Event nextEvent{};
        bool hasEvent = false;
        auto loadNextEvent = [&]() {
            hasEvent = false;
            while (data.inputEvents && eventIndex < eventCount) {
                if (data.inputEvents->getEvent(eventIndex++, nextEvent) == kResultOk) {
                    const int32 requestedOffset = std::clamp<int32>(
                        nextEvent.sampleOffset, 0, data.numSamples);
                    // Hosts normally order MIDI events by sample position. Be
                    // defensive with malformed lists: never rewind the render
                    // cursor or render an audio range twice.
                    nextEvent.sampleOffset = std::max(currentOffset, requestedOffset);
                    hasEvent = true;
                    break;
                }
            }
        };
        loadNextEvent();
        for (;;) {
            int32 nextOffset = data.numSamples;
            if (hasEvent)
                nextOffset = std::min(nextOffset, nextEvent.sampleOffset);
            for (const auto& cursor : parameters)
                if (cursor.valid)
                    nextOffset = std::min(nextOffset, cursor.sampleOffset);

            if (nextOffset > currentOffset)
                renderRange(data, currentOffset, nextOffset - currentOffset);
            currentOffset = nextOffset;

            bool consumedAnything = false;
            while (hasEvent && nextEvent.sampleOffset <= currentOffset) {
                applyEvent(*this, nextEvent);
                loadNextEvent();
                consumedAnything = true;
            }
            for (auto& cursor : parameters) {
                while (cursor.valid && cursor.sampleOffset <= currentOffset) {
                    const int32 engineIndex =
                        static_cast<int32>(&cursor - parameters.data());
                    engine_.setParameter(engineIndex,
                                         static_cast<float>(cursor.value));
                    advanceParameter(cursor);
                    if (cursor.valid) {
                        const int32 requestedOffset = std::clamp<Steinberg::int32>(
                            cursor.sampleOffset, 0, data.numSamples);
                        // Out-of-order points are applied at the current cursor
                        // rather than moving backwards and re-rendering samples.
                        cursor.sampleOffset = std::max(currentOffset, requestedOffset);
                    }
                    consumedAnything = true;
                }
            }

            bool pendingParameter = false;
            for (const auto& cursor : parameters)
                pendingParameter = pendingParameter || cursor.valid;
            if (currentOffset >= data.numSamples && !hasEvent && !pendingParameter)
                break;
            if (!consumedAnything && nextOffset == currentOffset &&
                currentOffset < data.numSamples) {
                ++currentOffset;
            }
        }

        return kResultOk;
    } catch (...) {
        clearOutputRemainder(data, 0, data.numSamples);
        processExceptionCount_.fetch_add(1, std::memory_order_relaxed);
        try {
            engine_.handleAllNotesOff();
            engine_.handleSustainPedal(0.0f);
        } catch (...) {
            // Preserve the host boundary even if recovery itself fails.
        }
        return kResultOk;
    }
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::setState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;
    Steinberg::IBStreamer streamer(state, kLittleEndian);
    // Defaults match PluginProcessor and the controller's normalized values.
    std::array<float, PluginProcessor::kNumParams> values{
        0.35f, 0.5f, 0.18f, 0.35f,
        0.04040404f, 0.19191919f, 0.05527638f, 0.5f, 0.575f,
        0.35f, 0.4f, 0.3f, 0.75f
    };

    // The original VST3 build stored four floats. Continue loading those
    // sessions while defaulting controls introduced in the expanded version.
    for (size_t index = 0; index < 4; ++index) {
        if (!streamer.readFloat(values[index]) || !std::isfinite(values[index]))
            return Steinberg::kResultFalse;
    }
    for (size_t index = 4; index < values.size(); ++index) {
        if (!streamer.readFloat(values[index])) {
            if (index == 4) break; // Legacy four-parameter state.
            return Steinberg::kResultFalse;
        }
        if (!std::isfinite(values[index]))
            return Steinberg::kResultFalse;
    }

    engine_.setState(reinterpret_cast<const Steinberg::uint8*>(values.data()),
                     sizeof(values));
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthProcessor::getState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;
    Steinberg::IBStreamer streamer(state, kLittleEndian);
    for (int index = 0; index < PluginProcessor::kNumParams; ++index) {
        if (!streamer.writeFloat(engine_.getParameter(index)))
            return Steinberg::kResultFalse;
    }
    return Steinberg::kResultOk;
}

} // namespace sfs::vst3
