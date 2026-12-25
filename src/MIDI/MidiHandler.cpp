#include "MidiHandler.hpp"

#include <charconv>
#include <cstdint>
#include <string_view>

#ifdef _WIN32
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace sfs {

std::vector<MidiDeviceInfo> MidiHandler::enumerateDevices() {
    std::vector<MidiDeviceInfo> devices;

#ifdef _WIN32
    const UINT count = midiInGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIINCAPSA caps{};
        if (midiInGetDevCapsA(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
            continue;

        MidiDeviceInfo info;
        info.id = "in:" + std::to_string(i);
        info.name = caps.szPname;
        info.isInput = true;
        devices.push_back(std::move(info));
    }
#endif

    if (devices.empty()) {
        MidiDeviceInfo virtualDevice;
        virtualDevice.id = "virtual";
        virtualDevice.name = "Virtual MIDI Input (inject via API)";
        virtualDevice.isInput = true;
        devices.push_back(std::move(virtualDevice));
    }
    return devices;
}

bool MidiHandler::open(const std::string& deviceId) {
    close();

#ifdef _WIN32
    if (deviceId == "virtual") {
        // Useful for testing systems without physical MIDI hardware.
        open_.store(true, std::memory_order_release);
        return true;
    }

    UINT deviceIndex = 0;
    if (!deviceId.empty() && deviceId != "default") {
        constexpr std::string_view prefix{"in:"};
        if (deviceId.compare(0, prefix.size(), prefix) != 0)
            return false;

        const std::string_view number{deviceId.data() + prefix.size(),
                                      deviceId.size() - prefix.size()};
        unsigned parsedIndex = 0;
        const auto parsed = std::from_chars(number.data(),
                                             number.data() + number.size(),
                                             parsedIndex);
        if (number.empty() || parsed.ec != std::errc{} ||
            parsed.ptr != number.data() + number.size() ||
            parsedIndex > static_cast<unsigned>(std::numeric_limits<UINT>::max()))
            return false;
        deviceIndex = static_cast<UINT>(parsedIndex);
    }

    if (deviceIndex >= midiInGetNumDevs())
        return false;

    const MMRESULT openResult = midiInOpen(
        &midiIn_,
        deviceIndex,
        reinterpret_cast<DWORD_PTR>(&MidiHandler::midiInProc),
        reinterpret_cast<DWORD_PTR>(this),
        CALLBACK_FUNCTION);

    if (openResult != MMSYSERR_NOERROR || !midiIn_) {
        midiIn_ = nullptr;
        return false;
    }

    // Enable dispatch before starting the device so its first immediate
    // Note On cannot race the open-state transition.
    open_.store(true, std::memory_order_release);
    const MMRESULT startResult = midiInStart(midiIn_);
    if (startResult != MMSYSERR_NOERROR) {
        open_.store(false, std::memory_order_release);
        midiInReset(midiIn_);
        midiInClose(midiIn_);
        midiIn_ = nullptr;
        return false;
    }
    return true;
#else
    (void)deviceId;
    open_.store(true, std::memory_order_release);
    return true;
#endif
}

void MidiHandler::close() {
    open_.store(false, std::memory_order_release);

#ifdef _WIN32
    if (midiIn_) {
        // Stop delivery before releasing this object to the WinMM callback.
        midiInStop(midiIn_);
        midiInReset(midiIn_);
        midiInClose(midiIn_);
        midiIn_ = nullptr;
    }
#endif
}

#ifdef _WIN32
void CALLBACK MidiHandler::midiInProc(HMIDIIN /*input*/, UINT message,
                                      DWORD_PTR instance, DWORD_PTR param1,
                                      DWORD_PTR /*param2*/) {
    auto* self = reinterpret_cast<MidiHandler*>(instance);
    if (!self || !self->open_.load(std::memory_order_acquire))
        return;

    if (message == MIM_DATA)
        self->handleShortMessage(static_cast<DWORD>(param1));
}

void MidiHandler::handleShortMessage(DWORD packedMessage) {
    const uint8_t status = static_cast<uint8_t>(packedMessage & 0xffu);
    const uint8_t data1 = static_cast<uint8_t>((packedMessage >> 8) & 0x7fu);
    const uint8_t data2 = static_cast<uint8_t>((packedMessage >> 16) & 0x7fu);
    const uint8_t command = status & 0xf0u;

    switch (command) {
    case 0x80: { // Note Off
        if (noteOffCb_) {
            NoteOffEvent event;
            event.midiNote = data1;
            event.releaseVelocity = static_cast<float>(data2) / 127.0f;
            noteOffCb_(event);
        }
        break;
    }
    case 0x90: { // Note On; velocity zero is MIDI Note Off
        if (data2 == 0) {
            if (noteOffCb_) {
                NoteOffEvent event;
                event.midiNote = data1;
                event.releaseVelocity = 0.0f;
                noteOffCb_(event);
            }
        } else if (noteOnCb_) {
            NoteOnEvent event;
            event.midiNote = data1;
            event.velocity = static_cast<float>(data2) / 127.0f;
            noteOnCb_(event);
        }
        break;
    }
    case 0xb0: { // Control Change
        if (ccCb_)
            ccCb_(data1, static_cast<float>(data2) / 127.0f);
        break;
    }
    case 0xe0: { // 14-bit Pitch Bend, centred at 8192
        if (pbCb_) {
            const int value = static_cast<int>(data1) |
                              (static_cast<int>(data2) << 7);
            const float normalized = static_cast<float>(value - 8192) / 8192.0f;
            pbCb_(normalized * 2.0f); // default bend range: +/- 2 semitones
        }
        break;
    }
    default:
        break;
    }
}
#endif

} // namespace sfs
