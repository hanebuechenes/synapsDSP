#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KG_TWO_PI 6.28318530717958647692f
#define KG_HALF_PI 1.57079632679489661923f
#define KG_DEFAULT_SEED 1337ULL
#define KG_VOICES 6u
#define KG_MODES 3u
#define KG_MAX_ECHO_SEC 1.65f

typedef enum kg_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_STRESS_RT,
    PARAM_SHARD_AMT,
    PARAM_RING_DEC,
    PARAM_CRACK_AMT,
    PARAM_LP_CUTOFF,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} kg_param_idx_t;

typedef struct kg_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float stress;
    float slow_phase_a;
    float slow_phase_b;
    float pan_phase;

    float voice_size_mul[KG_VOICES];
    float voice_pan[KG_VOICES];
    float voice_elev[KG_VOICES];
    float voice_env[KG_VOICES];
    float voice_phase[KG_VOICES][KG_MODES];

    float lp_l;
    float lp_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} kg_inst_t;

static const float g_glass_ratios[KG_MODES] = { 1.0f, 1.842f, 2.756f };
static const float g_size_bank[KG_VOICES] = { 0.42f, 0.67f, 0.85f, 1.0f, 1.33f, 1.68f };

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",   "Base Hz",   "Hz", "Glass",  120.0f, 880.0f,  310.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "stress_rt", "Stress RT", "",   "Glass",  0.0f,   1.0f,    0.56f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "shard_amt", "Shard Amt", "",   "Glass",  0.0f,   1.0f,    0.62f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "ring_dec",  "Ring Dec",  "",   "Glass",  0.0f,   1.0f,    0.68f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "crack_amt", "Crack Amt", "",   "Glass",  0.0f,   1.0f,    0.48f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_cutoff", "LP Cutoff", "Hz", "Filter", 500.0f, 5200.0f, 2800.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",   "Echo FB",   "",   "Space",  0.0f,   1.0f,    0.44f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",     "Space",     "",   "Space",  0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",  "Stereo W",  "",   "Space",  0.0f,   1.0f,    0.88f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",     "Level",     "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, KG_TWO_PI);
    if (x < 0.0f) x += KG_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    if (span <= 1e-6f) return sign * ceiling;
    return sign * (knee + span * (over / (over + span)));
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(kg_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(kg_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(kg_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void kg_trigger_fracture(kg_inst_t* inst, int burst_all) {
    uint32_t count = burst_all ? KG_VOICES : (uint32_t)fminf((float)KG_VOICES, 1.0f + floorf(rng01(inst) * 3.0f));
    for (uint32_t k = 0u; k < count; ++k) {
        uint32_t v = (uint32_t)fminf((float)(KG_VOICES - 1u), floorf(rng01(inst) * (float)KG_VOICES));
        uint32_t sz_idx = (uint32_t)fminf((float)(KG_VOICES - 1u), floorf(rng01(inst) * (float)KG_VOICES));
        inst->voice_size_mul[v] = g_size_bank[sz_idx];
        inst->voice_pan[v] = clampf(0.06f + 0.88f * rng01(inst), 0.04f, 0.96f);
        inst->voice_elev[v] = rng_range(inst, -0.85f, 0.85f);
        inst->voice_env[v] = fmaxf(inst->voice_env[v] * 0.35f, clampf(0.45f + 0.55f * rng01(inst), 0.2f, 1.0f));
        for (uint32_t m = 0u; m < KG_MODES; ++m) {
            inst->voice_phase[v][m] = rng01(inst) * KG_TWO_PI;
        }
    }
    inst->stress = 0.08f + 0.12f * rng01(inst);
}

static synaps_dsp_status_t kg_realloc_echo(kg_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)KG_MAX_ECHO_SEC) + 128u;
    if (len < 24576u) len = 24576u;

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

static void kg_reset_state(kg_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : KG_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->stress = 0.1f;
    inst->slow_phase_a = wrap_two_pi(rng_range(inst, 0.0f, KG_TWO_PI));
    inst->slow_phase_b = wrap_two_pi(rng_range(inst, 0.0f, KG_TWO_PI));
    inst->pan_phase = wrap_two_pi(rng_range(inst, 0.0f, KG_TWO_PI));

    for (uint32_t v = 0u; v < KG_VOICES; ++v) {
        inst->voice_size_mul[v] = g_size_bank[v % KG_VOICES];
        inst->voice_pan[v] = 0.15f + 0.70f * ((float)v / (float)(KG_VOICES - 1u));
        inst->voice_elev[v] = rng_signed(inst) * 0.8f;
        inst->voice_env[v] = 0.0f;
        for (uint32_t m = 0u; m < KG_MODES; ++m) {
            inst->voice_phase[v][m] = rng01(inst) * KG_TWO_PI;
        }
    }

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }

    kg_trigger_fracture(inst, 1);
}

static synaps_dsp_status_t kg_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    kg_inst_t* inst = (kg_inst_t*)calloc(1, sizeof(kg_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (kg_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    kg_reset_state(inst, KG_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void kg_destroy(synaps_dsp_instance_t* instance) {
    kg_inst_t* inst = (kg_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t kg_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    kg_reset_state((kg_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kg_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kg_inst_t* inst = (kg_inst_t*)instance;
    if (kg_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    kg_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void kg_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const kg_inst_t* inst = (const kg_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t kg_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t kg_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kg_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kg_inst_t* inst = (kg_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float kg_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const kg_inst_t* inst = (const kg_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t kg_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                kg_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                kg_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                kg_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kg_inst_t* inst = (kg_inst_t*)instance;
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
    float max_tap = (float)(echo_len - 32u);
    float smooth_coeff = clampf(KG_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->stress < 0.25f) {
            kg_trigger_fracture(inst, 1);
        }

        float base_hz     = clampf(inst->smooth[PARAM_BASE_HZ]   * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 120.0f, 880.0f);
        float stress_norm = clampf(inst->smooth[PARAM_STRESS_RT] + cv1 * 0.15f, 0.0f, 1.0f);
        float shard_norm  = clampf(inst->smooth[PARAM_SHARD_AMT] + cv2 * 0.15f, 0.0f, 1.0f);
        float ring_norm   = clampf(inst->smooth[PARAM_RING_DEC]  + cv3 * 0.10f, 0.0f, 1.0f);
        float crack_amt   = clampf(inst->smooth[PARAM_CRACK_AMT] + cv2 * 0.12f, 0.0f, 1.0f);
        float lp_cut_hz   = clampf(inst->smooth[PARAM_LP_CUTOFF] + cv0 * 300.0f, 500.0f, 5200.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]   + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]     + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]     + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->slow_phase_a = wrap_two_pi(inst->slow_phase_a + KG_TWO_PI * (0.011f + 0.070f * stress_norm + rng_signed(inst) * 0.005f) * inv_sr);
        inst->slow_phase_b = wrap_two_pi(inst->slow_phase_b + KG_TWO_PI * (0.005f + 0.045f * shard_norm  + rng_signed(inst) * 0.004f) * inv_sr);
        inst->pan_phase    = wrap_two_pi(inst->pan_phase    + KG_TWO_PI * (0.022f + 0.160f * stereo_norm) * inv_sr);

        float slow_a = sinf(inst->slow_phase_a);
        float slow_b = sinf(inst->slow_phase_b);
        float pan_drift = 0.25f * stereo_norm * sinf(inst->pan_phase);

        inst->stress = clampf(inst->stress + inv_sr * (0.05f + stress_norm * 0.42f) * (0.65f + 0.45f * slow_a), 0.0f, 2.0f);
        float threshold = 0.82f + 0.28f * (0.5f + 0.5f * slow_b);
        if (inst->stress >= threshold) {
            kg_trigger_fracture(inst, (rng01(inst) < (0.25f + 0.45f * stress_norm)) ? 1 : 0);
        }

        float sig_l = 0.0f;
        float sig_r = 0.0f;

        for (uint32_t v = 0u; v < KG_VOICES; ++v) {
            float dec_sec = (0.08f + ring_norm * 0.65f) * clampf(1.35f - 0.45f * inst->voice_size_mul[v], 0.45f, 1.4f);
            float v_dec = expf(-inv_sr / fmaxf(dec_sec, 0.01f));
            inst->voice_env[v] *= v_dec;
            if (fabsf(inst->voice_env[v]) < 1e-12f) inst->voice_env[v] = 0.0f;

            if (inst->voice_env[v] > 0.0015f) {
                float size_scale = inst->voice_size_mul[v] * (1.0f + 0.05f * slow_a * shard_norm);
                float tone = 0.0f;
                float weights[KG_MODES] = {
                    0.14f,
                    (0.04f + 0.11f * shard_norm) / (1.0f + 0.3f * inst->voice_size_mul[v]),
                    (0.02f + 0.08f * shard_norm) / (1.0f + 0.5f * inst->voice_size_mul[v])
                };
                for (uint32_t m = 0u; m < KG_MODES; ++m) {
                    float hz = clampf(base_hz * size_scale * g_glass_ratios[m] * (1.0f + inst->stress * 0.025f), 55.0f, 5800.0f);
                    inst->voice_phase[v][m] = wrap_two_pi(inst->voice_phase[v][m] + KG_TWO_PI * hz * inv_sr);
                    tone += sinf(inst->voice_phase[v][m]) * weights[m];
                }
                tone *= inst->voice_env[v];

                float pan = clampf((inst->voice_pan[v] - 0.5f) * (0.4f + 0.8f * stereo_norm) + 0.5f + pan_drift, 0.04f, 0.96f);
                float elev = 1.0f + inst->voice_elev[v] * 0.12f * stereo_norm;
                int itd = (int)llroundf((pan * 2.0f - 1.0f) * (float)sr * 0.00075f);
                uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
                uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
                float echo_tail_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.14f;
                float echo_tail_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.14f;

                sig_l += (tone * (1.0f - pan) + echo_tail_l) * elev;
                sig_r += (tone * pan + echo_tail_r) * (2.0f - elev);
            }
        }

        float pop_prob = (0.00015f + 0.0032f * shard_norm * (0.3f + 0.85f * crack_amt)) * (0.3f + 0.7f * inst->stress);
        if (rng01(inst) < pop_prob) {
            float crack = rng_signed(inst) * (0.06f + 0.24f * crack_amt) * rng_range(inst, 0.7f, 1.2f);
            float c_pan = rng01(inst);
            sig_l += crack * (1.0f - c_pan);
            sig_r += crack * c_pan;
            if (rng01(inst) < 0.35f) {
                uint32_t v_pick = (uint32_t)fminf((float)(KG_VOICES - 1u), floorf(rng01(inst) * (float)KG_VOICES));
                inst->voice_env[v_pick] = fmaxf(inst->voice_env[v_pick], clampf(0.35f + 0.45f * rng01(inst), 0.2f, 1.0f));
            }
        }

        float spread = 0.25f + 0.45f * stereo_norm;
        float s_l = sig_l * (0.5f + spread * 0.5f) + sig_r * (0.5f - spread * 0.5f);
        float s_r = sig_r * (0.5f + spread * 0.5f) + sig_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.13f + 0.22f * space_norm + 0.03f * slow_a), 64.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.21f + 0.28f * space_norm - 0.03f * slow_b), 64.0f, max_tap);
        float fb = clampf(0.14f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.64f);
        float wet = clampf(0.22f + 0.40f * space_norm, 0.0f, 0.60f);
        float dry = 1.0f - 0.28f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.52f + d_r * fb * 0.82f + d_l * fb * 0.18f, 0.65f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.52f + d_l * fb * 0.82f + d_r * fb * 0.18f, 0.65f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float cut_hz = clampf(lp_cut_hz * (0.65f + 0.55f * (0.5f + 0.5f * slow_b) * (0.35f + 0.65f * shard_norm)), 350.0f, 6200.0f);
        float lp_alpha = clampf(KG_TWO_PI * cut_hz * inv_sr, 0.02f, 0.84f);

        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-KG_TWO_PI * 20.0f * inv_sr);
        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_kg_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    kg_create,
    kg_destroy,
    kg_reset,
    kg_set_sample_rate,
    kg_get_io_spec,
    kg_get_param_count,
    kg_get_param_info,
    kg_set_param,
    kg_get_param,
    kg_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_kg_api;
}
