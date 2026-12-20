#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KK_TWO_PI 6.28318530717958647692f
#define KK_HALF_PI 1.57079632679489661923f
#define KK_DEFAULT_SEED 1337ULL
#define KK_MAX_ECHO_SEC 1.50f

typedef enum kk_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_STAGES,
    PARAM_EDGE_AMT,
    PARAM_DRIFT_RT,
    PARAM_DETUNE_AMT,
    PARAM_LP_CUTOFF,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} kk_param_idx_t;

typedef struct kk_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float phase;
    float p_r;
    float lfo_phase;
    float slow_phase;
    float fold_env;
    float edge_az;
    float edge_el;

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
} kk_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",    "Base Hz",    "Hz", "Core",   65.0f,  440.0f,  130.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "stages",     "Stages",     "",   "Koch",   1.0f,   4.0f,    3.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "edge_amt",   "Edge Amt",   "",   "Koch",   0.0f,   1.0f,    0.56f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "drift_rt",   "Drift Rt",   "",   "Koch",   0.0f,   1.0f,    0.35f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "detune_amt", "Detune Amt", "",   "Core",   0.0f,   1.0f,    0.40f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_cutoff",  "LP Cutoff",  "Hz", "Filter", 400.0f, 4200.0f, 2400.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",    "Echo FB",    "",   "Space",  0.0f,   1.0f,    0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",      "Space",      "",   "Space",  0.0f,   1.0f,    0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,   1.0f,    0.78f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.74f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, KK_TWO_PI);
    if (x < 0.0f) x += KK_TWO_PI;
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

static float rng01(kk_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(kk_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(kk_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static float koch_fold(float x, int stages, float amt, float level_norm) {
    float y = clampf(x, -1.0f, 1.0f);
    int s_count = stages;
    if (s_count < 1) s_count = 1;
    if (s_count > 4) s_count = 4;

    float gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.65f;
    for (int s = 0; s < s_count; ++s) {
        y *= gain * (1.0f + 0.12f * (float)s);
        int guard = 0;
        while ((y > 1.0f || y < -1.0f) && guard < 16) {
            if (y > 1.0f) y = 2.0f - y;
            if (y < -1.0f) y = -2.0f - y;
            guard++;
        }
        y = y * (1.0f - 0.15f * amt) + sinf(y * KK_HALF_PI) * (0.15f * amt);
    }
    return clampf(y, -1.0f, 1.0f);
}

static void kk_trigger_fold_pulse(kk_inst_t* inst, float strength) {
    float cand = strength * rng_range(inst, 0.7f, 1.2f);
    float blended = fmaxf(inst->fold_env * 0.35f, cand);
    inst->fold_env = clampf(blended, 0.2f, 1.0f);
    inst->edge_az = rng_range(inst, -0.95f, 0.95f);
    inst->edge_el = rng_range(inst, -0.85f, 0.85f);
}

static synaps_dsp_status_t kk_realloc_echo(kk_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)KK_MAX_ECHO_SEC) + 128u;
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

static void kk_reset_state(kk_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : KK_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->phase = wrap_two_pi(rng_range(inst, 0.0f, KK_TWO_PI));
    inst->p_r = wrap_two_pi(inst->phase + 0.5f);
    inst->lfo_phase = wrap_two_pi(rng_range(inst, 0.0f, KK_TWO_PI));
    inst->slow_phase = wrap_two_pi(rng_range(inst, 0.0f, KK_TWO_PI));
    inst->fold_env = 0.0f;
    inst->edge_az = rng_signed(inst) * 0.8f;
    inst->edge_el = rng_signed(inst) * 0.75f;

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

    kk_trigger_fold_pulse(inst, 0.75f);
}

static synaps_dsp_status_t kk_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    kk_inst_t* inst = (kk_inst_t*)calloc(1, sizeof(kk_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (kk_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    kk_reset_state(inst, KK_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void kk_destroy(synaps_dsp_instance_t* instance) {
    kk_inst_t* inst = (kk_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t kk_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_reset_state((kk_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kk_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kk_inst_t* inst = (kk_inst_t*)instance;
    if (kk_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    kk_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void kk_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const kk_inst_t* inst = (const kk_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t kk_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t kk_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kk_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kk_inst_t* inst = (kk_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float kk_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const kk_inst_t* inst = (const kk_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t kk_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                kk_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                kk_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                kk_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    kk_inst_t* inst = (kk_inst_t*)instance;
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
    float smooth_coeff = clampf(KK_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->fold_env < 0.25f) {
            kk_trigger_fold_pulse(inst, rng_range(inst, 0.75f, 1.15f));
        }

        float base_hz     = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, clampf(cv0 * 0.25f, -0.5f, 0.5f)), 65.0f, 440.0f);
        int stages        = (int)llroundf(clampf(inst->smooth[PARAM_STAGES], 1.0f, 4.0f));
        float edge_norm   = clampf(inst->smooth[PARAM_EDGE_AMT]   + cv2 * 0.15f, 0.0f, 1.0f);
        float drift_norm  = clampf(inst->smooth[PARAM_DRIFT_RT]   + cv1 * 0.15f, 0.0f, 1.0f);
        float detune_norm = clampf(inst->smooth[PARAM_DETUNE_AMT] + cv2 * 0.10f, 0.0f, 1.0f);
        float lp_cut_hz   = clampf(inst->smooth[PARAM_LP_CUTOFF]  + cv0 * 400.0f, 400.0f, 4200.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]    + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]      + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->slow_phase = wrap_two_pi(inst->slow_phase + KK_TWO_PI * (0.012f + 0.05f * drift_norm + rng_signed(inst) * 0.005f) * inv_sr);
        inst->lfo_phase  = wrap_two_pi(inst->lfo_phase  + KK_TWO_PI * (0.05f + drift_norm * 0.45f) * inv_sr);

        float slow_drift = sinf(inst->slow_phase);
        float det_span = 0.003f + 0.035f * detune_norm;

        float inc_l = KK_TWO_PI * base_hz * (1.0f + sinf(inst->lfo_phase) * det_span * (0.4f + 0.6f * drift_norm) + 0.008f * slow_drift) * inv_sr;
        float inc_r = KK_TWO_PI * base_hz * (1.0f + det_span * 0.35f - sinf(inst->lfo_phase) * det_span * (0.4f + 0.6f * drift_norm) - 0.008f * slow_drift) * inv_sr;

        inst->phase = wrap_two_pi(inst->phase + inc_l);
        inst->p_r   = wrap_two_pi(inst->p_r   + inc_r);

        float fold_decay = expf(-inv_sr / (0.14f + 0.16f * (0.5f + 0.5f * slow_drift)));
        inst->fold_env *= fold_decay;
        if (fabsf(inst->fold_env) < 1e-12f) inst->fold_env = 0.0f;

        if (rng01(inst) < (0.0001f + 0.0012f * drift_norm)) {
            inst->edge_az = rng_range(inst, -0.95f, 0.95f);
            inst->edge_el = rng_range(inst, -0.8f, 0.8f);
        }

        float amt = clampf(edge_norm * (0.55f + 0.45f * inst->fold_env) + rng_signed(inst) * 0.015f * drift_norm, 0.0f, 1.0f);
        float w_l = koch_fold(sinf(inst->phase), stages, amt, level_norm) * 0.30f;
        float w_r = koch_fold(sinf(inst->p_r),   stages, amt, level_norm) * 0.30f;

        float az = clampf(inst->edge_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float pan = clampf(0.5f + 0.45f * az, 0.03f, 0.97f);
        float elev = 1.0f + inst->edge_el * 0.14f * stereo_norm;
        int itd = (int)llroundf(az * (float)sr * 0.00075f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - off_l) % echo_len] * 0.14f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - off_r) % echo_len] * 0.14f;

        float raw_l = (w_l + d_itd_l) * (0.55f + 0.45f * cosf(pan * KK_HALF_PI) * elev);
        float raw_r = (w_r + d_itd_r) * (0.55f + 0.45f * sinf(pan * KK_HALF_PI) * (2.0f - elev));

        float spread = 0.2f + 0.45f * stereo_norm;
        float s_l = raw_l * (0.5f + spread * 0.5f) + raw_r * (0.5f - spread * 0.5f);
        float s_r = raw_r * (0.5f + spread * 0.5f) + raw_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.055f + 0.16f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.088f + 0.22f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.12f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.14f + 0.40f * space_norm, 0.0f, 0.54f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.45f + d_r * fb * 0.82f + d_l * fb * 0.18f, 0.66f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.45f + d_l * fb * 0.82f + d_r * fb * 0.18f, 0.66f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float lp_cut = clampf(lp_cut_hz * (0.65f + 0.55f * edge_norm) + 600.0f * inst->fold_env, 250.0f, 5200.0f);
        float lp_alpha = clampf(KK_TWO_PI * lp_cut * inv_sr, 0.02f, 0.82f);

        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-KK_TWO_PI * 20.0f * inv_sr);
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

static const synaps_dsp_api_t g_kk_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    kk_create,
    kk_destroy,
    kk_reset,
    kk_set_sample_rate,
    kk_get_io_spec,
    kk_get_param_count,
    kk_get_param_info,
    kk_set_param,
    kk_get_param,
    kk_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_kk_api;
}
