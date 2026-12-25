#pragma once

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/vst/vsttypes.h"

namespace sfs::vst3 {

enum ParameterId : Steinberg::Vst::ParamID {
    kMasterVolumeId = 1001,
    kBrightnessId = 1002,
    kReverbId = 1003,
    kSympatheticId = 1004
};

static const Steinberg::FUID kProcessorUid(
    0x6D50F1A8, 0x9C3C4BA7, 0xA5F80C2E, 0x1D77B109);
static const Steinberg::FUID kControllerUid(
    0xB2E7A45C, 0x2F1948D3, 0x8C01E6A9, 0x734D5210);

constexpr const char* kPluginName = "SampleFreeSynth";
constexpr const char* kPluginCategory = "Instrument|Synth";

inline int parameterIndex(Steinberg::Vst::ParamID id) noexcept {
    switch (id) {
    case kMasterVolumeId: return 0;
    case kBrightnessId: return 1;
    case kReverbId: return 2;
    case kSympatheticId: return 3;
    default: return -1;
    }
}

} // namespace sfs::vst3
