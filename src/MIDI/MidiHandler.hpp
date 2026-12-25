#pragma once

#include "Core/Types.hpp"
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace sfs {

struct MidiDeviceInfo {
    std::string id;
    std::string name;
    bool isInput = true;
};

using NoteOnCallback  = std::function<void(const NoteOnEvent&)>;
using NoteOffCallback = std::function<void(const NoteOffEvent&)>;
using CcCallback      = std::function<void(int controller, float value)>; // 0..1
using PitchBendCallback = std::function<void(float semitones)>;

class MidiHandler {
public:
    MidiHandler() = default;
    ~MidiHandler() { shutdown(); }

    MidiHandler(const MidiHandler&) = delete;
    MidiHandler& operator=(const MidiHandler&) = delete;

    std::vector<MidiDeviceInfo> enumerateDevices();

    // Device IDs are "in:<WinMM index>". "virtual" is available when no
    // physical input device exists and keeps the offline injection API usable.
    bool open(const std::string& deviceId);
    void close();
    bool isOpen() const noexcept { return open_.load(std::memory_order_acquire); }

    // Install callbacks before open(). WinMM invokes them on its MIDI input
    // callback thread; clients should enqueue events rather than render audio.
    void setNoteOnCallback(NoteOnCallback cb) { noteOnCb_ = std::move(cb); }
    void setNoteOffCallback(NoteOffCallback cb) { noteOffCb_ = std::move(cb); }
    void setCcCallback(CcCallback cb) { ccCb_ = std::move(cb); }
    void setPitchBendCallback(PitchBendCallback cb) { pbCb_ = std::move(cb); }

    // For testing / offline injection. These invoke the same callbacks as a
    // physical MIDI message and must not be called concurrently by producers.
    void injectNoteOn(int note, float velocity) {
        if (!noteOnCb_) return;
        NoteOnEvent ev;
        ev.midiNote = std::max(0, std::min(127, note));
        ev.velocity = clamp(velocity, 0.0f, 1.0f);
        noteOnCb_(ev);
    }

    void injectNoteOff(int note) {
        if (!noteOffCb_) return;
        NoteOffEvent ev;
        ev.midiNote = std::max(0, std::min(127, note));
        noteOffCb_(ev);
    }

    void injectCC(int cc, float value) {
        if (ccCb_) ccCb_(std::max(0, std::min(127, cc)), clamp(value, 0.0f, 1.0f));
    }

    void injectPitchBend(float semitones) {
        if (pbCb_) pbCb_(clamp(semitones, -24.0f, 24.0f));
    }

    void shutdown() { close(); }

private:
#ifdef _WIN32
    static void CALLBACK midiInProc(HMIDIIN input, UINT message,
                                    DWORD_PTR instance, DWORD_PTR param1,
                                    DWORD_PTR param2);
    void handleShortMessage(DWORD packedMessage);
    HMIDIIN midiIn_ = nullptr;
#endif

    std::atomic<bool> open_{false};
    NoteOnCallback noteOnCb_;
    NoteOffCallback noteOffCb_;
    CcCallback ccCb_;
    PitchBendCallback pbCb_;
};

} // namespace sfs
