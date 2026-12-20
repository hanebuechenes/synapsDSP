#pragma once

#include "synaps_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace synaps_deep_drums {

constexpr float kPi = 3.14159265358979323846f;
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
    const float drv = std::clamp(drive, 0.0f, 1.0f);
    const float g = 1.0f + drv * 4.0f;
    const float y = x * g;
    const float sat = (y >= 0.0f)
        ? std::tanh(y + 0.10f * drv * y * y)
        : std::tanh(y * (1.0f - 0.06f * drv));
    const float norm = std::tanh(g + 0.10f * drv * g * g);
    const float out = (norm > 1e-6f) ? (sat / norm) : sat;
    return std::isfinite(out) ? out : 0.0f;
}

struct ZdfSvf {
    double ic1 = 0.0;
    double ic2 = 0.0;
    double g = 0.0;
    double k = 1.0;
    double a1 = 0.0;
    double a2 = 0.0;
    double a3 = 0.0;

    void reset() {
        ic1 = 0.0;
        ic2 = 0.0;
    }

    void set_params(double cutoff_hz, double q, double sample_rate) {
        const double sr_safe = (sample_rate > 1000.0) ? sample_rate : 48000.0;
        const double fc = std::clamp(cutoff_hz, 20.0, sr_safe * 0.45);
        const double q_safe = std::clamp(q, 0.2, 12.0);
        g = std::tan(static_cast<double>(kPi) * fc / sr_safe);
        k = 1.0 / q_safe;
        a1 = 1.0 / (1.0 + g * (g + k));
        a2 = g * a1;
        a3 = g * a2;
    }

    struct Outputs {
        double lp = 0.0;
        double bp = 0.0;
        double hp = 0.0;
    };

    Outputs process(double x) {
        if (!std::isfinite(x)) {
            reset();
            return {};
        }
        const double v3 = x - ic2;
        const double v1 = a1 * ic1 + a2 * v3;
        const double v2 = ic2 + g * v1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        const double hp = x - k * v1 - v2;
        return {v2, v1, hp};
    }
};

struct Oversample2x {
    ZdfSvf aa_lp;
    double prev_out = 0.0;

    void reset() {
        aa_lp.reset();
        prev_out = 0.0;
    }

    void prepare(double base_sr) {
        aa_lp.set_params(base_sr * 0.42, 0.707, base_sr * 2.0);
    }

    template <typename Fn>
    double process(Fn&& step_fn) {
        const double s0 = aa_lp.process(step_fn(0)).lp;
        const double s1 = aa_lp.process(step_fn(1)).lp;
        const double y = 0.5 * (s0 + s1);
        prev_out = y;
        return std::isfinite(y) ? y : 0.0;
    }
};

struct DcBlocker {
    double x1 = 0.0;
    double y1 = 0.0;

    void reset() {
        x1 = 0.0;
        y1 = 0.0;
    }

    double process(double x, double sample_rate, double cutoff_hz = 12.0) {
        if (!std::isfinite(x)) {
            reset();
            return 0.0;
        }
        const double r = 1.0 - (static_cast<double>(kTwoPi) * cutoff_hz / std::max(1000.0, sample_rate));
        const double y = x - x1 + r * y1;
        x1 = x;
        y1 = y;
        return std::isfinite(y) ? y : 0.0;
    }
};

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
