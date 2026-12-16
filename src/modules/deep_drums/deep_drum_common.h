#pragma once

#include "synaps_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace synaps_deep_drums {

constexpr float kTwoPi = 6.28318530717958647692f;

struct Rng {
    uint64_t state = 0x9E3779B97F4A7C15ULL;

    void seed(uint64_t s) {
        state = (s != 0) ? s : 0xD1B54A32D192ED03ULL;
    }

    uint64_t next_u64() {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1DULL;
    }

    float next_unit() {
        const uint32_t top = static_cast<uint32_t>(next_u64() >> 40);
        return (static_cast<float>(top) / 8388608.0f) - 1.0f;
    }
};

inline float midi_to_hz(float note) {
    const float clamped = std::clamp(note, 0.0f, 127.0f);
    return 440.0f * std::pow(2.0f, (clamped - 69.0f) / 12.0f);
}

inline float soft_sat(float x, float drive) {
    if (!std::isfinite(x)) return 0.0f;
    const float g = 1.0f + std::clamp(drive, 0.0f, 1.0f) * 4.0f;
    const float y = std::tanh(x * g);
    return std::isfinite(y) ? y : 0.0f;
}

inline void write_mono_to_outputs(
    float sample,
    float gain,
    float* out_l,
    float* out_r,
    uint32_t idx
) {
    float v = sample * gain;
    if (!std::isfinite(v)) v = 0.0f;
    v = std::clamp(v, -1.0f, 1.0f);
    out_l[idx] = v;
    if (out_r) {
        out_r[idx] = v;
    }
}

}  // namespace synaps_deep_drums
