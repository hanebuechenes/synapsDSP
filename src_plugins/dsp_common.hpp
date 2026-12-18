#pragma once
#include "synaps_dsp.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace synaps_dsp {

constexpr double kPi = 3.14159265358979323846;

inline uint64_t xorshift64(uint64_t* state) {
    uint64_t x = (state && *state) ? *state : 0x9E3779B97F4A7C15ULL;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (state) *state = x;
    return x;
}

inline float noise_bipolar(uint64_t* state) {
    const uint32_t r = static_cast<uint32_t>(xorshift64(state) >> 32);
    return (static_cast<float>(r) / 2147483647.5f) - 1.0f;
}

inline float midi_to_hz(int note) {
    return 440.0f * std::pow(2.0f, (static_cast<float>(note) - 69.0f) / 12.0f);
}

inline double polyblep(double phase, double dt) {
    if (dt <= 0.0) return 0.0;
    if (phase < dt) {
        const double t = phase / dt;
        return t + t - t * t - 1.0;
    }
    if (phase > 1.0 - dt) {
        const double t = (phase - 1.0) / dt;
        return t * t + t + t + 1.0;
    }
    return 0.0;
}

inline float soft_limit(float x, float ceiling = 0.88f) {
    if (!std::isfinite(x)) return 0.0f;
    const float c = std::max(0.05f, ceiling);
    return c * std::tanh(x / c);
}

inline float sat_tanh(float x, float drive) {
    const float g = std::max(0.05f, drive);
    return std::tanh(x * g) / std::tanh(std::max(0.5f, g));
}

struct SvFilter {
    double ic1 = 0.0;
    double ic2 = 0.0;

    void reset() { ic1 = ic2 = 0.0; }

    void step(double x, double cutoff_hz, double q, double sr,
              double& lp, double& bp, double& hp) {
        const double fc = std::clamp(cutoff_hz, 20.0, sr * 0.45);
        const double res = std::clamp(q, 0.2, 12.0);
        const double g = std::tan(kPi * fc / sr);
        const double k = 1.0 / res;
        const double a1 = 1.0 / (1.0 + g * (g + k));
        const double a2 = g * a1;
        const double a3 = g * a2;

        const double v3 = x - ic2;
        const double v1 = a1 * ic1 + a2 * v3;
        const double v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;

        lp = v2;
        bp = v1;
        hp = x - k * v1 - v2;
    }
};

struct StereoDelay {
    std::vector<float> buf_l;
    std::vector<float> buf_r;
    size_t write_idx = 0;

    void resize_for_sr(double sr, double max_sec = 2.0) {
        const size_t n = std::max<size_t>(256, static_cast<size_t>(sr * max_sec) + 4);
        buf_l.assign(n, 0.0f);
        buf_r.assign(n, 0.0f);
        write_idx = 0;
    }

    void clear() {
        std::fill(buf_l.begin(), buf_l.end(), 0.0f);
        std::fill(buf_r.begin(), buf_r.end(), 0.0f);
        write_idx = 0;
    }

    void process(float in_l, float in_r, double sr, double delay_s,
                 double feedback, double damp, float& out_l, float& out_r) {
        if (buf_l.empty()) resize_for_sr(sr);
        const size_t n = buf_l.size();
        const double clamped_d = std::clamp(delay_s, 0.002, static_cast<double>(n - 2) / sr);
        const double delay_samples = clamped_d * sr;
        const size_t d_int = static_cast<size_t>(delay_samples);
        const double frac = delay_samples - static_cast<double>(d_int);

        auto read_tap = [&](const std::vector<float>& b, size_t offset) -> float {
            const size_t i0 = (write_idx + n - (d_int % n) - offset) % n;
            const size_t i1 = (i0 + n - 1) % n;
            return static_cast<float>((1.0 - frac) * b[i0] + frac * b[i1]);
        };

        const float tap_l = read_tap(buf_l, 0);
        const float tap_r = read_tap(buf_r, std::min<size_t>(n / 8, static_cast<size_t>(0.015 * sr)));

        const double fb = std::clamp(feedback, 0.0, 0.92);
        const double lp_a = std::clamp(1.0 - damp, 0.05, 0.99);
        static thread_local float lp_l = 0.0f, lp_r = 0.0f;
        lp_l += static_cast<float>(lp_a * (tap_r - lp_l));
        lp_r += static_cast<float>(lp_a * (tap_l - lp_r));

        buf_l[write_idx] = std::tanh(in_l + static_cast<float>(fb) * lp_l);
        buf_r[write_idx] = std::tanh(in_r + static_cast<float>(fb) * lp_r);
        write_idx = (write_idx + 1) % n;

        out_l = tap_l;
        out_r = tap_r;
    }
};

struct AdEnvelope {
    double level = 0.0;
    int stage = 0; // 0=idle, 1=attack, 2=decay

    void reset() { level = 0.0; stage = 0; }

    void trigger(double vel = 1.0) {
        (void)vel;
        stage = 1;
    }

    double step(double sr, double attack_s, double decay_s) {
        const double atk_n = std::max(1.0, attack_s * sr);
        const double dec_n = std::max(1.0, decay_s * sr);
        if (stage == 1) {
            level += 1.0 / atk_n;
            if (level >= 1.0) {
                level = 1.0;
                stage = 2;
            }
        } else if (stage == 2) {
            const double coeff = std::exp(-4.60517 / dec_n);
            level *= coeff;
            if (level < 1e-6) {
                level = 0.0;
                stage = 0;
            }
        }
        return level;
    }
};

struct ParamSpec {
    const char* id;
    const char* name;
    const char* unit;
    const char* group;
    float min_val;
    float max_val;
    float default_val;
    float step_val;
    uint32_t curve;
};

template <size_t N>
inline synaps_dsp_status_t fill_param_info(const ParamSpec (&specs)[N], uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= N) return SYNAPS_DSP_ERR_INVALID_ARG;
    const ParamSpec& s = specs[idx];
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, SYNAPS_DSP_MAX_NAME_LEN, "%s", s.id);
    std::snprintf(out->name, SYNAPS_DSP_MAX_NAME_LEN, "%s", s.name);
    std::snprintf(out->unit, SYNAPS_DSP_MAX_UNIT_LEN, "%s", s.unit);
    std::snprintf(out->group, SYNAPS_DSP_MAX_GROUP_LEN, "%s", s.group);
    out->min_val = s.min_val;
    out->max_val = s.max_val;
    out->default_val = s.default_val;
    out->step_val = s.step_val;
    out->curve = s.curve;
    return SYNAPS_DSP_OK;
}

template <size_t N>
inline void apply_events_common(
    const synaps_dsp_process_ctx_t* ctx,
    uint32_t frame,
    uint32_t& ev_idx,
    float& base_freq_hz,
    float& velocity,
    bool& gate_on,
    AdEnvelope& amp_env,
    AdEnvelope& filt_env,
    float (&params)[N],
    int cc_cutoff_idx = 0,
    int cc_res_idx = -1
) {
    while (ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= frame) {
        const synaps_dsp_event_t& ev = ctx->events[ev_idx++];
        if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
            const float vel = (ev.data2 > 0)
                ? std::clamp(static_cast<float>(ev.data2) / 127.0f, 0.05f, 1.0f)
                : std::clamp(ev.value, 0.05f, 1.0f);
            base_freq_hz = midi_to_hz(ev.data1);
            velocity = vel;
            gate_on = true;
            amp_env.trigger(vel);
            filt_env.trigger(vel);
        } else if (ev.type == SYNAPS_DSP_EVENT_NOTE_OFF) {
            gate_on = false;
        } else if (ev.type == SYNAPS_DSP_EVENT_GATE) {
            const bool g = (ev.value > 0.5f) || (ev.data2 > 0);
            if (g && !gate_on) {
                velocity = std::clamp(ev.value > 0.0f ? ev.value : 0.8f, 0.05f, 1.0f);
                amp_env.trigger(velocity);
                filt_env.trigger(velocity);
            }
            gate_on = g;
        } else if (ev.type == SYNAPS_DSP_EVENT_PITCH_CV) {
            base_freq_hz = midi_to_hz(ev.data1);
        } else if (ev.type == SYNAPS_DSP_EVENT_CC) {
            const float norm = std::clamp(ev.value > 0.0f ? ev.value : static_cast<float>(ev.data2) / 127.0f, 0.0f, 1.0f);
            if (ev.data1 == 74 && cc_cutoff_idx >= 0 && cc_cutoff_idx < static_cast<int>(N)) {
                const auto& sp = params[cc_cutoff_idx];
                (void)sp;
            } else if (ev.data1 == 71 && cc_res_idx >= 0 && cc_res_idx < static_cast<int>(N)) {
                params[cc_res_idx] = 0.5f + norm * 8.0f;
            }
        }
    }
}

} // namespace synaps_dsp
