#pragma once

#include <cstdint>
#include <type_traits>

namespace sfs::vst3 {

enum class EditorEventType : std::uint32_t {
    NoteOn = 1,
    NoteOff = 2,
    Sustain = 3,
    AllNotesOff = 4
};

// Small, fixed-size payload copied through the VST3 connection-point message.
struct EditorEvent {
    EditorEventType type = EditorEventType::NoteOn;
    std::int32_t note = 60;
    float value = 0.0f;
};

static_assert(std::is_trivially_copyable_v<EditorEvent>);

inline constexpr char kEditorEventMessageId[] = "ASFI.EditorEvent";
inline constexpr char kEditorEventAttributeId[] = "event";

} // namespace sfs::vst3
