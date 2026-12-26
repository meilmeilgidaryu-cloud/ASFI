#pragma once

#include "PluginCIDs.hpp"
#include "PluginProcessor.hpp"
#include "Vst3EditorEvent.hpp"
#include "Core/SpscQueue.hpp"
#include "public.sdk/source/vst/vstaudioeffect.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"

#include <atomic>
#include <cstdint>

namespace sfs::vst3 {

class SampleFreeSynthProcessor final : public Steinberg::Vst::AudioEffect {
public:
    SampleFreeSynthProcessor();
    ~SampleFreeSynthProcessor() SMTG_OVERRIDE = default;

    static Steinberg::FUnknown* createInstance(void*) {
        return static_cast<Steinberg::Vst::IAudioProcessor*>(
            new SampleFreeSynthProcessor());
    }

    Steinberg::tresult PLUGIN_API initialize(Steinberg::FUnknown* context) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API terminate() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setActive(Steinberg::TBool state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setupProcessing(
        Steinberg::Vst::ProcessSetup& setup) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API canProcessSampleSize(
        Steinberg::int32 symbolicSampleSize) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API process(
        Steinberg::Vst::ProcessData& data) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setState(Steinberg::IBStream* state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getState(Steinberg::IBStream* state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API notify(Steinberg::Vst::IMessage* message) SMTG_OVERRIDE;

    // Count audio-process failures without logging or allocating on the host thread.
    std::uint64_t processExceptionCount() const noexcept {
        return processExceptionCount_.load(std::memory_order_relaxed);
    }

private:
    struct ParameterCursor {
        Steinberg::Vst::IParamValueQueue* queue = nullptr;
        Steinberg::int32 pointCount = 0;
        Steinberg::int32 pointIndex = 0;
        Steinberg::int32 sampleOffset = 0;
        Steinberg::Vst::ParamValue value = 0.0;
        bool valid = false;
    };

    static bool advanceParameter(ParameterCursor& cursor) noexcept;
    static void applyEvent(SampleFreeSynthProcessor& self,
                           const Steinberg::Vst::Event& event) noexcept;
    void renderRange(Steinberg::Vst::ProcessData& data,
                     Steinberg::int32 start,
                     Steinberg::int32 frames);

    PluginProcessor engine_;
    SpscQueue<EditorEvent, 128> editorEventQueue_;
    std::atomic<bool> editorEventOverflowed_{false};
    std::atomic<std::uint64_t> processExceptionCount_{0};
};

} // namespace sfs::vst3
