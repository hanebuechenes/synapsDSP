#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SC_TWO_PI 6.28318530717958647692f
#define SC_DEFAULT_SEED 783ULL
#define SC_PARTIAL_COUNT 16u
#define SC_NUM_BASE_HZ 7u
#define SC_MAX_ECHO_SEC 0.22f

typedef enum sc_param_idx {
    PARAM_SCHUMANN = 0,
    PARAM_SOLAR_KP,
    PARAM_PROX_RF,
    PARAM_VOICES,
    PARAM_DRIFT,
    PARAM_STEREO,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_SEED,
    PARAM_COUNT
} sc_param_idx_t;

typedef struct sc_partial {
    float phase;
    float lfo_phase;
    float lfo_rate_hz;
    float ratio;
    float pan;
    float weight;
    float drift_offset;
} sc_partial_t;

typedef struct sc_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint32_t seed_val;
    uint32_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    sc_partial_t partials[SC_PARTIAL_COUNT];

    float flare_env;
    float kp_drift;
    float kp_target;

    float echo_lp_l;
    float echo_lp_r;
    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} sc_inst_t;

static const float g_schumann_base_hz[SC_NUM_BASE_HZ] = {
    7.83f, 14.30f, 20.80f, 27.30f, 33.80f, 39.00f, 45.00f
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "schumann", "Schumann", "",   "Field",  0.0f, 1.0f,  0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "solar_kp", "Solar Kp", "",   "Field",  0.0f, 1.0f,  0.32f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "prox_rf",  "Prox RF",  "",   "Field",  0.0f, 1.0f,  0.20f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "voices",   "Voices",   "",   "Synth",  1.0f, 16.0f, 10.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "drift",    "Drift",    "",   "Mod",    0.0f, 1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo",   "Stereo",   "",   "Space",  0.0f, 1.0f,  0.80f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "space",    "Space",    "",   "Space",  0.0f, 1.0f,  0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "level",    "Level",    "",   "Output", 0.0f, 1.0f,  0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "seed",     "Seed",     "",   "System", 1.0f, 9999.0f, 783.0f, 1.0f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, SC_TWO_PI);
    if (x < 0.0f) x += SC_TWO_PI;
    return x;
}

static float level_soft_limit(float x, float ceiling) {
    if (!isfinite(x)) return 0.0f;
    float lim = (ceiling > 0.05f) ? ceiling : 0.05f;
    float ax = fabsf(x);
    float knee = lim * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span)));
}

static float sc_rand01(sc_inst_t* inst) {
    inst->rng_state = inst->rng_state * 1664525u + 1013904223u;
    return (float)inst->rng_state / 4294967296.0f;
}

static float sc_rand_signed(sc_inst_t* inst) {
    return sc_rand01(inst) * 2.0f - 1.0f;
}

static void sc_reseed(sc_inst_t* inst, uint32_t new_seed) {
    uint32_t s = (new_seed > 0u) ? new_seed : 1u;
    inst->seed_val = s;
    uint32_t mix = (s * 2654435761u) ^ 0x6e3b19d5u;
    inst->rng_state = (mix != 0u) ? mix : 0x78378378u;
}

static void sc_configure_partials(sc_inst_t* inst) {
    for (uint32_t i = 0u; i < SC_PARTIAL_COUNT; ++i) {
        uint32_t mode_idx = i % SC_NUM_BASE_HZ;
        float base_hz = g_schumann_base_hz[mode_idx];
        float oct_mul = 16.0f;
        if (i >= 12u) oct_mul = 64.0f;
        else if (i >= 8u) oct_mul = 48.0f;
        else if (i >= 4u) oct_mul = 32.0f;

        sc_partial_t* p = &inst->partials[i];
        p->phase = sc_rand01(inst) * SC_TWO_PI;
        p->lfo_phase = sc_rand01(inst) * SC_TWO_PI;
        p->lfo_rate_hz = 0.03f + sc_rand01(inst) * 0.25f;
        p->ratio = (base_hz * oct_mul) / 125.28f;
        p->pan = clampf(0.50f + sc_rand_signed(inst) * 0.45f, 0.05f, 0.95f);
        if (i < 4u) {
            p->weight = 0.13f + sc_rand01(inst) * 0.05f;
        } else if (i < 10u) {
            p->weight = 0.07f + sc_rand01(inst) * 0.04f;
        } else {
            p->weight = 0.04f + sc_rand01(inst) * 0.03f;
        }
        p->drift_offset = sc_rand_signed(inst) * 0.01f;
    }
}

static void sc_trigger_flare(sc_inst_t* inst, float strength) {
    float s = clampf(strength, 0.0f, 1.0f);
    if (s > inst->flare_env) inst->flare_env = s;
    inst->kp_target = sc_rand_signed(inst) * 0.45f;
}

static synaps_dsp_status_t sc_realloc_echo(sc_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)SC_MAX_ECHO_SEC) + 64u;
    if (len < 8192u) len = 8192u;

    float* el = (float*)calloc((size_t)len, sizeof(float));
    float* er = (float*)calloc((size_t)len, sizeof(float));
    if (!el || !er) {
        free(el);
        free(er);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->echo_l);
    free(inst->echo_r);
    inst->echo_l = el;
    inst->echo_r = er;
    inst->echo_len = len;
    inst->echo_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void sc_reset_state(sc_inst_t* inst, uint64_t seed) {
    uint64_t s64 = (seed != 0ULL) ? seed : SC_DEFAULT_SEED;
    inst->seed = s64;
    uint32_t s32 = (uint32_t)((s64 ^ (s64 >> 32)) % 9999ULL);
    if (s32 == 0u) s32 = 783u;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    inst->smooth[PARAM_SEED] = (float)s32;
    inst->params[PARAM_SEED] = (float)s32;

    sc_reseed(inst, s32);
    sc_configure_partials(inst);

    inst->flare_env = 0.0f;
    inst->kp_drift = 0.0f;
    inst->kp_target = 0.0f;

    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }
}

static synaps_dsp_status_t sc_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    sc_inst_t* inst = (sc_inst_t*)calloc(1, sizeof(sc_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (sc_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    sc_reset_state(inst, SC_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sc_destroy(synaps_dsp_instance_t* instance) {
    sc_inst_t* inst = (sc_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t sc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sc_reset_state((sc_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sc_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sc_inst_t* inst = (sc_inst_t*)instance;
    if (sc_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    sc_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void sc_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sc_inst_t* inst = (const sc_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sc_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sc_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sc_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sc_inst_t* inst = (sc_inst_t*)instance;
    float clamped = clampf(value, g_params[index].min_val, g_params[index].max_val);
    inst->params[index] = clamped;
    if (index == PARAM_SEED) {
        uint32_t next_s = (uint32_t)lroundf(clamped);
        if (next_s < 1u) next_s = 1u;
        if (next_s != inst->seed_val) {
            sc_reseed(inst, next_s);
            sc_configure_partials(inst);
            inst->smooth[PARAM_SEED] = (float)next_s;
        }
    }
    return SYNAPS_DSP_OK;
}

static float sc_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const sc_inst_t* inst = (const sc_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t sc_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                sc_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                sc_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                sc_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sc_inst_t* inst = (sc_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    uint32_t echo_len = inst->echo_len;
    float smooth_coeff = clampf(SC_TWO_PI * 30.0f * inv_sr, 0.001f, 0.25f);
    float flare_dec = powf(fmaxf(1.0f - 1.0f / (2.5f * (float)sr), 0.0f), (float)frames);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            if (p != PARAM_SEED) {
                inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
            }
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv2 > 0.85f || cv1 > 0.90f) && inst->flare_env < 0.20f) {
            sc_trigger_flare(inst, 0.60f);
        }

        float schumann_norm = clampf(inst->smooth[PARAM_SCHUMANN] + cv0 * 0.20f, 0.0f, 1.0f);
        float kp_norm       = clampf(inst->smooth[PARAM_SOLAR_KP] + inst->flare_env * 0.30f + cv1 * 0.15f, 0.0f, 1.0f);
        float rf_norm       = clampf(inst->smooth[PARAM_PROX_RF]  + cv2 * 0.20f, 0.0f, 1.0f);
        uint32_t active_voices = (uint32_t)lroundf(clampf(inst->smooth[PARAM_VOICES], 1.0f, (float)SC_PARTIAL_COUNT));
        float drift_norm    = clampf(inst->smooth[PARAM_DRIFT], 0.0f, 1.0f);
        float stereo_norm   = clampf(inst->smooth[PARAM_STEREO], 0.0f, 1.0f);
        float space_norm    = clampf(inst->smooth[PARAM_SPACE] + cv3 * 0.15f, 0.0f, 1.0f);
        float level_norm    = clampf(inst->smooth[PARAM_LEVEL] + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float target_drift = sinf(inst->partials[0].lfo_phase) * (0.25f + 0.75f * kp_norm) + inst->kp_target * 0.35f;
        inst->kp_drift += (target_drift - inst->kp_drift) * clampf(0.25f * inv_sr, 0.0f, 0.15f);

        float base_root_hz = 95.0f + schumann_norm * 145.0f;
        float voice_norm_scale = 2.8f / (0.70f + 0.30f * (float)active_voices);

        float mix_l = 0.0f;
        float mix_r = 0.0f;

        for (uint32_t v = 0u; v < active_voices; ++v) {
            sc_partial_t* p = &inst->partials[v];
            float lfo_rate = p->lfo_rate_hz * (0.25f + 1.40f * drift_norm + 1.60f * rf_norm);
            p->lfo_phase = wrap_two_pi(p->lfo_phase + SC_TWO_PI * lfo_rate * inv_sr);
            float lfo_val = sinf(p->lfo_phase);

            float high_boost = (v >= 8u) ? (1.0f + rf_norm * 0.45f + inst->flare_env * 0.15f)
                                         : (1.0f + rf_norm * 0.08f);
            float micro_detune = 1.0f
                               + p->drift_offset * drift_norm
                               + lfo_val * (0.002f + 0.012f * kp_norm + 0.014f * rf_norm)
                               + inst->kp_drift * 0.008f;
            float freq = clampf(base_root_hz * p->ratio * high_boost * micro_detune, 35.0f, 5200.0f);
            p->phase = wrap_two_pi(p->phase + SC_TWO_PI * freq * inv_sr);
            float s = sinf(p->phase);

            float rf_amp_mod = (v >= 8u) ? (0.50f + 0.55f * rf_norm + 0.15f * (0.5f + 0.5f * lfo_val))
                                         : (0.80f + 0.20f * schumann_norm);
            float amp = p->weight * rf_amp_mod * voice_norm_scale;
            float pan = clampf(0.50f + (p->pan - 0.50f) * stereo_norm + lfo_val * 0.08f * stereo_norm, 0.05f, 0.95f);

            mix_l += s * amp * (1.0f - pan);
            mix_r += s * amp * pan;
        }

        uint32_t delay_l = (uint32_t)clampf((float)sr * (0.045f + 0.015f * stereo_norm), 128.0f, (float)(echo_len - 4u));
        uint32_t delay_r = (uint32_t)clampf((float)sr * (0.070f + 0.020f * stereo_norm), 128.0f, (float)(echo_len - 4u));
        float echo_fb = clampf(0.18f + space_norm * 0.34f, 0.05f, 0.56f);
        float echo_wet = space_norm * 0.40f;

        uint32_t r_idx_l = (inst->echo_idx + echo_len - delay_l) % echo_len;
        uint32_t r_idx_r = (inst->echo_idx + echo_len - delay_r) % echo_len;

        inst->echo_lp_l += 0.18f * (inst->echo_l[r_idx_l] - inst->echo_lp_l);
        inst->echo_lp_r += 0.18f * (inst->echo_r[r_idx_r] - inst->echo_lp_r);

        inst->echo_l[inst->echo_idx] = clampf(mix_l + (0.70f * inst->echo_lp_l + 0.30f * inst->echo_lp_r) * echo_fb, -1.2f, 1.2f);
        inst->echo_r[inst->echo_idx] = clampf(mix_r + (0.70f * inst->echo_lp_r + 0.30f * inst->echo_lp_l) * echo_fb, -1.2f, 1.2f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float pre_l = mix_l + inst->echo_lp_l * echo_wet;
        float pre_r = mix_r + inst->echo_lp_r * echo_wet;

        const float dc_r = expf(-SC_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.00f;
        float sc_l = level_soft_limit((dc_l + 0.05f * dc_r_val) * out_gain, 0.70f);
        float sc_r = level_soft_limit((dc_r_val - 0.05f * dc_l) * out_gain, 0.70f);
        out_l[i] = sc_l;
        out_r[i] = sc_r;
    }

    inst->flare_env = clampf(inst->flare_env * flare_dec, 0.0f, 1.0f);
    if (fabsf(inst->flare_env) < 1e-12f) inst->flare_env = 0.0f;

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_sc_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sc_create,
    sc_destroy,
    sc_reset,
    sc_set_sample_rate,
    sc_get_io_spec,
    sc_get_param_count,
    sc_get_param_info,
    sc_set_param,
    sc_get_param,
    sc_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_sc_api;
}
