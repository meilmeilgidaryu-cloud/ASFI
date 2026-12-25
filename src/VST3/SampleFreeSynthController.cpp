#include "SampleFreeSynthController.hpp"

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ibstream.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace sfs::vst3 {

namespace {
constexpr std::array<Steinberg::Vst::ParamID, 13> kControllerParameterIds{
    kMasterVolumeId, kBrightnessId, kReverbId, kSympatheticId,
    kAttackScaleId, kDecayScaleId, kReleaseScaleId, kInharmonicityId,
    kDetuneId, kResonanceId, kHammerNoiseId, kMechanicalNoiseId,
    kStereoWidthId
};

constexpr std::array<float, 13> kControllerParameterDefaults{
    0.4f, 0.5f, 0.15f, 0.35f,
    0.5f, 0.5f, 0.5f, 0.5f, 0.575f,
    1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f, 0.75f
};

bool readControllerState(
    Steinberg::IBStream* state,
    std::array<float, 13>& values) {
    values = kControllerParameterDefaults;
    Steinberg::IBStreamer streamer(state, Steinberg::IBStreamer::kLittleEndian);
    for (size_t index = 0; index < 4; ++index) {
        if (!streamer.readFloat(values[index]) || !std::isfinite(values[index]))
            return false;
    }
    for (size_t index = 4; index < values.size(); ++index) {
        if (!streamer.readFloat(values[index])) {
            if (index == 4) break;
            return false;
        }
        if (!std::isfinite(values[index]))
            return false;
    }
    return true;
}

void applyControllerState(
    SampleFreeSynthController& controller,
    const std::array<float, 13>& values) {
    for (size_t index = 0; index < values.size(); ++index)
        controller.setParamNormalized(
            kControllerParameterIds[index],
            std::clamp(static_cast<Steinberg::Vst::ParamValue>(values[index]),
                       0.0, 1.0));
}
} // namespace

Steinberg::tresult PLUGIN_API SampleFreeSynthController::initialize(
    Steinberg::FUnknown* context) {
    const auto result = EditControllerEx1::initialize(context);
    if (result != Steinberg::kResultOk)
        return result;

    using namespace Steinberg::Vst;
    const Steinberg::int32 flags = ParameterInfo::kCanAutomate;

    parameters.addParameter(STR16("Master Volume"), STR16("%"), 0, 0.4,
                            flags, kMasterVolumeId);
    parameters.addParameter(STR16("Brightness"), STR16("%"), 0, 0.5,
                            flags, kBrightnessId);
    parameters.addParameter(STR16("Reverb"), STR16("%"), 0, 0.15,
                            flags, kReverbId);
    parameters.addParameter(STR16("Sympathetic Resonance"), STR16("%"), 0, 0.35,
                            flags, kSympatheticId);
    parameters.addParameter(STR16("Attack Time Scale"), STR16("%"), 0, 0.5,
                            flags, kAttackScaleId);
    parameters.addParameter(STR16("Decay Time Scale"), STR16("%"), 0, 0.5,
                            flags, kDecayScaleId);
    parameters.addParameter(STR16("Release Time Scale"), STR16("%"), 0, 0.5,
                            flags, kReleaseScaleId);
    parameters.addParameter(STR16("Inharmonicity"), STR16("%"), 0, 0.5,
                            flags, kInharmonicityId);
    parameters.addParameter(STR16("String Detune"), STR16("%"), 0, 0.575,
                            flags, kDetuneId);
    parameters.addParameter(STR16("Resonance"), STR16("%"), 0, 1.0 / 3.0,
                            flags, kResonanceId);
    parameters.addParameter(STR16("Hammer Noise"), STR16("%"), 0, 1.0 / 3.0,
                            flags, kHammerNoiseId);
    parameters.addParameter(STR16("Mechanical Noise"), STR16("%"), 0, 1.0 / 3.0,
                            flags, kMechanicalNoiseId);
    parameters.addParameter(STR16("Stereo Width"), STR16("%"), 0, 0.75,
                            flags, kStereoWidthId);
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::terminate() {
    return EditControllerEx1::terminate();
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::setComponentState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    std::array<float, 13> values{};
    if (!readControllerState(state, values))
        return Steinberg::kResultFalse;
    applyControllerState(*this, values);
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::setState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    std::array<float, 13> values{};
    if (!readControllerState(state, values))
        return Steinberg::kResultFalse;
    applyControllerState(*this, values);
    return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API SampleFreeSynthController::getState(
    Steinberg::IBStream* state) {
    if (!state) return Steinberg::kInvalidArgument;

    Steinberg::IBStreamer streamer(state, kLittleEndian);
    for (const auto id : kControllerParameterIds) {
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
