#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HA_TWO_PI 6.28318530717958647692f
#define HA_HALF_PI 1.57079632679489661923f
#define HA_DEFAULT_SEED 1337ULL
#define HA_MAX_ECHO_SEC 1.65f

typedef enum ha_param_idx {
    PARAM_FLOW_HZ = 0,
    PARAM_CAVIT_AMT,
    PARAM_VORTEX_RT,
    PARAM_PIPE_LP,
    PARAM_TURB_AMT,
    PARAM_BUB_RATE,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} ha_param_idx_t;

typedef struct ha_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float flow_phase;
    float vortex_phase;
    float bubble_phase;
    float slow_phase_a;
    float slow_phase_b;

    float surge_env;
    float hydro_drift_a;
    float hydro_drift_b;
    float bubble_env;
    float bubble_freq_hz;
    float bubble_az;
    float bubble_el;

    float turb_l;
    float turb_r;
    float lp_l;
    float lp_r;
    float hp_l;
    float hp_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;
} ha_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "flow_hz",   "Flow Hz",   "Hz", "Hydro",  40.0f,  260.0f,  82.0f,   1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "cavit_amt", "Cavit Amt", "",   "Hydro",  0.0f,   1.0f,    0.64f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "vortex_rt", "Vortex Rt", "",   "Hydro",  0.0f,   1.0f,    0.58f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "pipe_lp",   "Pipe LP",   "Hz", "Filter", 250.0f, 3800.0f, 1650.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "turb_amt",  "Turb Amt",  "",   "Hydro",  0.0f,   1.0f,    0.52f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "bub_rate",  "Bub Rate",  "",   "Hydro",  0.0f,   1.0f,    0.55f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",   "Echo FB",   "",   "Space",  0.0f,   1.0f,    0.46f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",     "Space",     "",   "Space",  0.0f,   1.0f,    0.72f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",  "Stereo W",  "",   "Space",  0.0f,   1.0f,    0.86f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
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
    float x = fmodf(a, HA_TWO_PI);
    if (x < 0.0f) x += HA_TWO_PI;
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

static float rng01(ha_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(ha_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(ha_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void ha_trigger_surge(ha_inst_t* inst, float strength) {
    float s = clampf(strength * rng_range(inst, 0.65f, 1.25f), 0.2f, 1.3f);
    inst->surge_env = clampf(fmaxf(inst->surge_env * 0.35f, s), 0.2f, 1.0f);
    inst->bubble_env = clampf(fmaxf(inst->bubble_env * 0.3f, s), 0.25f, 1.0f);
    inst->bubble_freq_hz = rng_range(inst, 520.0f, 2650.0f);
    inst->bubble_az = rng_range(inst, -0.95f, 0.95f);
    inst->bubble_el = rng_range(inst, -0.8f, 0.8f);
    inst->bubble_phase = 0.0f;
}

static synaps_dsp_status_t ha_realloc_echo(ha_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)HA_MAX_ECHO_SEC) + 128u;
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

static void ha_reset_state(ha_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : HA_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->flow_phase = wrap_two_pi(rng_range(inst, 0.0f, HA_TWO_PI));
    inst->vortex_phase = wrap_two_pi(rng_range(inst, 0.0f, HA_TWO_PI));
    inst->bubble_phase = wrap_two_pi(rng_range(inst, 0.0f, HA_TWO_PI));
    inst->slow_phase_a = wrap_two_pi(rng_range(inst, 0.0f, HA_TWO_PI));
    inst->slow_phase_b = wrap_two_pi(rng_range(inst, 0.0f, HA_TWO_PI));

    inst->surge_env = 0.0f;
    inst->hydro_drift_a = 0.42f;
    inst->hydro_drift_b = 1.73f;
    inst->bubble_env = 0.0f;
    inst->bubble_freq_hz = rng_range(inst, 650.0f, 2200.0f);
    inst->bubble_az = rng_signed(inst) * 0.85f;
    inst->bubble_el = rng_signed(inst) * 0.75f;

    inst->turb_l = 0.0f;
    inst->turb_r = 0.0f;
    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }

    ha_trigger_surge(inst, 0.7f);
}

static synaps_dsp_status_t ha_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    ha_inst_t* inst = (ha_inst_t*)calloc(1, sizeof(ha_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (ha_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    ha_reset_state(inst, HA_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ha_destroy(synaps_dsp_instance_t* instance) {
    ha_inst_t* inst = (ha_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t ha_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ha_reset_state((ha_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ha_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
    if (ha_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ha_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ha_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ha_inst_t* inst = (const ha_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ha_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ha_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ha_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ha_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const ha_inst_t* inst = (const ha_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t ha_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                ha_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                ha_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                ha_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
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
    float smooth_coeff = clampf(HA_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(HA_TWO_PI * 20.0f * inv_sr, 0.0005f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        inst->hydro_drift_a = wrap_two_pi(inst->hydro_drift_a + inv_sr * 0.13f);
        inst->hydro_drift_b = wrap_two_pi(inst->hydro_drift_b + inv_sr * 0.2103f);
        float drift_mod_a = 0.5f + 0.5f * sinf(inst->hydro_drift_a);
        float drift_mod_b = 0.5f + 0.5f * cosf(inst->hydro_drift_b);

        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->surge_env < 0.25f) {
            ha_trigger_surge(inst, 0.90f);
        }

        float flow_hz     = clampf(inst->smooth[PARAM_FLOW_HZ] * (0.86f + 0.28f * drift_mod_a) * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 40.0f, 260.0f);
        float cavit_norm  = clampf(inst->smooth[PARAM_CAVIT_AMT] + cv1 * 0.15f, 0.0f, 1.0f);
        float vortex_norm = clampf(inst->smooth[PARAM_VORTEX_RT] + cv2 * 0.15f, 0.0f, 1.0f);
        float pipe_lp_hz  = clampf(inst->smooth[PARAM_PIPE_LP] * (0.82f + 0.36f * drift_mod_b) + cv0 * 300.0f, 250.0f, 3800.0f);
        float turb_amt    = clampf(inst->smooth[PARAM_TURB_AMT]  + cv1 * 0.12f, 0.0f, 1.0f);
        float bub_rate    = clampf(inst->smooth[PARAM_BUB_RATE]  + cv2 * 0.12f, 0.0f, 1.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]   + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]     + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]     + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float rand_drift_a = rng_signed(inst) * 0.008f * (0.2f + vortex_norm);
        float rand_drift_b = rng_signed(inst) * 0.006f * (0.2f + cavit_norm);
        inst->slow_phase_a = wrap_two_pi(inst->slow_phase_a + HA_TWO_PI * (0.011f + 0.065f * vortex_norm + rand_drift_a) * inv_sr);
        inst->slow_phase_b = wrap_two_pi(inst->slow_phase_b + HA_TWO_PI * (0.005f + 0.042f * cavit_norm  + rand_drift_b) * inv_sr);

        float slow_a = sinf(inst->slow_phase_a);
        float slow_b = sinf(inst->slow_phase_b);

        float eff_flow_hz = clampf(flow_hz * (1.0f + 0.24f * slow_a + 0.14f * sinf(inst->vortex_phase + 0.7f * slow_a) * vortex_norm), 28.0f, 680.0f);
        inst->flow_phase = wrap_two_pi(inst->flow_phase + HA_TWO_PI * eff_flow_hz * inv_sr);

        inst->vortex_phase = wrap_two_pi(inst->vortex_phase + HA_TWO_PI * (0.12f + vortex_norm * 1.65f) * inv_sr);
        float vortex_wave = 0.5f + 0.5f * sinf(inst->vortex_phase);
        float eddy_mod = sinf(inst->vortex_phase + 0.7f * slow_a);
        float vortex_hz = clampf(eff_flow_hz * (1.65f + 1.35f * vortex_wave + 0.45f * slow_b), 55.0f, 1800.0f);
        inst->vortex_phase = wrap_two_pi(inst->vortex_phase + HA_TWO_PI * vortex_hz * inv_sr);

        float surge_decay = expf(-inv_sr / (0.18f + 0.35f * (0.5f + 0.5f * slow_b)));
        float bubble_decay = expf(-inv_sr / (0.010f + 0.022f * cavit_norm));

        inst->surge_env *= surge_decay;
        inst->bubble_env *= bubble_decay;
        if (fabsf(inst->surge_env) < 1e-12f) inst->surge_env = 0.0f;
        if (fabsf(inst->bubble_env) < 1e-12f) inst->bubble_env = 0.0f;

        float spawn_prob = (0.00025f + 0.0045f * cavit_norm * (0.4f + 0.9f * bub_rate)) *
                           (0.35f + 0.65f * vortex_wave) *
                           (0.5f + 0.5f * (0.5f + 0.5f * slow_b));
        if (rng01(inst) < spawn_prob) {
            inst->bubble_env = clampf(0.35f + 0.65f * powf(rng01(inst), 1.2f), 0.15f, 1.0f);
            inst->bubble_freq_hz = clampf(360.0f + 2550.0f * rng01(inst) * (0.45f + 0.55f * cavit_norm), 200.0f, 3600.0f);
            inst->bubble_az = rng_range(inst, -0.95f, 0.95f);
            inst->bubble_el = rng_range(inst, -0.85f, 0.85f);
            inst->bubble_phase = 0.0f;
        }

        float cur_bub_hz = inst->bubble_freq_hz * (0.72f + 0.58f * inst->bubble_env + rng_signed(inst) * 0.015f);
        inst->bubble_phase = wrap_two_pi(inst->bubble_phase + HA_TWO_PI * cur_bub_hz * inv_sr);

        float turb_cut_hz = clampf(260.0f + 1900.0f * (0.5f + 0.5f * vortex_wave) * (0.3f + 0.7f * vortex_norm), 120.0f, 3600.0f);
        float turb_alpha = clampf(HA_TWO_PI * turb_cut_hz * inv_sr, 0.01f, 0.75f);

        float n_raw = rng_signed(inst) * (0.85f + 0.3f * rng01(inst));
        inst->turb_l += turb_alpha * (n_raw * (0.6f + 0.4f * eddy_mod) - inst->turb_l);
        inst->turb_r += turb_alpha * (n_raw * (0.6f - 0.4f * eddy_mod) - inst->turb_r);

        float spread = 0.25f + 0.45f * stereo_norm;
        float flow_body = sinf(inst->flow_phase) * (0.06f + 0.14f * inst->surge_env) * (0.45f + 0.55f * (0.5f + 0.5f * slow_a));
        float vortex_tone = sinf(inst->vortex_phase) * (0.04f + 0.12f * vortex_norm) * (0.3f + 0.7f * vortex_wave);
        float bub_pop = sinf(inst->bubble_phase) * inst->bubble_env * 0.22f * (0.3f + 0.7f * cavit_norm);

        float b_az = clampf(inst->bubble_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float b_pan = clampf(0.5f + 0.45f * b_az, 0.03f, 0.97f);
        float b_elev = 1.0f + inst->bubble_el * 0.14f * stereo_norm;
        float b_gain_l = cosf(b_pan * HA_HALF_PI) * b_elev;
        float b_gain_r = sinf(b_pan * HA_HALF_PI) * (2.0f - b_elev);
        int b_itd = (int)llroundf(b_az * (float)sr * 0.0008f);

        uint32_t off_l = (b_itd > 0) ? (uint32_t)b_itd : 0u;
        uint32_t off_r = (b_itd < 0) ? (uint32_t)(-b_itd) : 0u;
        float b_echo_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.16f;
        float b_echo_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.16f;

        float turb_scale = 0.10f + 0.32f * turb_amt * (0.4f + 0.6f * vortex_norm);
        float sig_l = flow_body * (0.5f - spread * 0.35f) +
                      vortex_tone * (0.5f - spread * 0.5f) +
                      (bub_pop + b_echo_l) * b_gain_l +
                      inst->turb_l * turb_scale;
        float sig_r = flow_body * (0.5f + spread * 0.35f) +
                      vortex_tone * (0.5f + spread * 0.5f) +
                      (bub_pop + b_echo_r) * b_gain_r +
                      inst->turb_r * turb_scale;

        float s_l = sig_l * (0.5f + spread * 0.5f) + sig_r * (0.5f - spread * 0.5f);
        float s_r = sig_r * (0.5f + spread * 0.5f) + sig_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.12f + 0.20f * space_norm + 0.03f * slow_a), 48.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.20f + 0.26f * space_norm - 0.03f * slow_b), 48.0f, max_tap);
        float fb = clampf(0.14f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.64f);
        float wet = clampf(0.20f + 0.40f * space_norm, 0.0f, 0.58f);
        float dry = 1.0f - 0.28f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.50f + d_r * fb * 0.82f + d_l * fb * 0.18f, 0.65f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.50f + d_l * fb * 0.82f + d_r * fb * 0.18f, 0.65f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float eff_lp_hz = clampf(pipe_lp_hz * (0.65f + 0.65f * (0.5f + 0.5f * slow_a)), 180.0f, 4800.0f);
        float lp_alpha = clampf(HA_TWO_PI * eff_lp_hz * inv_sr, 0.015f, 0.80f);

        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        inst->hp_l += hp_alpha * (inst->lp_l - inst->hp_l);
        inst->hp_r += hp_alpha * (inst->lp_r - inst->hp_r);

        float dc_r = expf(-HA_TWO_PI * 20.0f * inv_sr);
        float in_dc_l = inst->lp_l - inst->hp_l * 0.25f;
        float dc_l = in_dc_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = in_dc_l;
        inst->dc_y_l = dc_l;

        float in_dc_r = inst->lp_r - inst->hp_r * 0.25f;
        float dc_r_val = in_dc_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = in_dc_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.65f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.90f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.90f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ha_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ha_create,
    ha_destroy,
    ha_reset,
    ha_set_sample_rate,
    ha_get_io_spec,
    ha_get_param_count,
    ha_get_param_info,
    ha_set_param,
    ha_get_param,
    ha_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ha_api;
}
