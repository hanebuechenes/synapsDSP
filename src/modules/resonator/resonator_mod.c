#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RES_TWO_PI 6.28318530717958647692f
#define RES_DEFAULT_SEED 1337ULL
#define RES_NUM_MODES 3u
#define RES_MAX_ECHO_SEC 0.25f

typedef enum res_param_idx {
    PARAM_PITCH_HZ = 0,
    PARAM_BRIGHT,
    PARAM_RING_SEC,
    PARAM_DETUNE,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} res_param_idx_t;

typedef struct res_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float phases[RES_NUM_MODES];
    float envs[RES_NUM_MODES];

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
} res_inst_t;

static const float g_mode_ratios[RES_NUM_MODES] = { 1.000f, 1.593f, 2.136f };

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "pitch_hz", "Pitch Hz", "Hz", "Modal",  75.0f, 520.0f, 196.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "bright",   "Bright",   "",   "Modal",  0.0f,  1.0f,   0.55f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "ring_sec", "Ring Sec", "",   "Modal",  0.0f,  1.0f,   0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "detune",   "Detune",   "",   "Modal",  0.0f,  1.0f,   0.35f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",    "Space",    "",   "Space",  0.0f,  1.0f,   0.60f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w", "Stereo W", "",   "Space",  0.0f,  1.0f,   0.80f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",    "Level",    "",   "Output", 0.0f,  1.0f,   0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, RES_TWO_PI);
    if (x < 0.0f) x += RES_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.75f;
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

static float rng01(res_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static void res_pluck_modes(res_inst_t* inst, float bright_norm) {
    float b = clampf(bright_norm, 0.0f, 1.0f);
    for (uint32_t m = 0u; m < RES_NUM_MODES; ++m) {
        float w = (m == 0u) ? 1.0f : ((0.25f + 0.75f * b) / (float)m);
        w = clampf(w, 0.0f, 1.0f);
        if (w > inst->envs[m]) inst->envs[m] = w;
    }
}

static synaps_dsp_status_t res_realloc_echo(res_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)RES_MAX_ECHO_SEC) + 64u;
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

static void res_reset_state(res_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : RES_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t m = 0u; m < RES_NUM_MODES; ++m) {
        inst->phases[m] = wrap_two_pi(rng01(inst) * RES_TWO_PI);
        inst->envs[m] = 0.0f;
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

    res_pluck_modes(inst, inst->smooth[PARAM_BRIGHT]);
}

static synaps_dsp_status_t res_create(double sample_rate,
                                    uint32_t max_block_size,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    res_inst_t* inst = (res_inst_t*)calloc(1, sizeof(res_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (res_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    res_reset_state(inst, RES_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void res_destroy(synaps_dsp_instance_t* instance) {
    res_inst_t* inst = (res_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t res_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    res_reset_state((res_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t res_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    res_inst_t* inst = (res_inst_t*)instance;
    if (res_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    res_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void res_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const res_inst_t* inst = (const res_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t res_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t res_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t res_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    res_inst_t* inst = (res_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float res_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const res_inst_t* inst = (const res_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t res_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                res_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                res_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                res_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    res_inst_t* inst = (res_inst_t*)instance;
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
    float max_tap = (float)(echo_len - 16u);
    float smooth_coeff = clampf(RES_TWO_PI * 30.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float pitch_hz    = clampf(inst->smooth[PARAM_PITCH_HZ] * powf(2.0f, clampf(cv0 * 0.25f, -0.50f, 0.50f)), 75.0f, 520.0f);
        float bright_norm = clampf(inst->smooth[PARAM_BRIGHT]   + cv1 * 0.15f, 0.0f, 1.0f);
        float ring_norm   = clampf(inst->smooth[PARAM_RING_SEC] + cv2 * 0.15f, 0.0f, 1.0f);
        float det_norm    = clampf(inst->smooth[PARAM_DETUNE]   + cv1 * 0.12f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]    + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W] + cv2 * 0.10f, 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]    + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        if ((cv2 > 0.85f || cv1 > 0.90f) && inst->envs[0] < 0.15f) {
            res_pluck_modes(inst, bright_norm);
        }

        float base_decay_sec = 0.25f + ring_norm * 2.80f;
        float s_l = 0.0f;
        float s_r = 0.0f;
        float spread = 0.20f + 0.45f * stereo_norm;

        for (uint32_t m = 0u; m < RES_NUM_MODES; ++m) {
            float dec_sec = fmaxf((base_decay_sec / (1.0f + (float)m * 0.70f)) * (float)sr, 1.0f);
            float dec = expf(-1.0f / dec_sec);
            inst->envs[m] *= dec;
            if (inst->envs[m] < 1e-12f) inst->envs[m] = 0.0f;

            float det_mul = 1.0f + ((float)m - 1.0f) * 0.006f * det_norm;
            float hz = clampf(pitch_hz * g_mode_ratios[m] * det_mul, 35.0f, 5200.0f);
            inst->phases[m] = wrap_two_pi(inst->phases[m] + RES_TWO_PI * hz * inv_sr);

            float tone = sinf(inst->phases[m]) * inst->envs[m] * 0.24f;
            float pan = 0.5f + ((float)m - 1.0f) * spread;
            s_l += tone * (1.0f - pan);
            s_r += tone * pan;
        }

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.055f + 0.065f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.085f + 0.075f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.18f + 0.34f * space_norm, 0.0f, 0.50f);
        float wet = clampf(0.12f + 0.36f * space_norm, 0.0f, 0.50f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.45f + d_r * fb, 0.65f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.45f + d_l * fb, 0.65f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float lp_alpha = clampf(RES_TWO_PI * (1600.0f + 2800.0f * bright_norm) * inv_sr, 0.02f, 0.80f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-RES_TWO_PI * 20.0f * inv_sr);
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

static const synaps_dsp_api_t g_res_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    res_create,
    res_destroy,
    res_reset,
    res_set_sample_rate,
    res_get_io_spec,
    res_get_param_count,
    res_get_param_info,
    res_set_param,
    res_get_param,
    res_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_res_api;
}
