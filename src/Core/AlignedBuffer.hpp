#pragma once

#include "Types.hpp"
#include "SimdAlign.hpp"
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>
#include <algorithm>

namespace sfs {

// 32-byte aligned float buffer (AVX). Uses platform aligned alloc.
class AlignedFloatBuffer {
public:
    AlignedFloatBuffer() = default;
    explicit AlignedFloatBuffer(size_t n) { resize(n); }

    AlignedFloatBuffer(const AlignedFloatBuffer&) = delete;
    AlignedFloatBuffer& operator=(const AlignedFloatBuffer&) = delete;

    AlignedFloatBuffer(AlignedFloatBuffer&& o) noexcept
        : data_(o.data_), size_(o.size_), capacity_(o.capacity_) {
        o.data_ = nullptr; o.size_ = o.capacity_ = 0;
    }
    AlignedFloatBuffer& operator=(AlignedFloatBuffer&& o) noexcept {
        if (this != &o) {
            free();
            data_ = o.data_; size_ = o.size_; capacity_ = o.capacity_;
            o.data_ = nullptr; o.size_ = o.capacity_ = 0;
        }
        return *this;
    }

    ~AlignedFloatBuffer() { free(); }

    void resize(size_t n) {
        if (n <= capacity_) { size_ = n; return; }
        free();
        capacity_ = (n + 7u) & ~size_t(7); // round up to 8 floats
        data_ = allocate(capacity_);
        size_ = n;
        clear();
    }

    void clear() noexcept {
        if (data_ && size_)
            std::memset(data_, 0, size_ * sizeof(float));
    }

    float* data() noexcept { return data_; }
    const float* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    float& operator[](size_t i) noexcept { return data_[i]; }
    const float& operator[](size_t i) const noexcept { return data_[i]; }

    bool isAligned() const noexcept {
        return data_ && (reinterpret_cast<uintptr_t>(data_) & 31u) == 0;
    }

private:
    static float* allocate(size_t n) {
        if (n == 0) return nullptr;
        return alignedAllocT<float>(n, kSimdAlignment);
    }

    void free() noexcept {
        if (!data_) return;
        alignedFree(data_);
        data_ = nullptr; size_ = capacity_ = 0;
    }

    float* data_ = nullptr;
    size_t size_ = 0;
    size_t capacity_ = 0;
};

} // namespace sfs
