#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {

enum CausticMode : uint32_t {
    MODE_OSC   = 0u,
    MODE_VORT  = 1u,
    MODE_DUB   = 2u,
    MODE_SUB   = 3u,
    MODE_COMB  = 4u,
    MODE_FM    = 5u,
    MODE_CAV   = 6u,
    MODE_SHP   = 7u,
    MODE_CLK   = 8u,
    MODE_DRIFT = 9u,
    MODE_COUNT = 10u
};

constexpr uint32_t CAUSTIC_PARAM_COUNT = 4u;

static inline double clampd(double x, double lo, double hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float clampf(float x, float lo, float hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline double midi_note_to_hz(int32_t note) {
    const double n = clampd(static_cast<double>(note), 24.0, 108.0);
    return 440.0 * std::pow(2.0, (n - 69.0) / 12.0);
}

} // namespace

struct caustic_state {
    double sr = 48000.0;
    uint32_t max_block = 4096;

    double freq = 185.0;
    double coupling = 0.58;
    double space = 0.32;
    uint32_t mode = MODE_FM;

    double phase_l = 0.0;
    double phase_r = 0.0;
    double lfo_a = 0.0;
    double lfo_b = 0.0;
    double lp_l = 0.0;
    double lp_r = 0.0;
    double env_gate = 0.0;
    int gate_active = 0;

    double d_l[4096]{};
    double d_r[4096]{};
    int idx = 0;
    uint32_t rng = 0x9E3779B9u;
    uint64_t tick = 0;

    float dc_x1_l = 0.0f, dc_y1_l = 0.0f, dc_x1_r = 0.0f, dc_y1_r = 0.0f;
};

static inline float rnd(caustic_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

static inline double dc_block(double x, float& x1, float& y1, double a) {
    const double y = x - static_cast<double>(x1) + a * static_cast<double>(y1);
    x1 = static_cast<float>(x);
    y1 = static_cast<float>(y);
    return y;
}

extern "C" {

void* synaps_mod_create(double sample_rate) {
    auto* s = new caustic_state();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* p) {
    delete static_cast<caustic_state*>(p);
}

void synaps_mod_reset_state(caustic_state* s, uint64_t seed) {
    if (!s) return;
    s->phase_l = 0.0;
    s->phase_r = 0.0;
    s->lfo_a = 0.0;
    s->lfo_b = 0.0;
    s->lp_l = 0.0;
    s->lp_r = 0.0;
    s->env_gate = 0.0;
    s->gate_active = 0;
    std::memset(s->d_l, 0, sizeof(s->d_l));
    std::memset(s->d_r, 0, sizeof(s->d_r));
    s->idx = 0;
    s->tick = 0;
    s->dc_x1_l = s->dc_y1_l = s->dc_x1_r = s->dc_y1_r = 0.0f;
    s->rng = (seed != 0u) ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x9E3779B9u) : 0x9E3779B9u;
    if (s->rng == 0u) s->rng = 0x9E3779B9u;
}

void synaps_mod_set_mode_norm(caustic_state* s, float v) {
    if (!s || !std::isfinite(v)) return;
    const double nv = clampd(static_cast<double>(v), 0.0, 0.999999);
    s->mode = static_cast<uint32_t>(nv * static_cast<double>(MODE_COUNT)) % MODE_COUNT;
}

void synaps_mod_set_param(void* p, const char* k, float v) {
    auto* s = static_cast<caustic_state*>(p);
    if (!s || !k || !std::isfinite(v)) return;
    const double dv = clampd(static_cast<double>(v), 0.0, 1.0);
    if (std::strcmp(k, "coupling") == 0 || std::strcmp(k, "spread") == 0 || std::strcmp(k, "rate") == 0) {
        s->coupling = 0.05 + 0.95 * dv;
    } else if (std::strcmp(k, "space") == 0 || std::strcmp(k, "mix") == 0) {
        s->space = dv;
    } else if (std::strcmp(k, "freq") == 0 || std::strcmp(k, "pitch") == 0 || std::strcmp(k, "cutoff") == 0) {
        s->freq = 28.0 + dv * 3800.0;
    } else if (std::strcmp(k, "mode") == 0) {
        synaps_mod_set_mode_norm(s, v);
    }
}

static void caustic_render_range(
    caustic_state* s,
    float* l,
    float* r,
    int start_frame,
    int count
) {
    if (!s || !l || !r || count <= 0) return;
    const double two_pi = 6.283185307179586;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double base_f = clampd(s->freq, 20.0, sr * 0.42);
    const double k_cpl = clampd(s->coupling, 0.02, 1.5);
    const double wet = clampd(s->space, 0.0, 1.0);
    const double dc_a = std::exp(-two_pi * 18.0 / sr);
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 180.0 : 25.0) / sr);
    const double gate_target = s->gate_active ? 1.0 : 0.0;

    for (int i = 0; i < count; ++i) {
        const int idx = start_frame + i;
        s->env_gate += gate_a * (gate_target - s->env_gate);
        const double env_scale = s->gate_active ? (0.45 + 0.55 * s->env_gate) : 1.0;

        s->lfo_a += two_pi * (0.11 + 0.40 * k_cpl) / sr;
        s->lfo_b += two_pi * 0.053 / sr;
        const double nrm = static_cast<double>(rnd(s));
        double dl = 0.0, dr = 0.0;

        switch (s->mode) {
            case MODE_OSC: {
                const double mean = 0.5 * (std::sin(s->phase_l) + std::sin(s->phase_r));
                s->phase_l += two_pi * base_f * (1.0 + k_cpl * 0.08 * std::sin(s->phase_r - s->phase_l)) / sr;
                s->phase_r += two_pi * base_f * 1.007 * (1.0 + k_cpl * 0.08 * std::sin(s->phase_l - s->phase_r)) / sr;
                dl = std::tanh(1.6 * (std::sin(s->phase_l) + 0.35 * mean));
                dr = std::tanh(1.6 * (std::sin(s->phase_r) - 0.35 * mean));
                break;
            }
            case MODE_VORT: {
                const double swirl = std::sin(s->lfo_a) * std::cos(s->lfo_b);
                s->phase_l += two_pi * base_f * (1.0 + 0.22 * swirl) / sr;
                s->phase_r += two_pi * base_f * (1.0 - 0.19 * swirl) / sr;
                dl = std::sin(s->phase_l + 0.9 * std::sin(s->phase_r));
                dr = std::cos(s->phase_r + 0.9 * std::sin(s->phase_l));
                break;
            }
            case MODE_DUB: {
                s->phase_l += two_pi * base_f / sr;
                s->phase_r += two_pi * base_f * 1.1892 / sr;
                const double ch_l = 0.5 * std::sin(s->phase_l) + 0.3 * std::sin(s->phase_l * 1.498) + 0.2 * std::sin(s->phase_l * 2.0);
                const double ch_r = 0.5 * std::sin(s->phase_r) + 0.3 * std::sin(s->phase_r * 1.259) + 0.2 * std::sin(s->phase_r * 1.5);
                dl = std::tanh(1.8 * ch_l);
                dr = std::tanh(1.8 * ch_r);
                break;
            }
            case MODE_SUB: {
                s->phase_l += two_pi * (base_f * 0.5) / sr;
                s->phase_r = s->phase_l;
                const double sub = std::sin(s->phase_l) + 0.25 * std::sin(2.0 * s->phase_l);
                dl = dr = std::tanh((1.2 + 2.5 * k_cpl) * sub);
                break;
            }
            case MODE_COMB: {
                const int step = static_cast<int>(16 + k_cpl * 240);
                const int t1 = (s->idx + 4096 - step) & 4095;
                const int t2 = (s->idx + 4096 - ((step * 3) / 2)) & 4095;
                const double imp = ((s->tick % 2400u) == 0u) ? 1.2 : 0.12 * nrm;
                dl = std::tanh(imp + 0.72 * s->d_l[t1]);
                dr = std::tanh(imp * 0.85 + 0.72 * s->d_r[t2]);
                break;
            }
            case MODE_FM: {
                const double idx_fm = 0.6 + 4.5 * k_cpl * (0.5 + 0.5 * std::sin(s->lfo_a));
                s->phase_l += two_pi * base_f / sr;
                s->phase_r += two_pi * base_f * 1.004 / sr;
                dl = std::sin(s->phase_l + idx_fm * std::sin(s->phase_l * 1.414));
                dr = std::sin(s->phase_r + idx_fm * std::sin(s->phase_r * 1.732));
                break;
            }
            case MODE_CAV: {
                const double sch = 0.5 + 0.5 * std::sin(two_pi * 7.83 * (static_cast<double>(s->tick) / sr));
                s->phase_l += two_pi * base_f * (0.96 + 0.08 * sch) / sr;
                s->phase_r += two_pi * base_f * 1.012 / sr;
                dl = 0.6 * std::sin(s->phase_l) + 0.4 * nrm * sch;
                dr = 0.6 * std::sin(s->phase_r) + 0.4 * nrm * (1.0 - sch);
                break;
            }
            case MODE_SHP: {
                const double glide = std::fmod(std::fabs(s->lfo_b) * 0.15, 1.0);
                const double f_s = base_f * std::pow(2.0, glide * 2.0);
                s->phase_l += two_pi * f_s / sr;
                s->phase_r = s->phase_l + 1.57079632679;
                dl = std::sin(s->phase_l) + 0.5 * std::sin(0.5 * s->phase_l);
                dr = std::sin(s->phase_r) + 0.5 * std::cos(0.5 * s->phase_r);
                break;
            }
            case MODE_CLK: {
                const uint32_t period = static_cast<uint32_t>(std::max(120.0, sr / (4.0 + 36.0 * k_cpl)));
                const double gate = ((s->tick % period) < 160u) ? 1.0 : 0.0;
                s->phase_l += two_pi * (base_f * 2.5) / sr;
                dl = gate * (0.7 * nrm + 0.3 * std::sin(s->phase_l));
                dr = -dl * 0.85;
                break;
            }
            case MODE_DRIFT:
            default: {
                s->lp_l += 0.015 * (nrm - s->lp_l);
                s->lp_r += 0.015 * (static_cast<double>(rnd(s)) - s->lp_r);
                s->phase_l += two_pi * base_f / sr;
                dl = 0.55 * s->lp_l + 0.45 * std::sin(s->phase_l);
                dr = 0.55 * s->lp_r + 0.45 * std::sin(s->phase_l * 1.003 + 0.4);
                break;
            }
        }

        s->tick++;
        if (s->phase_l > two_pi) s->phase_l = std::fmod(s->phase_l, two_pi);
        if (s->phase_r > two_pi) s->phase_r = std::fmod(s->phase_r, two_pi);
        if (s->lfo_a > two_pi) s->lfo_a = std::fmod(s->lfo_a, two_pi);
        if (s->lfo_b > two_pi) s->lfo_b = std::fmod(s->lfo_b, two_pi);

        // Stereo-Feedback-Kaustik (gedaempft fuer DC- & Runaway-Stabilitaet)
        const int tap_l = (s->idx + 4096 - (120 + static_cast<int>(wet * 900.0))) & 4095;
        const int tap_r = (s->idx + 4096 - (211 + static_cast<int>(wet * 1100.0))) & 4095;
        const double fb_l = s->d_l[tap_l];
        const double fb_r = s->d_r[tap_r];
        s->d_l[s->idx] = std::tanh(dl * 0.75 + fb_r * (0.18 + 0.32 * wet));
        s->d_r[s->idx] = std::tanh(dr * 0.75 + fb_l * (0.18 + 0.32 * wet));
        s->idx = (s->idx + 1) & 4095;

        const double lp_a = 1.0 - std::exp(-two_pi * (320.0 + 4800.0 * wet) / sr);
        s->lp_l += lp_a * (dl - s->lp_l);
        s->lp_r += lp_a * (dr - s->lp_r);

        double mix_l = ((1.0 - wet) * dl + wet * (0.6 * s->lp_l + 0.4 * fb_l)) * env_scale;
        double mix_r = ((1.0 - wet) * dr + wet * (0.6 * s->lp_r + 0.4 * fb_r)) * env_scale;

        mix_l = dc_block(mix_l, s->dc_x1_l, s->dc_y1_l, dc_a);
        mix_r = dc_block(mix_r, s->dc_x1_r, s->dc_y1_r, dc_a);

        l[idx] = static_cast<float>(std::isfinite(mix_l) ? clampd(mix_l * 0.55, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(mix_r) ? clampd(mix_r * 0.55, -1.0, 1.0) : 0.0);
    }
}

void synaps_mod_process_stereo(void* p, float* l, float* r, int n) {
    auto* s = static_cast<caustic_state*>(p);
    if (!s || !l || !r || n <= 0) return;
    caustic_render_range(s, l, r, 0, n);
}

} // extern "C"

/* W5_ABI_ADAPTER */

struct synaps_dsp_instance {
    caustic_state* st;
    double sr;
    uint32_t max_block;
    float params[CAUSTIC_PARAM_COUNT];
};

namespace {

struct ParamSpec {
    const char* id;
    const char* name;
    float default_val;
};

constexpr ParamSpec kParams[CAUSTIC_PARAM_COUNT] = {
    {"freq",     "Freq",     0.35f},
    {"coupling", "Coupling", 0.58f},
    {"space",    "Space",    0.32f},
    {"mode",     "Mode",     0.50f},
};

static void apply_params(synaps_dsp_instance* inst) {
    if (!inst || !inst->st) return;
    for (uint32_t i = 0; i < CAUSTIC_PARAM_COUNT; ++i) {
        synaps_mod_set_param(inst->st, kParams[i].id, inst->params[i]);
    }
}

} // namespace

extern "C" {

static synaps_dsp_status_t w5_create(double sr, uint32_t max_block, synaps_dsp_instance** out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new synaps_dsp_instance();
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    inst->max_block = max_block ? max_block : 4096;
    inst->st = static_cast<caustic_state*>(synaps_mod_create(inst->sr));
    if (!inst->st) { delete inst; return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0; i < CAUSTIC_PARAM_COUNT; ++i) inst->params[i] = kParams[i].default_val;
    apply_params(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void w5_destroy(synaps_dsp_instance* inst) {
    if (!inst) return;
    if (inst->st) synaps_mod_destroy(inst->st);
    delete inst;
}

static synaps_dsp_status_t w5_reset(synaps_dsp_instance* inst, uint64_t seed) {
    if (!inst || !inst->st) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_mod_reset_state(inst->st, seed);
    apply_params(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* inst, double sr, uint32_t max_block) {
    if (!inst || !inst->st) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    if (max_block) inst->max_block = max_block;
    inst->st->sr = inst->sr;
    synaps_mod_reset_state(inst->st, 0);
    apply_params(inst);
    return SYNAPS_DSP_OK;
}

static void w5_get_io(const synaps_dsp_instance* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0; out->audio_outputs = 2; out->mod_inputs = 0; out->mod_outputs = 0;
    out->max_block_size = inst ? inst->max_block : 4096;
}

static uint32_t w5_param_count(const synaps_dsp_instance*) { return CAUSTIC_PARAM_COUNT; }

static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= CAUSTIC_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", kParams[idx].id);
    std::snprintf(out->name, sizeof(out->name), "%s", kParams[idx].name);
    std::snprintf(out->group, sizeof(out->group), "Caustic");
    out->min_val = 0.0f; out->max_val = 1.0f; out->default_val = kParams[idx].default_val; out->step_val = 0.01f;
    out->curve = SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* inst, uint32_t idx, float v) {
    if (!inst || !inst->st || idx >= CAUSTIC_PARAM_COUNT || !std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float cv = clampf(v, 0.0f, 1.0f);
    inst->params[idx] = cv;
    synaps_mod_set_param(inst->st, kParams[idx].id, cv);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance* inst, uint32_t idx) {
    return (inst && idx < CAUSTIC_PARAM_COUNT) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->st || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;

    const int n = static_cast<int>(ctx->num_frames);
    std::memset(l, 0, sizeof(float) * static_cast<size_t>(n));
    if (r != l) std::memset(r, 0, sizeof(float) * static_cast<size_t>(n));

    if (!ctx->events || ctx->num_events == 0) {
        caustic_render_range(inst->st, l, r, 0, n);
        return SYNAPS_DSP_OK;
    }

    uint32_t cursor = 0;
    for (uint32_t e = 0; e < ctx->num_events; ++e) {
        const auto& ev = ctx->events[e];
        const uint32_t pos = std::min<uint32_t>(ev.sample_offset, ctx->num_frames);
        if (pos > cursor) {
            caustic_render_range(inst->st, l, r, static_cast<int>(cursor), static_cast<int>(pos - cursor));
            cursor = pos;
        }
        switch (ev.type) {
            case SYNAPS_DSP_EVENT_NOTE_ON: {
                if (ev.data1 > 0) {
                    const double hz = midi_note_to_hz(ev.data1);
                    inst->st->freq = clampd(hz, 20.0, inst->sr * 0.42);
                }
                inst->st->gate_active = 1;
                break;
            }
            case SYNAPS_DSP_EVENT_NOTE_OFF:
                inst->st->gate_active = 0;
                break;
            case SYNAPS_DSP_EVENT_GATE:
                inst->st->gate_active = (ev.value > 0.05f || ev.data2 > 0) ? 1 : 0;
                break;
            case SYNAPS_DSP_EVENT_PITCH_CV: {
                const float v = clampf(ev.value, 0.0f, 1.0f);
                inst->params[0] = v;
                synaps_mod_set_param(inst->st, "freq", v);
                break;
            }
            case SYNAPS_DSP_EVENT_CC: {
                if (ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < CAUSTIC_PARAM_COUNT) {
                    const uint32_t slot = static_cast<uint32_t>(ev.data1);
                    const float v = clampf(ev.value, 0.0f, 1.0f);
                    inst->params[slot] = v;
                    synaps_mod_set_param(inst->st, kParams[slot].id, v);
                }
                break;
            }
            default:
                break;
        }
    }
    if (cursor < ctx->num_frames) {
        caustic_render_range(inst->st, l, r, static_cast<int>(cursor), static_cast<int>(ctx->num_frames - cursor));
    }
    return SYNAPS_DSP_OK;
}

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_t api = {
        SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
        &w5_create, &w5_destroy, &w5_reset, &w5_set_sr, &w5_get_io,
        &w5_param_count, &w5_param_info, &w5_set_param, &w5_get_param, &w5_process,
    };
    return &api;
}

} // extern "C"
