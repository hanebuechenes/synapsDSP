#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define LR_TWO_PI 6.28318530717958647692f
#define LR_DEFAULT_SEED 1337ULL
#define LR_MAX_ECHO_SEC 1.55f

typedef enum lr_param_idx {
    PARAM_CHAOS_SPD = 0,
    PARAM_NOISE_AMT,
    PARAM_FILTER_HZ,
    PARAM_RHO_DRIFT,
    PARAM_SIGMA_AMT,
    PARAM_KICK_DECAY,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} lr_param_idx_t;

typedef struct lr_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float lx;
    float ly;
    float lz;
    float kick_env;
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
} lr_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "chaos_spd",  "Chaos Spd",  "",   "Chaos",  0.0f,   1.0f,    0.52f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "noise_amt",  "Noise Amt",  "",   "Chaos",  0.0f,   1.0f,    0.62f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "filter_hz",  "Filter Hz",  "Hz", "Filter", 220.0f, 4200.0f, 1450.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "rho_drift",  "Rho Drift",  "",   "Chaos",  0.0f,   1.0f,    0.48f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "sigma_amt",  "Sigma Amt",  "",   "Chaos",  0.0f,   1.0f,    0.50f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "kick_decay", "Kick Decay", "",   "Chaos",  0.0f,   1.0f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",    "Echo FB",    "",   "Space",  0.0f,   1.0f,    0.40f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",      "Space",      "",   "Space",  0.0f,   1.0f,    0.66f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,   1.0f,    0.84f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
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

static float rng01(lr_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(lr_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(lr_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void lr_kick_attractor(lr_inst_t* inst, float strength) {
    float s = clampf(strength * rng_range(inst, 0.7f, 1.3f), 0.3f, 1.5f);
    inst->lx += rng_signed(inst) * 1.8f * s;
    inst->ly += rng_signed(inst) * 1.8f * s;
    inst->kick_env = clampf(fmaxf(inst->kick_env * 0.35f, s), 0.2f, 1.0f);
}

static synaps_dsp_status_t lr_realloc_echo(lr_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)LR_MAX_ECHO_SEC) + 128u;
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

static void lr_reset_state(lr_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : LR_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->lx = 0.1f;
    inst->ly = 0.0f;
    inst->lz = 0.0f;
    inst->kick_env = 0.0f;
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
}

static synaps_dsp_status_t lr_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    lr_inst_t* inst = (lr_inst_t*)calloc(1, sizeof(lr_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (lr_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    lr_reset_state(inst, LR_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void lr_destroy(synaps_dsp_instance_t* instance) {
    lr_inst_t* inst = (lr_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t lr_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    lr_reset_state((lr_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t lr_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    lr_inst_t* inst = (lr_inst_t*)instance;
    if (lr_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    lr_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void lr_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const lr_inst_t* inst = (const lr_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t lr_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t lr_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t lr_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    lr_inst_t* inst = (lr_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float lr_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const lr_inst_t* inst = (const lr_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t lr_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                lr_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                lr_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                lr_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    lr_inst_t* inst = (lr_inst_t*)instance;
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
    float smooth_coeff = clampf(LR_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->kick_env < 0.15f) {
            lr_kick_attractor(inst, rng_range(inst, 0.80f, 1.20f));
        }

        float spd_norm    = clampf(inst->smooth[PARAM_CHAOS_SPD]  + cv1 * 0.15f, 0.0f, 1.0f);
        float noise_norm  = clampf(inst->smooth[PARAM_NOISE_AMT]  + cv2 * 0.15f, 0.0f, 1.0f);
        float filter_hz   = clampf(inst->smooth[PARAM_FILTER_HZ]  * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 220.0f, 4200.0f);
        float rho_norm    = clampf(inst->smooth[PARAM_RHO_DRIFT]  + cv3 * 0.10f, 0.0f, 1.0f);
        float sigma_norm  = clampf(inst->smooth[PARAM_SIGMA_AMT]  + cv2 * 0.12f, 0.0f, 1.0f);
        float kick_dec_n  = clampf(inst->smooth[PARAM_KICK_DECAY] + cv3 * 0.08f, 0.0f, 1.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]    + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]      + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float dt = clampf((0.0012f + spd_norm * 0.0065f) * (256.0f / 128.0f) * inv_sr * 48000.0f, 0.0005f, 0.014f);
        float sigma = 6.0f + sigma_norm * 12.0f;
        float rho = 24.0f + rho_norm * 10.0f;
        float beta = 8.0f / 3.0f;

        float dx = sigma * (inst->ly - inst->lx);
        float dy = inst->lx * (rho - inst->lz) - inst->ly;
        float dz = inst->lx * inst->ly - beta * inst->lz;
        inst->lx += dx * dt;
        inst->ly += dy * dt;
        inst->lz += dz * dt;

        if (!isfinite(inst->lx) || !isfinite(inst->ly) || !isfinite(inst->lz) ||
            fabsf(inst->lx) > 35.0f || fabsf(inst->ly) > 35.0f || fabsf(inst->lz) > 60.0f) {
            inst->lx = 0.1f;
            inst->ly = 0.0f;
            inst->lz = 0.0f;
        }

        float norm_x = clampf(0.5f + inst->lx / 36.0f, 0.0f, 1.0f);
        float norm_y = clampf(0.5f + inst->ly / 36.0f, 0.0f, 1.0f);
        float norm_z = clampf(inst->lz / 50.0f, 0.0f, 1.0f);

        float lp_alpha_l = clampf(LR_TWO_PI * filter_hz * (0.6f + 0.8f * norm_x) * inv_sr, 0.015f, 0.82f);
        float lp_alpha_r = clampf(LR_TWO_PI * filter_hz * (0.6f + 0.8f * norm_y) * inv_sr, 0.015f, 0.82f);
        float kick_dec = expf(-inv_sr / (0.025f + 0.14f * kick_dec_n));
        inst->kick_env *= kick_dec;
        if (fabsf(inst->kick_env) < 1e-12f) inst->kick_env = 0.0f;

        float n_l = rng_signed(inst) * (0.28f * noise_norm + 0.14f * inst->kick_env) * rng_range(inst, 0.85f, 1.15f);
        float n_r = rng_signed(inst) * (0.28f * noise_norm + 0.14f * inst->kick_env) * rng_range(inst, 0.85f, 1.15f);

        inst->lp_l += lp_alpha_l * (n_l - inst->lp_l);
        inst->lp_r += lp_alpha_r * (n_r - inst->lp_r);

        float az = clampf((norm_x - 0.5f) * 2.0f * (0.25f + 0.75f * stereo_norm), -1.0f, 1.0f);
        float elev = 1.0f + (norm_z - 0.5f) * 0.24f * stereo_norm;
        int itd = (int)llroundf(az * (float)sr * 0.0008f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.15f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.15f;

        float raw_l = (inst->lp_l + d_itd_l) * elev;
        float raw_r = (inst->lp_r + d_itd_r) * (2.0f - elev);

        float spread = 0.25f + 0.45f * stereo_norm;
        float s_l = raw_l * (0.5f + spread * 0.5f) + raw_r * (0.5f - spread * 0.5f);
        float s_r = raw_r * (0.5f + spread * 0.5f) + raw_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.060f + 0.18f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.098f + 0.24f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.12f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.16f + 0.40f * space_norm, 0.0f, 0.58f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.46f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.68f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.46f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.68f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        raw_l = s_l * dry + d_l * wet;
        raw_r = s_r * dry + d_r * wet;

        float dc_r = expf(-LR_TWO_PI * 20.0f * inv_sr);
        float dc_l = raw_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = raw_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = raw_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = raw_r;
        inst->dc_y_r = dc_r_val;

        // Geglaettetes 3D-Raum-Morphing ohne Sample-Klicks
        float pan_pos = clampf(0.5f + (norm_x - 0.5f) * (0.2f + 0.8f * stereo_norm), 0.05f, 0.95f);
        float pan_l = cosf(pan_pos * 1.5707963f);
        float pan_r = sinf(pan_pos * 1.5707963f);

        float elev_tilt = clampf((norm_z - 0.5f) * 0.25f * stereo_norm, -0.20f, 0.20f);
        float l_3d = dc_l * pan_l * (1.0f + elev_tilt);
        float r_3d = dc_r_val * pan_r * (1.0f - elev_tilt);

        float depth_att = 1.0f - 0.12f * space_norm * echo_fb_n;
        float out_gain = (level_norm <= 0.005f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.65f) * 1.35f * depth_att;

        out_l[i] = soft_clip(l_3d * out_gain, 0.78f);
        out_r[i] = soft_clip(r_3d * out_gain, 0.78f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_lr_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    lr_create,
    lr_destroy,
    lr_reset,
    lr_set_sample_rate,
    lr_get_io_spec,
    lr_get_param_count,
    lr_get_param_info,
    lr_set_param,
    lr_get_param,
    lr_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_lr_api;
}
