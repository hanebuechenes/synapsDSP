#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

extern "C" {

enum : uint32_t {
    BLEEP_PARAM_COUNT = 7u
};

struct reso_bleep_state {
    double sr = 48000.0;

    // Resonator & Oszillator-Zustand
    double phase = 0.0;
    double mod_phase = 0.0;
    double env_amp = 0.0;
    double env_pit = 0.0;
    double gate_level = 0.0;
    double trig_vel = 0.0;
    double trig_note_hz = 620.0;
    int gate_active = 0;

    // SVF-Resonator & DC-Blocker
    double svf_low = 0.0;
    double svf_band = 0.0;
    double lp_dc = 0.0;
    double delay_l[2048]{};
    double delay_r[2048]{};
    int dly_idx = 0;

    uint32_t rng = 0x517CC1B7u;
    uint64_t sample_counter = 0;

    // Normalisierte Parameter [0..1]
    float p_pitch = 0.45f;   // Grundton / Bleep-Pitch (140..3600 Hz)
    float p_decay = 0.30f;   // Ring-/Decay-Zeit (18..420 ms)
    float p_sweep = 0.62f;   // Pitch-Drop / Chirp-Tiefe
    float p_reso  = 0.68f;   // SVF-Resonanz / Self-Ring
    float p_fm    = 0.24f;   // FM-Index / Metallischer Klick
    float p_tone  = 0.55f;   // High-End-Dämpfung / Brightness
    float p_space = 0.22f;   // Stereo-Ping-Echo / Width
};

static inline double clampd(double x, double lo, double hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float clampf(float x, float lo, float hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline double fast_noise(reso_bleep_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<double>(x) / 2147483648.0) - 1.0;
}

static inline double midi_note_to_hz(int32_t note) {
    const double n = clampd(static_cast<double>(note), 24.0, 108.0);
    return 440.0 * std::pow(2.0, (n - 69.0) / 12.0);
}

static inline void bleep_trigger_voice(reso_bleep_state* s, double vel, double note_hz, bool from_gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (note_hz > 25.0) {
        s->trig_note_hz = clampd(note_hz, 80.0, 6400.0);
    }
    s->env_amp = std::max(s->env_amp * 0.25, v);
    s->env_pit = 0.60 + 0.40 * v;
    s->gate_active = from_gate ? 1 : s->gate_active;
    s->gate_level = from_gate ? 1.0 : std::max(s->gate_level, v);
    s->phase = 0.0;
    s->mod_phase = 0.0;
    // Kurzer Impuls in den SVF-Resonator fuer knackigen Start
    s->svf_band += 0.45 * v;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new reso_bleep_state();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<reso_bleep_state*>(handle);
}

void synaps_mod_reset_state(reso_bleep_state* s, uint64_t seed) {
    if (!s) return;
    s->phase = 0.0;
    s->mod_phase = 0.0;
    s->env_amp = 0.0;
    s->env_pit = 0.0;
    s->gate_level = 0.0;
    s->trig_vel = 0.0;
    s->gate_active = 0;
    s->svf_low = 0.0;
    s->svf_band = 0.0;
    s->lp_dc = 0.0;
    std::memset(s->delay_l, 0, sizeof(s->delay_l));
    std::memset(s->delay_r, 0, sizeof(s->delay_r));
    s->dly_idx = 0;
    s->sample_counter = 0;
    s->rng = (seed != 0u) ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x517CC1B7u) : 0x517CC1B7u;
    if (s->rng == 0u) s->rng = 0x517CC1B7u;
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<reso_bleep_state*>(handle);
    if (!s || !key || !std::isfinite(value)) return;
    const float v = clampf(value, 0.0f, 1.0f);

    if (std::strcmp(key, "pitch") == 0 || std::strcmp(key, "freq") == 0 || std::strcmp(key, "tune") == 0) {
        s->p_pitch = v;
        s->trig_note_hz = 140.0 * std::pow(25.0, static_cast<double>(v));
    } else if (std::strcmp(key, "decay") == 0 || std::strcmp(key, "rate") == 0) {
        s->p_decay = v;
    } else if (std::strcmp(key, "sweep") == 0 || std::strcmp(key, "coupling") == 0) {
        s->p_sweep = v;
    } else if (std::strcmp(key, "reso") == 0 || std::strcmp(key, "resonance") == 0) {
        s->p_reso = v;
    } else if (std::strcmp(key, "fm") == 0 || std::strcmp(key, "drive") == 0) {
        s->p_fm = v;
    } else if (std::strcmp(key, "tone") == 0 || std::strcmp(key, "cutoff") == 0) {
        s->p_tone = v;
    } else if (std::strcmp(key, "space") == 0 || std::strcmp(key, "mix") == 0) {
        s->p_space = v;
    }
}

static void render_range(
    reso_bleep_state* s,
    float* left,
    float* right,
    int start_frame,
    int count
) {
    if (!s || !left || !right || count <= 0) return;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;

    const double base_hz = clampd(s->trig_note_hz, 80.0, 6400.0);
    const double decay_s = 0.018 + std::pow(static_cast<double>(s->p_decay), 1.55) * 0.402;
    const double amp_coeff = std::exp(-1.0 / (decay_s * sr));

    const double sweep_amt = static_cast<double>(s->p_sweep);
    const double pit_decay_s = 0.006 + (1.0 - sweep_amt * 0.7) * 0.035;
    const double pit_coeff = std::exp(-1.0 / (pit_decay_s * sr));

    const double q_damp = 0.42 - 0.36 * static_cast<double>(s->p_reso);
    const double fm_amt = static_cast<double>(s->p_fm);
    const double tone_amt = static_cast<double>(s->p_tone);
    const double space_amt = static_cast<double>(s->p_space);

    const double dc_a = 1.0 - std::exp(-two_pi * 24.0 / sr);
    const double gate_target = s->gate_active ? 1.0 : 0.0;
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 500.0 : 60.0) / sr);

    const int dly_l_tap = 341 + static_cast<int>(space_amt * 900.0);
    const int dly_r_tap = 587 + static_cast<int>(space_amt * 1100.0);
    const double fb = (s->env_amp > 1e-6 || s->gate_active) ? (0.18 + 0.30 * space_amt) : 0.0;

    for (int i = 0; i < count; ++i) {
        const int idx = start_frame + i;
        s->sample_counter++;

        s->gate_level += gate_a * (gate_target - s->gate_level);
        const double sustain_env = s->gate_active ? (0.08 * s->gate_level * s->trig_vel) : 0.0;
        const double env = std::max(s->env_amp, sustain_env);

        const double chirp_mult = 1.0 + sweep_amt * 2.4 * (s->env_pit * s->env_pit);
        const double f_inst = clampd(base_hz * chirp_mult, 40.0, sr * 0.42);

        s->mod_phase += (f_inst * 2.7182818) / sr;
        if (s->mod_phase >= 1.0) s->mod_phase -= std::floor(s->mod_phase);
        const double fm_sig = std::sin(two_pi * s->mod_phase) * fm_amt * 1.35 * env;

        s->phase += f_inst / sr;
        if (s->phase >= 1.0) s->phase -= std::floor(s->phase);
        const double osc = std::sin(two_pi * s->phase + fm_sig);

        const double imp = (s->env_amp > 0.02) ? fast_noise(s) * 0.25 * s->env_pit : 0.0;
        const double exc = (osc * 0.72 + imp) * env;

        const double active_gate = (env > 1e-6 || s->gate_active) ? 1.0 : 0.0;
        const double f_cut = clampd(two_pi * (f_inst * (1.0 + 1.4 * tone_amt)) / sr, 0.005, 0.95);
        const double damp_eff = std::max(0.28, q_damp);
        const double svf_high = exc - s->svf_low - damp_eff * s->svf_band;
        s->svf_band = clampd((s->svf_band + f_cut * svf_high) * (active_gate ? 0.9995 : 0.985), -2.0, 2.0);
        s->svf_low  = clampd((s->svf_low  + f_cut * s->svf_band) * (active_gate ? 0.9995 : 0.985), -2.0, 2.0);

        double dry = active_gate
            ? std::tanh((s->svf_band * 0.85 + osc * 0.35) * (1.0 + 1.4 * fm_amt)) * 0.72
            : 0.0;

        // DC-Blocker
        s->lp_dc += dc_a * (dry - s->lp_dc);
        dry -= s->lp_dc;
        if (s->env_amp < 1e-7 && !s->gate_active) {
            s->svf_low *= 0.999;
            s->svf_band *= 0.999;
        }

        // Kurzes Stereo-Ping-Echo fuer Bleep-Tiefe
        const int r_l = (s->dly_idx + 2048 - dly_l_tap) & 2047;
        const int r_r = (s->dly_idx + 2048 - dly_r_tap) & 2047;
        const double echo_l = s->delay_l[r_l];
        const double echo_r = s->delay_r[r_r];

        s->delay_l[s->dly_idx] = std::tanh(dry * 0.85 + echo_r * fb);
        s->delay_r[s->dly_idx] = std::tanh(dry * 0.70 + echo_l * fb);
        s->dly_idx = (s->dly_idx + 1) & 2047;

        const double pan = 0.25 * space_amt * (echo_l - echo_r);
        const double out_l = clampd(dry + space_amt * 0.55 * echo_l + pan, -1.0, 1.0);
        const double out_r = clampd(dry + space_amt * 0.55 * echo_r - pan, -1.0, 1.0);

        left[idx]  = static_cast<float>(std::isfinite(out_l) ? out_l : 0.0);
        right[idx] = static_cast<float>(std::isfinite(out_r) ? out_r : 0.0);

        s->env_amp *= amp_coeff;
        s->env_pit *= pit_coeff;
    }
}

void synaps_mod_process_stereo(void* handle, float* left, float* right, int num_frames) {
    auto* s = static_cast<reso_bleep_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    render_range(s, left, right, 0, num_frames);
}

} // extern "C"

/* W5_ABI_ADAPTER */

struct synaps_dsp_instance {
    reso_bleep_state* st;
    double sr;
    uint32_t max_block;
    float params[BLEEP_PARAM_COUNT];
};

namespace {

struct ParamSpec {
    const char* id;
    const char* name;
    const char* unit;
    float default_val;
    uint32_t curve;
};

constexpr ParamSpec kParamSpecs[BLEEP_PARAM_COUNT] = {
    {"pitch", "Pitch",        "norm", 0.45f, SYNAPS_DSP_CURVE_LINEAR},
    {"decay", "Decay",        "norm", 0.30f, SYNAPS_DSP_CURVE_EXP},
    {"sweep", "Chirp Sweep",  "norm", 0.62f, SYNAPS_DSP_CURVE_LINEAR},
    {"reso",  "Resonance",    "norm", 0.68f, SYNAPS_DSP_CURVE_LINEAR},
    {"fm",    "FM / Click",   "norm", 0.24f, SYNAPS_DSP_CURVE_LINEAR},
    {"tone",  "Tone",         "norm", 0.55f, SYNAPS_DSP_CURVE_LINEAR},
    {"space", "Ping Space",   "norm", 0.22f, SYNAPS_DSP_CURVE_LINEAR},
};

static void apply_params_to_state(synaps_dsp_instance* inst) {
    if (!inst || !inst->st) return;
    for (uint32_t i = 0; i < BLEEP_PARAM_COUNT; ++i) {
        synaps_mod_set_param(inst->st, kParamSpecs[i].id, inst->params[i]);
    }
}

} // namespace

extern "C" {

static synaps_dsp_status_t w5_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new synaps_dsp_instance();
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    inst->max_block = max_block ? max_block : 4096;
    inst->st = static_cast<reso_bleep_state*>(synaps_mod_create(inst->sr));
    if (!inst->st) {
        delete inst;
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0; i < BLEEP_PARAM_COUNT; ++i) {
        inst->params[i] = kParamSpecs[i].default_val;
    }
    apply_params_to_state(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void w5_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    if (inst->st) synaps_mod_destroy(inst->st);
    delete inst;
}

static synaps_dsp_status_t w5_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst || !inst->st) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_mod_reset_state(inst->st, seed);
    apply_params_to_state(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst || !inst->st) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    if (max_block) inst->max_block = max_block;
    inst->st->sr = inst->sr;
    synaps_mod_reset_state(inst->st, 0);
    apply_params_to_state(inst);
    return SYNAPS_DSP_OK;
}

static void w5_get_io(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0;
    out->audio_outputs = 2;
    out->mod_inputs = 0;
    out->mod_outputs = 0;
    out->max_block_size = inst ? inst->max_block : 4096;
}

static uint32_t w5_param_count(const synaps_dsp_instance_t*) {
    return BLEEP_PARAM_COUNT;
}

static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= BLEEP_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const ParamSpec& spec = kParamSpecs[idx];
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", spec.id);
    std::snprintf(out->name, sizeof(out->name), "%s", spec.name);
    std::snprintf(out->unit, sizeof(out->unit), "%s", spec.unit);
    std::snprintf(out->group, sizeof(out->group), "Bleep");
    out->min_val = 0.0f;
    out->max_val = 1.0f;
    out->default_val = spec.default_val;
    out->step_val = 0.01f;
    out->curve = spec.curve;
    out->flags = SYNAPS_DSP_PARAM_NONE;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float v) {
    if (!inst || !inst->st || idx >= BLEEP_PARAM_COUNT || !std::isfinite(v)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    const float clamped = clampf(v, 0.0f, 1.0f);
    inst->params[idx] = clamped;
    synaps_mod_set_param(inst->st, kParamSpecs[idx].id, clamped);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    if (!inst || idx >= BLEEP_PARAM_COUNT) return 0.0f;
    return inst->params[idx];
}

static synaps_dsp_status_t w5_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->st || !ctx || !ctx->audio_out || ctx->num_frames == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;

    const int n = static_cast<int>(ctx->num_frames);
    std::memset(l, 0, sizeof(float) * static_cast<size_t>(n));
    if (r != l) std::memset(r, 0, sizeof(float) * static_cast<size_t>(n));

    if (!ctx->events || ctx->num_events == 0) {
        render_range(inst->st, l, r, 0, n);
        return SYNAPS_DSP_OK;
    }

    struct IndexedEvent {
        uint32_t offset;
        uint32_t order;
        synaps_dsp_event_t ev;
    };
    const uint32_t ev_count = std::min<uint32_t>(ctx->num_events, 256u);
    IndexedEvent sorted[256];
    for (uint32_t i = 0; i < ev_count; ++i) {
        sorted[i].offset = std::min<uint32_t>(ctx->events[i].sample_offset, ctx->num_frames);
        sorted[i].order = i;
        sorted[i].ev = ctx->events[i];
    }
    std::sort(sorted, sorted + ev_count, [](const IndexedEvent& a, const IndexedEvent& b) {
        if (a.offset != b.offset) return a.offset < b.offset;
        return a.order < b.order;
    });

    uint32_t cursor = 0;
    for (uint32_t i = 0; i < ev_count; ++i) {
        const uint32_t pos = sorted[i].offset;
        if (pos > cursor) {
            render_range(inst->st, l, r, static_cast<int>(cursor), static_cast<int>(pos - cursor));
            cursor = pos;
        }
        const auto& ev = sorted[i].ev;
        switch (ev.type) {
            case SYNAPS_DSP_EVENT_NOTE_ON: {
                float vel = ev.value;
                if (vel <= 0.0f && ev.data2 > 0) vel = clampf(static_cast<float>(ev.data2) / 127.0f, 0.05f, 1.0f);
                if (vel <= 0.0f) vel = 0.85f;
                const double hz = (ev.data1 > 0) ? midi_note_to_hz(ev.data1) : inst->st->trig_note_hz;
                bleep_trigger_voice(inst->st, vel, hz, false);
                break;
            }
            case SYNAPS_DSP_EVENT_NOTE_OFF: {
                if (ev.data1 <= 0) inst->st->gate_active = 0;
                break;
            }
            case SYNAPS_DSP_EVENT_GATE: {
                const float g = (ev.value != 0.0f) ? ev.value : static_cast<float>(ev.data2);
                if (g > 0.05f) {
                    const double hz = (ev.data1 > 0) ? midi_note_to_hz(ev.data1) : inst->st->trig_note_hz;
                    bleep_trigger_voice(inst->st, clampf(g, 0.05f, 1.0f), hz, true);
                } else {
                    inst->st->gate_active = 0;
                }
                break;
            }
            case SYNAPS_DSP_EVENT_PITCH_CV: {
                const float v = clampf(ev.value, 0.0f, 1.0f);
                inst->params[0] = v;
                synaps_mod_set_param(inst->st, "pitch", v);
                break;
            }
            case SYNAPS_DSP_EVENT_CC: {
                if (ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < BLEEP_PARAM_COUNT) {
                    const uint32_t slot = static_cast<uint32_t>(ev.data1);
                    const float v = clampf(ev.value, 0.0f, 1.0f);
                    inst->params[slot] = v;
                    synaps_mod_set_param(inst->st, kParamSpecs[slot].id, v);
                }
                break;
            }
            default:
                break;
        }
    }

    if (cursor < ctx->num_frames) {
        render_range(inst->st, l, r, static_cast<int>(cursor), static_cast<int>(ctx->num_frames - cursor));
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
