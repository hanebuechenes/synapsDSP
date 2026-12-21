#ifndef SYNAPS_DSP_CORE_HPP
#define SYNAPS_DSP_CORE_HPP

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#if defined(__SSE2__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace synaps::dsp {

inline float flush_denormal(float x) noexcept {
    if (!std::isfinite(x)) return 0.0f;
    return (std::fabs(x) < 1.0e-30f) ? 0.0f : x;
}

inline double flush_denormal_d(double x) noexcept {
    if (!std::isfinite(x)) return 0.0;
    return (std::fabs(x) < 1.0e-300) ? 0.0 : x;
}

struct ScopedFtzdaz {
#if defined(__SSE2__) || defined(__x86_64__)
    unsigned int prev_mxcsr = 0;
    ScopedFtzdaz() noexcept {
        prev_mxcsr = _mm_getcsr();
        _mm_setcsr(prev_mxcsr | 0x8040u); /* DAZ (bit 6) + FTZ (bit 15) */
    }
    ~ScopedFtzdaz() noexcept {
        _mm_setcsr(prev_mxcsr);
    }
#else
    ScopedFtzdaz() noexcept = default;
    ~ScopedFtzdaz() noexcept = default;
#endif
};

struct OnePoleSmoother {
    float current = 0.0f;
    float coeff = 0.0f;

    void set_time_ms(float ms, double sr) noexcept {
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        const double tau_sec = std::max(0.05, static_cast<double>(ms)) * 0.001;
        coeff = static_cast<float>(std::exp(-1.0 / (tau_sec * safe_sr)));
    }

    void snap(float v) noexcept { current = flush_denormal(v); }

    float step(float target) noexcept {
        target = flush_denormal(target);
        current = flush_denormal(target + coeff * (current - target));
        return current;
    }
};

struct DcBlocker {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float r = 0.995f;

    void set_cutoff_hz(float hz, double sr) noexcept {
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        const double two_pi_fc = 6.283185307179586 * std::clamp(static_cast<double>(hz), 1.0, safe_sr * 0.25);
        r = static_cast<float>(std::clamp(1.0 - two_pi_fc / safe_sr, 0.90, 0.9995));
    }

    void reset() noexcept { x1 = 0.0f; y1 = 0.0f; }

    float process(float x) noexcept {
        x = flush_denormal(x);
        const float y = flush_denormal(x - x1 + r * y1);
        x1 = x;
        y1 = y;
        return y;
    }
};

struct Xorshift32 {
    uint32_t state = 0x5A17C3D9u;
    void seed(uint32_t s) noexcept { state = (s != 0u) ? s : 0xA341316Cu; }
    uint32_t next_u32() noexcept {
        uint32_t x = state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state = x;
        return x;
    }
    float next_signed() noexcept {
        return static_cast<float>(next_u32()) * (2.0f / 4294967295.0f) - 1.0f;
    }
};

struct StereoDrift {
    Xorshift32 rng;
    OnePoleSmoother l_smooth;
    OnePoleSmoother r_smooth;
    float depth = 0.0f;
    uint32_t hold_samples = 256;
    uint32_t counter = 0;
    float target_l = 0.0f;
    float target_r = 0.0f;

    void configure(uint32_t seed_val, float depth_amt, double sr, float rate_hz = 0.15f) noexcept {
        rng.seed(seed_val);
        depth = std::clamp(depth_amt, 0.0f, 1.0f);
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        const double hz = std::clamp(static_cast<double>(rate_hz), 0.01, 5.0);
        hold_samples = static_cast<uint32_t>(std::max(16.0, safe_sr / (hz * 8.0)));
        l_smooth.set_time_ms(250.0f, safe_sr);
        r_smooth.set_time_ms(250.0f, safe_sr);
        target_l = rng.next_signed();
        target_r = rng.next_signed();
    }

    void reset() noexcept {
        counter = 0;
        l_smooth.snap(0.0f);
        r_smooth.snap(0.0f);
    }

    void step(float& out_l, float& out_r) noexcept {
        if (++counter >= hold_samples) {
            counter = 0;
            target_l = rng.next_signed();
            target_r = rng.next_signed();
        }
        out_l = flush_denormal(l_smooth.step(target_l) * depth);
        out_r = flush_denormal(r_smooth.step(target_r) * depth);
    }
};

struct TanhAdaa {
    float x1 = 0.0f;
    bool primed = false;

    static float antideriv(float u) noexcept {
        const float a = std::fabs(u);
        if (a < 1.0e-3f) {
            return 0.5f * u * u - (u * u * u * u) / 12.0f;
        }
        return std::log(std::cosh(u));
    }

    void reset() noexcept { x1 = 0.0f; primed = false; }

    float process(float x, float drive = 1.0f) noexcept {
        x = flush_denormal(x);
        const float d = std::max(0.05f, drive);
        const float u = d * x;
        if (!primed) {
            primed = true;
            x1 = u;
            return flush_denormal(std::tanh(u));
        }
        float y = 0.0f;
        if (std::fabs(u - x1) < 1.0e-4f) {
            y = std::tanh(0.5f * (u + x1));
        } else {
            y = (antideriv(u) - antideriv(x1)) / (u - x1);
        }
        x1 = u;
        return flush_denormal(y);
    }
};

struct Oversampler2x {
    std::array<float, 4> up_hist{};
    std::array<float, 4> dn_hist{};

    void reset() noexcept {
        up_hist.fill(0.0f);
        dn_hist.fill(0.0f);
    }

    template <typename StageFn>
    float process(float x, StageFn&& stage) noexcept {
        x = flush_denormal(x);
        const float s0 = 0.5f * (x + up_hist[0]);
        const float s1 = x;
        up_hist[0] = x;

        const float y0 = flush_denormal(stage(s0));
        const float y1 = flush_denormal(stage(s1));

        const float out = 0.5f * (y0 + y1);
        dn_hist[0] = y1;
        return flush_denormal(out);
    }
};

struct MidSide {
    static void encode(float l, float r, float& mid, float& side) noexcept {
        mid = 0.5f * (l + r);
        side = 0.5f * (l - r);
    }

    static void decode(float mid, float side, float& l, float& r, float width = 1.0f) noexcept {
        const float s = side * std::max(0.0f, width);
        l = flush_denormal(mid + s);
        r = flush_denormal(mid - s);
    }
};

struct EnvFollower {
    float env = 0.0f;
    float atk_coeff = 0.0f;
    float rel_coeff = 0.0f;

    void set_times_ms(float attack_ms, float release_ms, double sr) noexcept {
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        atk_coeff = static_cast<float>(std::exp(-1.0 / (std::max(0.05, static_cast<double>(attack_ms)) * 0.001 * safe_sr)));
        rel_coeff = static_cast<float>(std::exp(-1.0 / (std::max(1.0, static_cast<double>(release_ms)) * 0.001 * safe_sr)));
    }

    void reset() noexcept { env = 0.0f; }

    float process(float x) noexcept {
        const float rect = std::fabs(flush_denormal(x));
        const float c = (rect > env) ? atk_coeff : rel_coeff;
        env = flush_denormal(rect + c * (env - rect));
        return env;
    }
};

struct FeedbackFilter {
    float lp_state = 0.0f;
    float hp_state = 0.0f;
    float lp_alpha = 0.5f;
    float hp_alpha = 0.01f;
    TanhAdaa sat;

    void configure(float lp_hz, float hp_hz, double sr) noexcept {
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        const double lp_w = 6.283185307179586 * std::clamp(static_cast<double>(lp_hz), 40.0, safe_sr * 0.45);
        const double hp_w = 6.283185307179586 * std::clamp(static_cast<double>(hp_hz), 10.0, safe_sr * 0.25);
        lp_alpha = static_cast<float>(1.0 - std::exp(-lp_w / safe_sr));
        hp_alpha = static_cast<float>(std::exp(-hp_w / safe_sr));
    }

    void reset() noexcept {
        lp_state = 0.0f;
        hp_state = 0.0f;
        sat.reset();
    }

    float process(float x, float drive = 1.15f) noexcept {
        lp_state += lp_alpha * (flush_denormal(x) - lp_state);
        const float hp_in = lp_state;
        hp_state = hp_alpha * (hp_state + hp_in - hp_state);
        const float hp_out = lp_state - hp_state;
        return sat.process(hp_out, drive);
    }
};

struct Crossover2Way {
    float lp_state = 0.0f;
    float alpha = 0.05f;

    void set_crossover_hz(float hz, double sr) noexcept {
        const double safe_sr = (sr > 1000.0) ? sr : 48000.0;
        const double w = 6.283185307179586 * std::clamp(static_cast<double>(hz), 30.0, safe_sr * 0.25);
        alpha = static_cast<float>(1.0 - std::exp(-w / safe_sr));
    }

    void reset() noexcept { lp_state = 0.0f; }

    void split(float x, float& low, float& high) noexcept {
        x = flush_denormal(x);
        lp_state = flush_denormal(lp_state + alpha * (x - lp_state));
        low = lp_state;
        high = flush_denormal(x - lp_state);
    }
};

} /* namespace synaps::dsp */

#endif /* SYNAPS_DSP_CORE_HPP */
