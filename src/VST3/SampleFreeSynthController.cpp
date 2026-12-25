#include "SampleFreeSynthController.hpp"

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ibstream.h"

#include <algorithm>
#include <cmath>

namespace sfs::vst3 {

Steinberg::tresult PLUGIN_API SampleFreeSynthController::initialize(
    Steinberg::FUnknown* context) {
    const auto result = EditControllerEx1::initialize(context);
    if (result != Steinberg::kResultOk)
        return result;

    using namespace Steinberg::Vst;
    const Steinberg::int32 flags = ParameterInfo::kCanAutomate;

    parameters.addParameter(STR16("Master Volume"), STR16("%"), 0, 0.4,
                            flags, kMasterVolumeId);
    parameters.addParameter(STR16("Brightness"), nullptr, 0, 0.5,
                            flags, kBrightnessId);
    parameters.addParameter(STR16("Reverb"), STR16("%"), 0, 0.15,
                            flags, kReverbId);
    parameters.addParameter(STR16("Sympathetic"), STR16("%"), 0, 0.35,
                            flags, kSympatheticId);
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::terminate() {
    return EditControllerEx1::terminate();
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::setComponentState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    Steinberg::IBStreamer streamer(state, kLittleEndian);
    const Steinberg::Vst::ParamID ids[] = {
        kMasterVolumeId, kBrightnessId, kReverbId, kSympatheticId
    };
    for (const auto id : ids) {
        float value = 0.0f;
        if (!streamer.readFloat(value) || !std::isfinite(value))
            return Steinberg::kResultFalse;
        setParamNormalized(id, std::clamp(value, 0.0f, 1.0f));
    }
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::setState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    Steinberg::IBStreamer streamer(state, kLittleEndian);
    const Steinberg::Vst::ParamID ids[] = {
        kMasterVolumeId, kBrightnessId, kReverbId, kSympatheticId
    };
    for (const auto id : ids) {
        float value = 0.0f;
        if (!streamer.readFloat(value) || !std::isfinite(value))
            return Steinberg::kResultFalse;
        setParamNormalized(id, std::clamp(value, 0.0f, 1.0f));
    }
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::getState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    Steinberg::IBStreamer streamer(state, kLittleEndian);
    const Steinberg::Vst::ParamID ids[] = {
        kMasterVolumeId, kBrightnessId, kReverbId, kSympatheticId
    };
    for (const auto id : ids) {
        const float value = static_cast<float>(getParamNormalized(id));
        if (!streamer.writeFloat(value))
            return Steinberg::kResultFalse;
    }
    return Steinberg::kResultOk;
}

Steinberg::IPlugView* PLUGIN_API SampleFreeSynthController::createView(
    Steinberg::FIDString name) {
    if (Steinberg::FIDStringsEqual(name, Steinberg::Vst::ViewType::kEditor))
        return nullptr; // Host-provided generic parameter editor is supported.
    return nullptr;
}

} // namespace sfs::vst3
