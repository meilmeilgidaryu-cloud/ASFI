#pragma once

#include "Core/Types.hpp"
#include <cstdint>

namespace sfs {

// Fast high-quality PRNG (xoshiro128**) for procedural noise
class Xoshiro128 {
public:
    explicit Xoshiro128(uint64_t seed = 0x123456789ABCDEF0ULL) {
        s[0] = static_cast<uint32_t>(seed);
        s[1] = static_cast<uint32_t>(seed >> 32);
        s[2] = 0x9E3779B9u;
        s[3] = 0x6C078965u;
        // Warm up
        for (int i = 0; i < 16; ++i) nextU32();
    }

    uint32_t nextU32() noexcept {
        const uint32_t result = rotl(s[1] * 5u, 7) * 9u;
        const uint32_t t = s[1] << 9;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = rotl(s[3], 11);
        return result;
    }

    float nextFloat() noexcept {
        // [0, 1)
        return static_cast<float>(nextU32() >> 8) * (1.0f / 16777216.0f);
    }

    float nextBipolar() noexcept {
        return nextFloat() * 2.0f - 1.0f;
    }

private:
    static uint32_t rotl(uint32_t x, int k) noexcept {
        return (x << k) | (x >> (32 - k));
    }
    uint32_t s[4];
};

// Pink noise (approximate Voss-McCartney)
class PinkNoise {
public:
    explicit PinkNoise(uint64_t seed = 1) : rng_(seed) {
        for (auto& b : buckets_) b = 0.0f;
    }

    float process() noexcept {
        float white = rng_.nextBipolar();
        float sum = white;
        for (int i = 0; i < 7; ++i) {
            if ((counter_ & (1 << i)) == 0) {
                buckets_[i] = rng_.nextBipolar();
            }
            sum += buckets_[i];
        }
        ++counter_;
        return sum * (1.0f / 8.0f);
    }

private:
    Xoshiro128 rng_;
    float buckets_[7]{};
    uint32_t counter_ = 0;
};

} // namespace sfs
