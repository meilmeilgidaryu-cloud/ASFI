#pragma once

#include "Types.hpp"
#include <string>
#include <memory>

namespace sfs {

// InstrumentProfile is defined as a struct in Types.hpp.
// We add serialization and factory methods here as free functions + extension.

bool saveInstrumentProfile(const InstrumentProfile& profile, const std::string& path);
bool loadInstrumentProfile(InstrumentProfile& profile, const std::string& path);

std::unique_ptr<InstrumentProfile> createDefaultPianoProfileStorage();
InstrumentProfile createDefaultPianoProfile();

} // namespace sfs
