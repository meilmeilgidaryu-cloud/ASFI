#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <type_traits>

namespace sfs {

// Single-Producer Single-Consumer lock-free ring buffer.
// Capacity must be power of two. Wait-free for tryPush / tryPop on the happy path.
template <typename T, size_t Capacity>
class SpscQueue {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");
    static_assert(Capacity >= 2, "Capacity must be >= 2");
    static_assert(std::is_nothrow_move_assignable_v<T> || std::is_nothrow_copy_assignable_v<T>
                  || std::is_trivially_copyable_v<T>,
                  "T should be cheap to move/copy");

public:
    SpscQueue() {
        for (size_t i = 0; i < Capacity; ++i)
            new (&slots_[i]) T();
    }

    ~SpscQueue() {
        for (size_t i = 0; i < Capacity; ++i)
            reinterpret_cast<T*>(&slots_[i])->~T();
    }

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    static constexpr size_t capacity() noexcept { return Capacity; }

    // Producer only
    bool tryPush(const T& item) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire))
            return false; // full
        *reinterpret_cast<T*>(&slots_[head]) = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool tryPush(T&& item) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire))
            return false;
        *reinterpret_cast<T*>(&slots_[head]) = std::move(item);
        head_.store(next, std::memory_order_release);
        return true;
    }

    // Consumer only
    bool tryPop(T& out) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire))
            return false; // empty
        out = std::move(*reinterpret_cast<T*>(&slots_[tail]));
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return true;
    }

    size_t sizeApprox() const noexcept {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & mask_;
    }

    bool emptyApprox() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

    void clearProducer() noexcept {
        // only safe if consumer is idle
        head_.store(tail_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

private:
    static constexpr size_t mask_ = Capacity - 1;

    // Separate cache lines to avoid false sharing
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) typename std::aligned_storage<sizeof(T), alignof(T)>::type slots_[Capacity];
};

// MIDI / audio control messages for RT thread
enum class RtMessageType : uint8_t {
    NoteOn,
    NoteOff,
    Sustain,
    AllNotesOff,
    Param,
    PitchBend,
    ProfileReload
};

struct RtMessage {
    RtMessageType type = RtMessageType::NoteOn;
    int   note = 60;
    float value = 0.0f;   // velocity, sustain, param value
    int   paramId = 0;
};

using MidiSpscQueue = SpscQueue<RtMessage, 256>;

} // namespace sfs
