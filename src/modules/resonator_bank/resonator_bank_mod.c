#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RB_TWO_PI 6.28318530717958647692f
#define RB_DEFAULT_SEED 1337ULL
#define RB_BANDS 4u
#define RB_MAX_ECHO_SEC 0.50f

typedef enum rb_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_SPREAD,
    PARAM_RING_DECAY,
    PARAM_EXCITE_DENS,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} rb_param_idx_t;

typedef struct rb_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float ring_re[RB_BANDS];
    float ring_im[RB_BANDS];
    float excite_env;
    float lfo_phase;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} rb_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",      "Base Hz",      "Hz", "Res",    80.0f, 880.0f, 220.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "spread",       "Spread",       "",   "Res",    0.0f,  1.0f,   0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "ring_decay",   "Ring Decay",   "",   "Res",    0.0f,  1.0f,   0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "excite_dens",  "Excite Dens",  "",   "Res",    0.0f,  1.0f,   0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",        "Space",        "",   "Space",  0.0f,  1.0f,   0.66f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w",     "Stereo W",     "",   "Space",  0.0f,  1.0f,   0.82f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",        "Level",        "",   "Output", 0.0f,  1.0f,   0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, RB_TWO_PI);
    if (x < 0.0f) x += RB_TWO_PI;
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

static float rng01(rb_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(rb_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static synaps_dsp_status_t rb_realloc_echo(rb_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)RB_MAX_ECHO_SEC) + 64u;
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

static void rb_reset_state(rb_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : RB_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t b = 0u; b < RB_BANDS; ++b) {
        inst->ring_re[b] = 0.0f;
        inst->ring_im[b] = 0.0f;
    }
    inst->excite_env = 0.0f;
    inst->lfo_phase = 0.0f;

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

static synaps_dsp_status_t rb_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    rb_inst_t* inst = (rb_inst_t*)calloc(1, sizeof(rb_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (rb_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    rb_reset_state(inst, RB_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void rb_destroy(synaps_dsp_instance_t* instance) {
    rb_inst_t* inst = (rb_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t rb_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_reset_state((rb_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t rb_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rb_inst_t* inst = (rb_inst_t*)instance;
    if (rb_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    rb_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void rb_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const rb_inst_t* inst = (const rb_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t rb_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t rb_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t rb_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rb_inst_t* inst = (rb_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float rb_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const rb_inst_t* inst = (const rb_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t rb_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                rb_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                rb_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                rb_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rb_inst_t* inst = (rb_inst_t*)instance;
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

    static const float ratios[RB_BANDS] = { 1.0f, 1.50f, 2.0f, 2.756f };
    uint32_t echo_len = inst->echo_len;
    float max_tap = (float)(echo_len - 16u);
    float smooth_coeff = clampf(RB_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float exc_dec = expf(-1.0f / fmaxf(0.025f * (float)sr, 1.0f));

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if (cv2 > 0.85f && inst->excite_env < 0.20f) {
            inst->excite_env = 1.0f;
        }

        float base_hz    = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, clampf(cv0 * 0.55f, -1.0f, 1.0f)), 80.0f, 880.0f);
        float spread     = clampf(inst->smooth[PARAM_SPREAD]      + cv1 * 0.20f, 0.0f, 1.0f);
        float ring_decay = clampf(inst->smooth[PARAM_RING_DECAY]  + cv2 * 0.15f, 0.0f, 1.0f);
        float excite_d   = clampf(inst->smooth[PARAM_EXCITE_DENS] + cv1 * 0.20f, 0.0f, 1.0f);
        float space_norm = clampf(inst->smooth[PARAM_SPACE]       + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_w   = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL]       + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->lfo_phase = wrap_two_pi(inst->lfo_phase + RB_TWO_PI * (0.06f + excite_d * 0.40f) * inv_sr);
        float lfo = sinf(inst->lfo_phase);

        inst->excite_env *= exc_dec;
        if (fabsf(inst->excite_env) < 1e-12f) inst->excite_env = 0.0f;

        float rate_p = (0.6f + excite_d * 6.5f) * inv_sr;
        if (rng01(inst) < rate_p) {
            inst->excite_env = fmaxf(inst->excite_env, 0.35f + 0.65f * rng01(inst));
        }

        float exc = rng_signed(inst) * inst->excite_env * 0.22f;
        float damp = 0.9965f + 0.0031f * ring_decay;
        damp = clampf(damp, 0.990f, 0.9998f);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t b = 0u; b < RB_BANDS; ++b) {
            float det = 1.0f + ((float)b - 1.5f) * (0.002f + 0.018f * spread) + lfo * 0.003f * (float)(b + 1u);
            float f_band = clampf(base_hz * ratios[b] * det, 40.0f, (float)(sr * 0.42));
            float ang = RB_TWO_PI * f_band * inv_sr;
            float cr = cosf(ang);
            float si = sinf(ang);

            float nr = (inst->ring_re[b] * cr - inst->ring_im[b] * si) * damp + exc * ((b % 2u == 0u) ? 0.35f : -0.35f);
            float ni = (inst->ring_re[b] * si + inst->ring_im[b] * cr) * damp;
            inst->ring_re[b] = clampf(nr, -1.5f, 1.5f);
            inst->ring_im[b] = clampf(ni, -1.5f, 1.5f);

            float pan = 0.5f + (((float)b / 3.0f) - 0.5f) * stereo_w;
            sum_l += inst->ring_im[b] * (1.0f - pan) * 0.32f;
            sum_r += inst->ring_im[b] * pan * 0.32f;
        }

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.060f + 0.080f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.095f + 0.090f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.18f + 0.34f * space_norm, 0.0f, 0.50f);
        float wet = clampf(0.15f + 0.36f * space_norm, 0.0f, 0.50f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(sum_l * 0.45f + d_r * fb, 0.65f);
        inst->echo_r[inst->echo_idx] = soft_clip(sum_r * 0.45f + d_l * fb, 0.65f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float pre_l = sum_l * dry + d_l * wet;
        float pre_r = sum_r * dry + d_r * wet;

        float dc_r = expf(-RB_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_rb_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    rb_create,
    rb_destroy,
    rb_reset,
    rb_set_sample_rate,
    rb_get_io_spec,
    rb_get_param_count,
    rb_get_param_info,
    rb_set_param,
    rb_get_param,
    rb_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_rb_api;
}
