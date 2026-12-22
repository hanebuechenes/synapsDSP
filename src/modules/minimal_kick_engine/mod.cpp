#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

extern "C" {

enum : uint32_t {
    KICK_PARAM_COUNT = 8u
};

struct minimal_kick_engine_state {
    double sr = 48000.0;

    // Synthese-Zustand
    double phase = 0.0;
    double sub_phase = 0.0;
    double env_amp = 0.0;
    double env_pit = 0.0;
    double env_clk = 0.0;
    double gate_level = 0.0;
    double trig_vel = 0.0;
    double trig_note_hz = 54.0;
    int trig_pending = 0;
    int gate_active = 0;

    // Filter & DC-Blocker
    double lp_dc = 0.0;
    double svf_ic1 = 0.0;
    double svf_ic2 = 0.0;
    double tilt_lp = 0.0;
    double rumble_lp = 0.0;

    // PRNG (Xorshift32)
    uint32_t rng = 0x13579BDFu;
    uint64_t sample_counter = 0;

    // Normalisierte Parameter [0..1]
    float p_pitch = 0.22f;    // Grundton / Tune (36..95 Hz bzw. Note-Override)
    float p_decay = 0.38f;    // Body-Decay (45 ms .. 900 ms)
    float p_punch = 0.55f;    // Pitch-Sweep-Tiefe & -Tempo
    float p_click = 0.30f;    // Transient / BP-Noise-Click
    float p_drive = 0.32f;    // Asymmetrischer Drive / Wavefold
    float p_sub = 0.28f;      // Sub-Harmonik / Oktav-Body
    float p_tone = 0.58f;     // High-End-Tilt / Click-Filter
    float p_rumble = 0.14f;   // Sub-Tail / Stereo-Micro-Width
};

static inline double clampd(double x, double lo, double hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float clampf(float x, float lo, float hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline double fast_noise(minimal_kick_engine_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<double>(x) / 2147483648.0) - 1.0;
}

static inline double soft_asym_drive(double x, double drv) {
    const double g = 1.0 + drv * 5.5;
    const double bias = 0.08 * drv;
    const double y = std::tanh(x * g + bias) - std::tanh(bias);
    const double fold = 0.18 * drv * std::sin(y * 3.141592653589793);
    return std::tanh(y + fold);
}

static inline void kick_trigger_voice(minimal_kick_engine_state* s, double vel, double note_hz, bool from_gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (note_hz > 15.0) {
        s->trig_note_hz = clampd(note_hz, 24.0, 220.0);
    }
    s->env_amp = std::max(s->env_amp * 0.35, v);
    s->env_pit = 0.55 + 0.45 * v;
    s->env_clk = v;
    s->gate_active = from_gate ? 1 : s->gate_active;
    s->gate_level = from_gate ? 1.0 : std::max(s->gate_level, v);
    // Phasen-Reset nur bei sauberem Velocity-Hit fuer knackigen Minimal-Punch
    s->phase = 0.0;
    s->sub_phase = 0.0;
    s->trig_pending = 0;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new minimal_kick_engine_state();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<minimal_kick_engine_state*>(handle);
}

void synaps_mod_reset_state(minimal_kick_engine_state* s, uint64_t seed) {
    if (!s) return;
    s->phase = 0.0;
    s->sub_phase = 0.0;
    s->env_amp = 0.0;
    s->env_pit = 0.0;
    s->env_clk = 0.0;
    s->gate_level = 0.0;
    s->trig_vel = 0.0;
    s->trig_pending = 0;
    s->gate_active = 0;
    s->lp_dc = 0.0;
    s->svf_ic1 = 0.0;
    s->svf_ic2 = 0.0;
    s->tilt_lp = 0.0;
    s->rumble_lp = 0.0;
    s->sample_counter = 0;
    s->rng = (seed != 0u) ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x13579BDFu) : 0x13579BDFu;
    if (s->rng == 0u) s->rng = 0x13579BDFu;
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<minimal_kick_engine_state*>(handle);
    if (!s || !key || !std::isfinite(value)) return;
    const float v = clampf(value, 0.0f, 1.0f);

    if (std::strcmp(key, "pitch") == 0 || std::strcmp(key, "tune") == 0 || std::strcmp(key, "freq") == 0) {
        s->p_pitch = v;
        s->trig_note_hz = 36.0 + v * 59.0;
    } else if (std::strcmp(key, "decay") == 0 || std::strcmp(key, "rate") == 0) {
        s->p_decay = v;
    } else if (std::strcmp(key, "punch") == 0 || std::strcmp(key, "coupling") == 0) {
        s->p_punch = v;
    } else if (std::strcmp(key, "click") == 0 || std::strcmp(key, "mix") == 0) {
        s->p_click = v;
    } else if (std::strcmp(key, "drive") == 0) {
        s->p_drive = v;
    } else if (std::strcmp(key, "sub") == 0) {
        s->p_sub = v;
    } else if (std::strcmp(key, "tone") == 0 || std::strcmp(key, "cutoff") == 0) {
        s->p_tone = v;
    } else if (std::strcmp(key, "rumble") == 0 || std::strcmp(key, "space") == 0) {
        s->p_rumble = v;
    }
}

static void render_range(
    minimal_kick_engine_state* s,
    float* left,
    float* right,
    int start_frame,
    int count
) {
    if (!s || !left || !right || count <= 0) return;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;

    const double base_hz = 36.0 + static_cast<double>(s->p_pitch) * 59.0;
    const double decay_s = 0.045 + std::pow(static_cast<double>(s->p_decay), 1.65) * 0.855;
    const double amp_coeff = std::exp(-1.0 / (decay_s * sr));

    const double punch_amt = static_cast<double>(s->p_punch);
    const double pitch_decay_s = 0.011 + (1.0 - punch_amt * 0.65) * 0.032;
    const double pit_coeff = std::exp(-1.0 / (pitch_decay_s * sr));

    const double click_amt = static_cast<double>(s->p_click);
    const double clk_coeff = std::exp(-1.0 / (0.0045 * sr));

    const double drive_amt = static_cast<double>(s->p_drive);
    const double sub_amt = static_cast<double>(s->p_sub);
    const double tone_hz = 700.0 + std::pow(static_cast<double>(s->p_tone), 1.4) * 11500.0;
    const double tone_a = 1.0 - std::exp(-two_pi * tone_hz / sr);
    const double rumble_amt = static_cast<double>(s->p_rumble);
    const double rumble_a = 1.0 - std::exp(-two_pi * 115.0 / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 22.0 / sr);

    const double gate_target = s->gate_active ? 1.0 : 0.0;
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 400.0 : 45.0) / sr);

    for (int i = 0; i < count; ++i) {
        const int idx = start_frame + i;
        s->sample_counter++;

        s->gate_level += gate_a * (gate_target - s->gate_level);
        const double sustain_floor = s->gate_active ? (0.06 * s->gate_level * s->trig_vel) : 0.0;

        const double env = std::max(s->env_amp, sustain_floor);
        const double pit_env = s->env_pit;
        const double clk_env = s->env_clk;

        const double sweep_hz = (90.0 + 260.0 * punch_amt) * (pit_env * pit_env);
        const double f_inst = clampd(base_hz + sweep_hz, 24.0, sr * 0.42);

        s->phase += f_inst / sr;
        if (s->phase >= 1.0) s->phase -= std::floor(s->phase);

        s->sub_phase += (f_inst * 0.5) / sr;
        if (s->sub_phase >= 1.0) s->sub_phase -= std::floor(s->sub_phase);

        const double body = std::sin(two_pi * s->phase);
        const double harm2 = 0.16 * drive_amt * std::sin(two_pi * s->phase * 2.0);
        const double sub_osc = sub_amt * 0.45 * std::sin(two_pi * s->sub_phase);

        const double nz = fast_noise(s);
        const double f_bp = clampd((1800.0 + 3800.0 * punch_amt) / sr, 0.01, 0.45);
        s->svf_ic1 += f_bp * (nz - s->svf_ic1 - 0.55 * s->svf_ic2);
        s->svf_ic2 += f_bp * s->svf_ic1;
        const double click = (s->svf_ic1 * 0.75 + nz * 0.25) * clk_env * click_amt * 0.85;

        double core = (body + harm2 + sub_osc) * env + click;

        // Sanfter Sub-Rumble-Anteil (lowpassed)
        s->rumble_lp += rumble_a * (core * 0.45 - s->rumble_lp);
        core += rumble_amt * s->rumble_lp * 0.55;

        double shaped = soft_asym_drive(core, drive_amt) * 0.88;

        // Tilt/Tone-Filter fuer Click-Kontrolle
        s->tilt_lp += tone_a * (shaped - s->tilt_lp);
        shaped = s->tilt_lp + (shaped - s->tilt_lp) * (0.35 + 0.65 * static_cast<double>(s->p_tone));

        // DC-Blocker
        s->lp_dc += dc_a * (shaped - s->lp_dc);
        shaped -= s->lp_dc;

        if (!std::isfinite(shaped)) shaped = 0.0;

        // Minimal-Stereo: Bass mono-stabil, minimale Transienten-Breite durch Rumble-Diff
        const double width_diff = (shaped - s->rumble_lp) * (0.04 * rumble_amt);
        const float out_l = static_cast<float>(clampd(shaped + width_diff, -1.0, 1.0));
        const float out_r = static_cast<float>(clampd(shaped - width_diff, -1.0, 1.0));
        left[idx] = out_l;
        right[idx] = out_r;

        s->env_amp *= amp_coeff;
        s->env_pit *= pit_coeff;
        s->env_clk *= clk_coeff;
    }
}

void synaps_mod_process_stereo(void* handle, float* left, float* right, int num_frames) {
    auto* s = static_cast<minimal_kick_engine_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    render_range(s, left, right, 0, num_frames);
}

struct synaps_dsp_api_v1 {
    uint32_t abi_version;
    const char* name;
    void* (*create)(double);
    void (*destroy)(void*);
    void (*set_param)(void*, const char*, float);
    void (*process_stereo)(void*, float*, float*, int);
};

const void* legacy_synaps_dsp_get_api(void) {
    static const synaps_dsp_api_v1 api = {
        1u, "minimal_kick_engine",
        &synaps_mod_create, &synaps_mod_destroy,
        &synaps_mod_set_param, &synaps_mod_process_stereo
    };
    return &api;
}

void* synaps_dsp_entry(void) {
    return const_cast<void*>(legacy_synaps_dsp_get_api());
}

} // extern "C"

/* W5_ABI_ADAPTER */

struct synaps_dsp_instance {
    minimal_kick_engine_state* st;
    double sr;
    uint32_t max_block;
    float params[KICK_PARAM_COUNT];
};

namespace {

struct ParamSpec {
    const char* id;
    const char* name;
    const char* unit;
    float default_val;
    uint32_t curve;
};

constexpr ParamSpec kParamSpecs[KICK_PARAM_COUNT] = {
    {"pitch",  "Pitch / Tune",  "norm", 0.22f, SYNAPS_DSP_CURVE_LINEAR},
    {"decay",  "Body Decay",    "norm", 0.38f, SYNAPS_DSP_CURVE_EXP},
    {"punch",  "Sweep Punch",   "norm", 0.55f, SYNAPS_DSP_CURVE_LINEAR},
    {"click",  "Click Level",   "norm", 0.30f, SYNAPS_DSP_CURVE_LINEAR},
    {"drive",  "Drive / Fold",  "norm", 0.32f, SYNAPS_DSP_CURVE_LINEAR},
    {"sub",    "Sub Harmonic",  "norm", 0.28f, SYNAPS_DSP_CURVE_LINEAR},
    {"tone",   "Tone / Tilt",   "norm", 0.58f, SYNAPS_DSP_CURVE_LINEAR},
    {"rumble", "Rumble / Width","norm", 0.14f, SYNAPS_DSP_CURVE_LINEAR},
};

static double midi_note_to_hz(int32_t note) {
    const double n = clampd(static_cast<double>(note), 12.0, 96.0);
    return 440.0 * std::pow(2.0, (n - 69.0) / 12.0);
}

static void apply_params_to_state(synaps_dsp_instance* inst) {
    if (!inst || !inst->st) return;
    for (uint32_t i = 0; i < KICK_PARAM_COUNT; ++i) {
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
    inst->st = static_cast<minimal_kick_engine_state*>(synaps_mod_create(inst->sr));
    if (!inst->st) {
        delete inst;
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0; i < KICK_PARAM_COUNT; ++i) {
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
    return KICK_PARAM_COUNT;
}

static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= KICK_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const ParamSpec& spec = kParamSpecs[idx];
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", spec.id);
    std::snprintf(out->name, sizeof(out->name), "%s", spec.name);
    std::snprintf(out->unit, sizeof(out->unit), "%s", spec.unit);
    std::snprintf(out->group, sizeof(out->group), "Kick");
    out->min_val = 0.0f;
    out->max_val = 1.0f;
    out->default_val = spec.default_val;
    out->step_val = 0.01f;
    out->curve = spec.curve;
    out->flags = SYNAPS_DSP_PARAM_NONE;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float v) {
    if (!inst || !inst->st || idx >= KICK_PARAM_COUNT || !std::isfinite(v)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    const float clamped = clampf(v, 0.0f, 1.0f);
    inst->params[idx] = clamped;
    synaps_mod_set_param(inst->st, kParamSpecs[idx].id, clamped);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    if (!inst || idx >= KICK_PARAM_COUNT) return 0.0f;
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
                const double hz = (ev.data1 > 0) ? midi_note_to_hz(ev.data1) : (36.0 + inst->params[0] * 59.0);
                kick_trigger_voice(inst->st, vel, hz, false);
                break;
            }
            case SYNAPS_DSP_EVENT_NOTE_OFF: {
                if (ev.data1 <= 0) inst->st->gate_active = 0;
                break;
            }
            case SYNAPS_DSP_EVENT_GATE: {
                const float g = (ev.value != 0.0f) ? ev.value : static_cast<float>(ev.data2);
                if (g > 0.05f) {
                    const double hz = (ev.data1 > 0) ? midi_note_to_hz(ev.data1) : (36.0 + inst->params[0] * 59.0);
                    kick_trigger_voice(inst->st, clampf(g, 0.05f, 1.0f), hz, true);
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
                if (ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < KICK_PARAM_COUNT) {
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
