#include "MidiHandler.hpp"
#include <iostream>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace sfs {

std::vector<MidiDeviceInfo> MidiHandler::enumerateDevices() {
    std::vector<MidiDeviceInfo> devices;

#ifdef _WIN32
    UINT numIn = midiInGetNumDevs();
    for (UINT i = 0; i < numIn; ++i) {
        MIDIINCAPS caps{};
        if (midiInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            MidiDeviceInfo info;
            info.id = "in:" + std::to_string(i);
            // Simple conversion
            char name[64] = {};
            WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, name, sizeof(name), nullptr, nullptr);
            info.name = name;
            info.isInput = true;
            devices.push_back(info);
        }
    }
#endif

    if (devices.empty()) {
        MidiDeviceInfo dummy;
        dummy.id = "virtual";
        dummy.name = "Virtual MIDI Input (inject via API)";
        dummy.isInput = true;
        devices.push_back(dummy);
    }
    return devices;
}

bool MidiHandler::open(const std::string& /*deviceId*/) {
    // Full midiInOpen + callback is lengthy; first ZIP provides injection API
    // so the rest of the system (VoiceManager) can be tested.
    open_ = true;
    return true;
}

void MidiHandler::close() {
    open_ = false;
}

} // namespace sfs
