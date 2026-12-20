#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MO_TWO_PI 6.28318530717958647692f
#define MO_DEFAULT_SEED 1337ULL
#define MO_MAX_ECHO_SEC 1.65f

typedef enum mo_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_ORBIT_SPD,
    PARAM_C_SPACE,
    PARAM_FRACT_HARM,
    PARAM_ESCAPE_DEC,
    PARAM_LP_CUTOFF,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} mo_param_idx_t;

typedef struct mo_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float zx;
    float zy;
    float cx;
    float cy;

    float ph_l;
    float ph_r;
    float harm_ph_l;
    float harm_ph_r;
    float slow_phase_a;
    float slow_phase_b;

    float escape_env;
    float spark_az;
    float spark_el;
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
} mo_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",    "Base Hz",    "Hz", "Orbit",  65.0f,  440.0f,  130.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "orbit_spd",  "Orbit Spd",  "",   "Orbit",  0.0f,   1.0f,    0.52f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "c_space",    "C Space",    "",   "Orbit",  0.0f,   1.0f,    0.62f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "fract_harm", "Fract Harm", "",   "Orbit",  0.0f,   1.0f,    0.68f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "escape_dec", "Escape Dec", "",   "Orbit",  0.0f,   1.0f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_cutoff",  "LP Cutoff",  "Hz", "Filter", 350.0f, 4600.0f, 2200.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",    "Echo FB",    "",   "Space",  0.0f,   1.0f,    0.44f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",      "Space",      "",   "Space",  0.0f,   1.0f,    0.72f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,   1.0f,    0.86f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MO_TWO_PI);
    if (x < 0.0f) x += MO_TWO_PI;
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

static float rng01(mo_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(mo_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(mo_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void mo_step_orbit_seed(mo_inst_t* inst, float strength) {
    inst->cx = -0.82f + 0.75f * rng01(inst) + 0.18f * rng_signed(inst);
    inst->cy = -0.45f + 0.90f * rng01(inst) + 0.15f * rng_signed(inst);
    inst->zx = inst->cx * 0.45f + rng_signed(inst) * 0.12f;
    inst->zy = inst->cy * 0.45f + rng_signed(inst) * 0.12f;
    inst->escape_env = clampf(fmaxf(inst->escape_env * 0.35f, strength * rng_range(inst, 0.75f, 1.25f)), 0.25f, 1.0f);
    inst->spark_az = rng_range(inst, -0.95f, 0.95f);
    inst->spark_el = rng_range(inst, -0.85f, 0.85f);
}

static synaps_dsp_status_t mo_realloc_echo(mo_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)MO_MAX_ECHO_SEC) + 128u;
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

static void mo_reset_state(mo_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : MO_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->zx = 0.12f;
    inst->zy = 0.06f;
    inst->cx = -0.74f;
    inst->cy = 0.18f;

    inst->ph_l = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));
    inst->ph_r = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));
    inst->harm_ph_l = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));
    inst->harm_ph_r = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));
    inst->slow_phase_a = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));
    inst->slow_phase_b = wrap_two_pi(rng_range(inst, 0.0f, MO_TWO_PI));

    inst->escape_env = 0.0f;
    inst->spark_az = rng_signed(inst) * 0.85f;
    inst->spark_el = rng_signed(inst) * 0.75f;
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

    mo_step_orbit_seed(inst, 0.75f);
}

static synaps_dsp_status_t mo_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    mo_inst_t* inst = (mo_inst_t*)calloc(1, sizeof(mo_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (mo_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    mo_reset_state(inst, MO_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void mo_destroy(synaps_dsp_instance_t* instance) {
    mo_inst_t* inst = (mo_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t mo_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    mo_reset_state((mo_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mo_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mo_inst_t* inst = (mo_inst_t*)instance;
    if (mo_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    mo_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void mo_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const mo_inst_t* inst = (const mo_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t mo_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mo_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mo_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mo_inst_t* inst = (mo_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float mo_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const mo_inst_t* inst = (const mo_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t mo_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                mo_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                mo_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                mo_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mo_inst_t* inst = (mo_inst_t*)instance;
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
    float smooth_coeff = clampf(MO_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->escape_env < 0.20f) {
            mo_step_orbit_seed(inst, rng_range(inst, 0.80f, 1.20f));
        }

        float base_hz     = clampf(inst->smooth[PARAM_BASE_HZ]    * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 65.0f, 440.0f);
        float spd_norm    = clampf(inst->smooth[PARAM_ORBIT_SPD]  + cv1 * 0.15f, 0.0f, 1.0f);
        float c_space_n   = clampf(inst->smooth[PARAM_C_SPACE]    + cv2 * 0.15f, 0.0f, 1.0f);
        float harm_norm   = clampf(inst->smooth[PARAM_FRACT_HARM] + cv3 * 0.10f, 0.0f, 1.0f);
        float esc_dec_n   = clampf(inst->smooth[PARAM_ESCAPE_DEC] + cv2 * 0.10f, 0.0f, 1.0f);
        float lp_cut_hz   = clampf(inst->smooth[PARAM_LP_CUTOFF]  + cv0 * 300.0f, 350.0f, 4600.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]    + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]      + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->slow_phase_a = wrap_two_pi(inst->slow_phase_a + MO_TWO_PI * (0.010f + 0.065f * c_space_n + rng_signed(inst) * 0.004f) * inv_sr);
        inst->slow_phase_b = wrap_two_pi(inst->slow_phase_b + MO_TWO_PI * (0.0045f + 0.038f * spd_norm + rng_signed(inst) * 0.004f) * inv_sr);
        float slow_a = sinf(inst->slow_phase_a);
        float slow_b = sinf(inst->slow_phase_b);

        inst->cx = -0.80f + c_space_n * 0.95f + 0.22f * slow_a;
        inst->cy = -0.35f + c_space_n * 0.75f + 0.22f * slow_b;

        uint32_t steps = 1u + (uint32_t)floorf(spd_norm * 3.0f);
        float mag2 = inst->zx * inst->zx + inst->zy * inst->zy;
        for (uint32_t s = 0u; s < steps; ++s) {
            float nx = inst->zx * inst->zx - inst->zy * inst->zy + inst->cx;
            float ny = 2.0f * inst->zx * inst->zy + inst->cy;
            mag2 = nx * nx + ny * ny;
            if (!isfinite(mag2) || mag2 > 3.6f) {
                nx = inst->cx * 0.45f + rng_signed(inst) * 0.08f;
                ny = inst->cy * 0.45f + rng_signed(inst) * 0.08f;
                mag2 = nx * nx + ny * ny;
                inst->escape_env = fmaxf(inst->escape_env, 0.85f);
                inst->spark_az = rng_range(inst, -0.95f, 0.95f);
                inst->spark_el = rng_range(inst, -0.85f, 0.85f);
            }
            inst->zx = clampf(nx, -2.5f, 2.5f);
            inst->zy = clampf(ny, -2.5f, 2.5f);
        }

        float rad_norm = clampf(sqrtf(fmaxf(mag2, 0.0f)) * 0.55f, 0.0f, 1.0f);
        float freq_l = clampf(base_hz * (1.0f + inst->zx * 0.42f + 0.04f * slow_a), 40.0f, 2200.0f);
        float freq_r = clampf(base_hz * (1.0f + inst->zy * 0.42f - 0.04f * slow_b), 40.0f, 2200.0f);

        float harm_hz_l = clampf(freq_l * (1.5f + 1.25f * rad_norm), 80.0f, 4400.0f);
        float harm_hz_r = clampf(freq_r * (2.0f + 1.50f * (1.0f - rad_norm)), 80.0f, 4400.0f);

        inst->ph_l = wrap_two_pi(inst->ph_l + MO_TWO_PI * freq_l * inv_sr);
        inst->ph_r = wrap_two_pi(inst->ph_r + MO_TWO_PI * freq_r * inv_sr);
        inst->harm_ph_l = wrap_two_pi(inst->harm_ph_l + MO_TWO_PI * harm_hz_l * inv_sr);
        inst->harm_ph_r = wrap_two_pi(inst->harm_ph_r + MO_TWO_PI * harm_hz_r * inv_sr);

        float esc_decay = expf(-inv_sr / (0.05f + 0.32f * esc_dec_n));
        inst->escape_env *= esc_decay;
        if (fabsf(inst->escape_env) < 1e-12f) inst->escape_env = 0.0f;

        float body_l = sinf(inst->ph_l) * 0.16f + sinf(wrap_two_pi(inst->ph_l * 2.0f)) * (0.10f * harm_norm);
        float body_r = sinf(inst->ph_r) * 0.16f + sinf(wrap_two_pi(inst->ph_r * 2.0f)) * (0.10f * harm_norm);

        float orbit_shimm_l = sinf(inst->harm_ph_l) * (0.06f + 0.14f * harm_norm) * (0.4f + 0.6f * rad_norm);
        float orbit_shimm_r = sinf(inst->harm_ph_r) * (0.06f + 0.14f * harm_norm) * (0.4f + 0.6f * (1.0f - rad_norm));

        float spark = (rng01(inst) < (0.0003f + 0.0025f * inst->escape_env * harm_norm))
            ? (rng_signed(inst) * 0.14f * inst->escape_env * rng_range(inst, 0.75f, 1.25f))
            : 0.0f;

        float az = clampf(inst->spark_az * (0.25f + 0.75f * stereo_norm), -1.0f, 1.0f);
        float elev = 1.0f + inst->spark_el * 0.14f * stereo_norm;
        int itd = (int)llroundf(az * (float)sr * 0.0008f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.14f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.14f;

        float raw_l = (body_l + orbit_shimm_l + spark + d_itd_l) * elev;
        float raw_r = (body_r + orbit_shimm_r - spark * 0.7f + d_itd_r) * (2.0f - elev);

        float spread = 0.25f + 0.45f * stereo_norm;
        float s_l = raw_l * (0.5f + spread * 0.5f) + raw_r * (0.5f - spread * 0.5f);
        float s_r = raw_r * (0.5f + spread * 0.5f) + raw_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.13f + 0.22f * space_norm + 0.03f * slow_a), 64.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.21f + 0.28f * space_norm - 0.03f * slow_b), 64.0f, max_tap);
        float fb = clampf(0.14f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.64f);
        float wet = clampf(0.22f + 0.42f * space_norm, 0.0f, 0.62f);
        float dry = 1.0f - 0.30f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.55f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.66f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.55f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.66f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float cut_hz = clampf(lp_cut_hz * (0.55f + 0.75f * rad_norm), 220.0f, 5600.0f);
        float lp_alpha = clampf(MO_TWO_PI * cut_hz * inv_sr, 0.015f, 0.82f);

        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-MO_TWO_PI * 20.0f * inv_sr);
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

static const synaps_dsp_api_t g_mo_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mo_create,
    mo_destroy,
    mo_reset,
    mo_set_sample_rate,
    mo_get_io_spec,
    mo_get_param_count,
    mo_get_param_info,
    mo_set_param,
    mo_get_param,
    mo_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mo_api;
}
