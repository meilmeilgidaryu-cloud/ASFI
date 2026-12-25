#pragma once

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/vst/vsttypes.h"

namespace sfs::vst3 {

enum ParameterId : Steinberg::Vst::ParamID {
    kMasterVolumeId = 1001,
    kBrightnessId = 1002,
    kReverbId = 1003,
    kSympatheticId = 1004,
    kAttackScaleId = 1005,
    kDecayScaleId = 1006,
    kReleaseScaleId = 1007,
    kInharmonicityId = 1008,
    kDetuneId = 1009,
    kResonanceId = 1010,
    kHammerNoiseId = 1011,
    kMechanicalNoiseId = 1012,
    kStereoWidthId = 1013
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
    case kAttackScaleId: return 4;
    case kDecayScaleId: return 5;
    case kReleaseScaleId: return 6;
    case kInharmonicityId: return 7;
    case kDetuneId: return 8;
    case kResonanceId: return 9;
    case kHammerNoiseId: return 10;
    case kMechanicalNoiseId: return 11;
    case kStereoWidthId: return 12;
    default: return -1;
    }
}

} // namespace sfs::vst3
