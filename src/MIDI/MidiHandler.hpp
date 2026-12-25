#pragma once

#include "Core/Types.hpp"
#include <string>
#include <vector>
#include <functional>
#include <atomic>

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

    std::vector<MidiDeviceInfo> enumerateDevices();

    bool open(const std::string& deviceId);
    void close();
    bool isOpen() const noexcept { return open_.load(); }

    void setNoteOnCallback(NoteOnCallback cb) { noteOnCb_ = std::move(cb); }
    void setNoteOffCallback(NoteOffCallback cb) { noteOffCb_ = std::move(cb); }
    void setCcCallback(CcCallback cb) { ccCb_ = std::move(cb); }
    void setPitchBendCallback(PitchBendCallback cb) { pbCb_ = std::move(cb); }

    // For testing / offline injection
    void injectNoteOn(int note, float velocity) {
        if (noteOnCb_) {
            NoteOnEvent ev;
            ev.midiNote = note;
            ev.velocity = velocity;
            noteOnCb_(ev);
        }
    }
    void injectNoteOff(int note) {
        if (noteOffCb_) {
            NoteOffEvent ev;
            ev.midiNote = note;
            noteOffCb_(ev);
        }
    }
    void injectCC(int cc, float value) {
        if (ccCb_) ccCb_(cc, value);
    }

    void shutdown() { close(); }

private:
    std::atomic<bool> open_{false};
    NoteOnCallback noteOnCb_;
    NoteOffCallback noteOffCb_;
    CcCallback ccCb_;
    PitchBendCallback pbCb_;
};

} // namespace sfs
