#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DH_TWO_PI       6.28318530717958647692f
#define DH_DEFAULT_SEED 1337ULL
#define DH_NUM_OSC      6

typedef enum dh_param_idx {
    PARAM_NOTE = 0,
    PARAM_DECAY,
    PARAM_METAL,
    PARAM_NOISE,
    PARAM_HPF,
    PARAM_LPF,
    PARAM_INHARM,
    PARAM_STEREO,
    PARAM_DRIVE,
    PARAM_LEVEL,
    PARAM_COUNT
} dh_param_idx_t;

typedef struct dh_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float pitch_cv;
    float velocity;
    int gate_high;
    int external_events_seen;
    int last_trig_high;

    double step_phase;
    double phases[DH_NUM_OSC];

    float env;
    float snap_env;

    float noise_lp_l;
    float noise_lp_r;
    float hp_lp_l;
    float hp_lp_r;
    float out_lp_l;
    float out_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} dh_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "note",   "Note",   "midi", "core",   0.0f, 127.0f, 72.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "decay",  "Decay",  "",     "env",    0.0f,   1.0f, 0.22f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "metal",  "Metal",  "",     "osc",    0.0f,   1.0f, 0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "noise",  "Noise",  "",     "osc",    0.0f,   1.0f, 0.66f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "hpf",    "HPF",    "",     "filter", 0.0f,   1.0f, 0.56f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lpf",    "LPF",    "",     "filter", 0.0f,   1.0f, 0.74f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "inharm", "Inharm", "",     "osc",    0.0f,   1.0f, 0.44f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "stereo", "Stereo", "",     "space",  0.0f,   1.0f, 0.36f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "drive",  "Drive",  "",     "sat",    0.0f,   1.0f, 0.22f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",  "Level",  "",     "out",    0.0f,   1.5f, 0.80f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline double wrap_unit_d(double p) {
    if (!isfinite(p)) return 0.0;
    double x = fmod(p, 1.0);
    if (x < 0.0) x += 1.0;
    return x;
}

static inline float midi_to_hz(float note) {
    float n = clampf(note, 0.0f, 127.0f);
    return 440.0f * powf(2.0f, (n - 69.0f) / 12.0f);
}

static inline float soft_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.0f, 1.0f);
    float g = 1.0f + d * 3.0f;
    float y = tanhf(x * g);
    float norm = tanhf(g);
    return (norm > 1e-4f) ? (y / norm) : y;
}

static inline float soft_limit(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float a = fabsf(x);
    float k = ceiling * 0.74f;
    if (a <= k) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = a - k;
    float span = ceiling - k;
    return sign * (k + span * (over / (over + span * 1.05f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng_unit(dh_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return ((float)((r >> 40) & 0x00ffffffULL) / 8388608.0f) - 1.0f;
}

static void dh_retrigger(dh_inst_t* inst, float vel) {
    inst->velocity = clampf(vel, 0.15f, 1.0f);
    inst->env = 1.0f;
    inst->snap_env = 1.0f;
}

static void dh_reset_state(dh_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : DH_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pitch_cv = 0.0f;
    inst->velocity = 0.85f;
    inst->gate_high = 0;
    inst->external_events_seen = 0;
    inst->last_trig_high = 0;

    inst->step_phase = 0.0;
    for (int o = 0; o < DH_NUM_OSC; ++o) {
        inst->phases[o] = 0.0;
    }

    inst->env = 0.0f;
    inst->snap_env = 0.0f;

    inst->noise_lp_l = 0.0f;
    inst->noise_lp_r = 0.0f;
    inst->hp_lp_l = 0.0f;
    inst->hp_lp_r = 0.0f;
    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    dh_retrigger(inst, 0.85f);
}

static void dh_handle_events(dh_inst_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!ctx || !ctx->events || ctx->num_events == 0u) return;
    inst->external_events_seen = 1;
    for (uint32_t i = 0u; i < ctx->num_events; ++i) {
        const synaps_dsp_event_t* ev = &ctx->events[i];
        switch (ev->type) {
            case SYNAPS_DSP_EVENT_NOTE_ON:
                if (ev->data2 > 0) {
                    inst->params[PARAM_NOTE] = clampf((float)ev->data1, 0.0f, 127.0f);
                    inst->gate_high = 1;
                    dh_retrigger(inst, (float)ev->data2 / 127.0f);
                } else {
                    inst->gate_high = 0;
                }
                break;
            case SYNAPS_DSP_EVENT_NOTE_OFF:
                inst->gate_high = 0;
                break;
            case SYNAPS_DSP_EVENT_GATE: {
                int high = (ev->value > 0.5f) || (ev->data2 > 0);
                if (high && !inst->gate_high) {
                    dh_retrigger(inst, (ev->value > 0.0f) ? ev->value : 0.85f);
                }
                inst->gate_high = high;
                break;
            }
            case SYNAPS_DSP_EVENT_PITCH_CV:
                if (isfinite(ev->value)) {
                    inst->pitch_cv = clampf(ev->value, -48.0f, 48.0f);
                }
                break;
            case SYNAPS_DSP_EVENT_CC:
                if (ev->data1 >= 0 && (uint32_t)ev->data1 < PARAM_COUNT) {
                    uint32_t p = (uint32_t)ev->data1;
                    inst->params[p] = clampf(ev->value, g_params[p].min_val, g_params[p].max_val);
                }
                break;
            default:
                break;
        }
    }
}

static synaps_dsp_status_t dh_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dh_inst_t* inst = (dh_inst_t*)calloc(1u, sizeof(dh_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    dh_reset_state(inst, DH_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void dh_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t dh_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    dh_reset_state((dh_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dh_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dh_inst_t* inst = (dh_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    dh_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void dh_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const dh_inst_t* inst = (const dh_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 4096u;
}

static uint32_t dh_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t dh_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dh_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    dh_inst_t* inst = (dh_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float dh_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const dh_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t dh_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || ctx->num_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dh_inst_t* inst = (dh_inst_t*)instance;
    dh_handle_events(inst, ctx);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float smooth_coeff = clampf(DH_TWO_PI * 28.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-DH_TWO_PI * 20.0f * inv_sr);

    static const float kRatios[DH_NUM_OSC] = { 1.0f, 1.342f, 1.573f, 1.891f, 2.217f, 2.743f };

    for (uint32_t i = 0u; i < ctx->num_frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        int trig_high = (fabsf(cv1) > 0.85f || fabsf(cv2) > 0.85f) ? 1 : 0;
        if (trig_high && !inst->last_trig_high) {
            dh_retrigger(inst, 0.90f);
        }
        inst->last_trig_high = trig_high;

        float note      = clampf(inst->smooth[PARAM_NOTE] + inst->pitch_cv + cv0 * 12.0f, 48.0f, 108.0f);
        float decay_n   = clampf(inst->smooth[PARAM_DECAY] + cv1 * 0.25f, 0.0f, 1.0f);
        float metal_amt = clampf(inst->smooth[PARAM_METAL] + cv3 * 0.25f, 0.0f, 1.0f);
        float noise_amt = clampf(inst->smooth[PARAM_NOISE], 0.0f, 1.0f);
        float hpf_n     = clampf(inst->smooth[PARAM_HPF] + cv2 * 0.25f, 0.0f, 1.0f);
        float lpf_n     = clampf(inst->smooth[PARAM_LPF], 0.0f, 1.0f);
        float inharm    = clampf(inst->smooth[PARAM_INHARM], 0.0f, 1.0f);
        float stereo    = clampf(inst->smooth[PARAM_STEREO], 0.0f, 1.0f);
        float drive     = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.5f);

        if (level <= 0.005f) {
            out_l[i] = 0.0f;
            if (out_r) out_r[i] = 0.0f;
            continue;
        }

        /* Im Test-/Standalone-Modus ohne externe Events: treibender Deep-Techno-Hat-Groove */
        if (!inst->external_events_seen) {
            double groove_hz = 6.30;
            inst->step_phase += groove_hz / sr;
            if (inst->step_phase >= 1.0) {
                inst->step_phase -= floor(inst->step_phase);
                dh_retrigger(inst, 0.86f);
            }
        }

        float base_hz = clampf(midi_to_hz(note), 240.0f, 3600.0f);

        float tau_s      = 0.015f + powf(decay_n, 1.95f) * 0.58f;
        float snap_tau_s = 0.0018f + (1.0f - hpf_n) * 0.0035f;
        float env_coeff  = expf(-1.0f / (tau_s * (float)sr));
        float snap_coeff = expf(-1.0f / (snap_tau_s * (float)sr));

        float spread = 1.0f + inharm * 0.28f;
        float metal_l = 0.0f;
        float metal_r = 0.0f;

        for (int o = 0; o < DH_NUM_OSC; ++o) {
            float det_l = 1.0f - 0.008f * stereo * ((o % 2 == 0) ? 1.0f : -1.0f);
            float det_r = 1.0f + 0.008f * stereo * ((o % 2 == 0) ? 1.0f : -1.0f);
            float ratio = kRatios[o] * (1.0f + ((float)o - 2.5f) * 0.05f * (spread - 1.0f));
            float f_osc = clampf(base_hz * ratio, 120.0f, 14000.0f);

            inst->phases[o] = wrap_unit_d(inst->phases[o] + (double)f_osc / sr);
            float sq_l = (wrap_unit_d(inst->phases[o] + 0.012 * (double)stereo * (o % 3)) < 0.5) ? 0.32f : -0.32f;
            float sq_r = (wrap_unit_d(inst->phases[o] - 0.012 * (double)stereo * ((o + 1) % 3)) < 0.5) ? 0.32f : -0.32f;

            metal_l += sq_l * det_l;
            metal_r += sq_r * det_r;
        }
        metal_l *= (1.0f / (float)DH_NUM_OSC);
        metal_r *= (1.0f / (float)DH_NUM_OSC);

        float w_l = rng_unit(inst);
        float w_r = rng_unit(inst);
        float n_lp_a = clampf(DH_TWO_PI * (3200.0f + lpf_n * 9500.0f) * inv_sr, 0.05f, 0.96f);
        inst->noise_lp_l += n_lp_a * (w_l - inst->noise_lp_l);
        inst->noise_lp_r += n_lp_a * (w_r - inst->noise_lp_r);

        float raw_l = metal_l * (0.30f + 1.15f * metal_amt) + inst->noise_lp_l * (0.25f + 1.10f * noise_amt) + inst->snap_env * 0.32f;
        float raw_r = metal_r * (0.30f + 1.15f * metal_amt) + inst->noise_lp_r * (0.25f + 1.10f * noise_amt) + inst->snap_env * 0.32f;

        float hpf_hz_l = clampf(1100.0f * powf(2.0f, hpf_n * 3.1f) * (1.0f - 0.08f * stereo), 600.0f, 12000.0f);
        float hpf_hz_r = clampf(1100.0f * powf(2.0f, hpf_n * 3.1f) * (1.0f + 0.08f * stereo), 600.0f, 12000.0f);
        float hp_a_l = clampf(1.0f - expf(-DH_TWO_PI * hpf_hz_l * inv_sr), 0.02f, 0.95f);
        float hp_a_r = clampf(1.0f - expf(-DH_TWO_PI * hpf_hz_r * inv_sr), 0.02f, 0.95f);

        inst->hp_lp_l += hp_a_l * (raw_l - inst->hp_lp_l);
        inst->hp_lp_r += hp_a_r * (raw_r - inst->hp_lp_r);
        float hp_l = raw_l - inst->hp_lp_l;
        float hp_r = raw_r - inst->hp_lp_r;

        float lpf_hz = clampf(2600.0f * powf(2.0f, lpf_n * 2.4f), 1400.0f, 16500.0f);
        float out_lp_a = clampf(1.0f - expf(-DH_TWO_PI * lpf_hz * inv_sr), 0.05f, 0.98f);
        inst->out_lp_l += out_lp_a * (hp_l - inst->out_lp_l);
        inst->out_lp_r += out_lp_a * (hp_r - inst->out_lp_r);

        float s_l = soft_sat(inst->out_lp_l * inst->env, drive);
        float s_r = soft_sat(inst->out_lp_r * inst->env, drive);

        float dc_l = s_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = s_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = s_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = s_r;
        inst->dc_y_r = dc_r_val;

        float norm_lvl = clampf(level / 1.5f, 0.0f, 1.0f);
        float out_gain = (norm_lvl <= 0.01f) ? 0.0f : (powf(norm_lvl, 0.72f) * inst->velocity * 1.95f);

        out_l[i] = soft_limit(dc_l * out_gain, 0.88f);
        if (out_r) {
            out_r[i] = soft_limit(dc_r_val * out_gain, 0.88f);
        }

        inst->env      *= env_coeff;
        inst->snap_env *= snap_coeff;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_dh_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    dh_create,
    dh_destroy,
    dh_reset,
    dh_set_sample_rate,
    dh_get_io_spec,
    dh_get_param_count,
    dh_get_param_info,
    dh_set_param,
    dh_get_param,
    dh_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_dh_api;
}
