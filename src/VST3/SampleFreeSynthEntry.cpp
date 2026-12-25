#include "PluginCIDs.hpp"
#include "SampleFreeSynthProcessor.hpp"
#include "SampleFreeSynthController.hpp"
#include "version.h"

#include "public.sdk/source/main/pluginfactory.h"

#define stringPluginName "SampleFreeSynth"

using namespace Steinberg;
using namespace Steinberg::Vst;

BEGIN_FACTORY_DEF("ASFI Audio", "https://github.com/meilmeilgidaryu-cloud/ASFI",
                  "mailto:maintainers@example.invalid")

DEF_CLASS2(INLINE_UID_FROM_FUID(sfs::vst3::kProcessorUid),
           PClassInfo::kManyInstances,
           kVstAudioEffectClass,
           stringPluginName,
           Vst::kDistributable,
           sfs::vst3::kPluginCategory,
           FULL_VERSION_STR,
           kVstVersionString,
           sfs::vst3::SampleFreeSynthProcessor::createInstance)

DEF_CLASS2(INLINE_UID_FROM_FUID(sfs::vst3::kControllerUid),
           PClassInfo::kManyInstances,
           kVstComponentControllerClass,
           stringPluginName " Controller",
           0,
           "",
           FULL_VERSION_STR,
           kVstVersionString,
           sfs::vst3::SampleFreeSynthController::createInstance)

END_FACTORY
