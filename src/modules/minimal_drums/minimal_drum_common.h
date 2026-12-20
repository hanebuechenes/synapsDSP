#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace synaps_minimal {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 6.28318530717958647692;

inline float fast_tanh(float x) noexcept {
    x = std::clamp(x, -8.0f, 8.0f);
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

struct XorShift32 {
    uint32_t state = 0x13579BDFu;
    inline void seed(uint32_t s) noexcept {
        state = (s == 0u) ? 0xA5A5A5A5u : s;
    }
    inline float next_unit() noexcept {
        uint32_t x = state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state = x;
        return static_cast<float>(x) * 2.3283064365386963e-10f;
    }
    inline float next_bipolar() noexcept {
        return next_unit() * 2.0f - 1.0f;
    }
};

struct OnePole {
    float z = 0.0f;
    inline void reset() noexcept { z = 0.0f; }
    inline float lp(float x, float hz, float sr) noexcept {
        const float a = 1.0f - std::exp(-static_cast<float>(kTwoPi) * std::clamp(hz, 5.0f, sr * 0.45f) / sr);
        z += a * (x - z);
        return z;
    }
    inline float hp(float x, float hz, float sr) noexcept {
        return x - lp(x, hz, sr);
    }
};

struct SvFilter {
    float ic1 = 0.0f, ic2 = 0.0f;
    struct Out { float lp, bp, hp; };
    inline void reset() noexcept { ic1 = ic2 = 0.0f; }
    inline Out process(float x, float hz, float q, float sr) noexcept {
        const float f = std::clamp(hz, 20.0f, sr * 0.45f);
        const float g = std::tan(static_cast<float>(kPi) * f / sr);
        const float k = 1.0f / std::max(0.35f, q);
        const float a1 = 1.0f / (1.0f + g * (g + k));
        const float a2 = g * a1;
        const float a3 = g * a2;
        const float v3 = x - ic2;
        const float v1 = a1 * ic1 + a2 * v3;
        const float v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0f * v1 - ic1;
        ic2 = 2.0f * v2 - ic2;
        const float lp = v2;
        const float bp = k * v1;
        const float hp = x - k * v1 - v2;
        return {lp, bp, hp};
    }
};

struct ParamSpec {
    const char* key;
    const char* label;
    float min_v;
    float max_v;
    float def_v;
};

} // namespace synaps_minimal
