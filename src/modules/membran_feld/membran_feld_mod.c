#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MF_TWO_PI 6.28318530717958647692f
#define MF_DEFAULT_SEED 1337ULL
#define MF_NUM_MODES 4u
#define MF_MAX_ECHO_SEC 1.55f

typedef enum mf_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_TENSION,
    PARAM_DAMPING,
    PARAM_IMPULSE,
    PARAM_BEND_AMT,
    PARAM_LP_CUTOFF,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} mf_param_idx_t;

typedef struct mf_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float mode_phases[MF_NUM_MODES];
    float mode_envs[MF_NUM_MODES];

    float slow_phase_a;
    float slow_phase_b;

    float strike_timer;
    float next_strike_sec;

    float mem_az;
    float mem_el;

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
} mf_inst_t;

static const float g_mode_ratios[MF_NUM_MODES] = { 1.0f, 1.593f, 2.135f, 2.653f };

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",   "Base Hz",   "Hz", "Membrane", 45.0f,  660.0f,  110.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "tension",   "Tension",   "",   "Membrane", 0.0f,   1.0f,    0.58f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "damping",   "Damping",   "",   "Membrane", 0.0f,   1.0f,    0.46f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "impulse",   "Impulse",   "",   "Strike",   0.0f,   1.0f,    0.64f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "bend_amt",  "Bend Amt",  "",   "Membrane", 0.0f,   1.0f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_cutoff", "LP Cutoff", "Hz", "Filter",   280.0f, 5200.0f, 2400.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",   "Echo FB",   "",   "Space",    0.0f,   1.0f,    0.38f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",     "Space",     "",   "Space",    0.0f,   1.0f,    0.60f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",  "Stereo W",  "",   "Space",    0.0f,   1.0f,    0.82f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",     "Level",     "",   "Output",   0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MF_TWO_PI);
    if (x < 0.0f) x += MF_TWO_PI;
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

static float rng01(mf_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(mf_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(mf_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void mf_fire_strike(mf_inst_t* inst, float strength) {
    const float dur = 0.32f;
    float s = clampf(strength * rng_range(inst, 0.70f, 1.25f), 0.25f, 1.35f);
    float tail_bias = clampf(dur / 0.32f, 0.50f, 1.50f);
    for (uint32_t m = 0u; m < MF_NUM_MODES; ++m) {
        float weight = (1.0f / (1.0f + (float)m * 0.55f)) * rng_range(inst, 0.65f, 1.20f);
        inst->mode_envs[m] = clampf(fmaxf(inst->mode_envs[m] * 0.30f, s * weight * tail_bias), 0.15f, 1.0f);
        inst->mode_phases[m] = wrap_two_pi(rng_range(inst, 0.0f, MF_TWO_PI));
    }
    inst->mem_az = rng_range(inst, -0.95f, 0.95f);
    inst->mem_el = rng_range(inst, -0.85f, 0.85f);
}

static synaps_dsp_status_t mf_realloc_echo(mf_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)MF_MAX_ECHO_SEC) + 128u;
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

static void mf_reset_state(mf_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : MF_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t m = 0u; m < MF_NUM_MODES; ++m) {
        inst->mode_phases[m] = wrap_two_pi(rng_range(inst, 0.0f, MF_TWO_PI));
        inst->mode_envs[m] = 0.0f;
    }

    inst->slow_phase_a = wrap_two_pi(rng_range(inst, 0.0f, MF_TWO_PI));
    inst->slow_phase_b = wrap_two_pi(rng_range(inst, 0.0f, MF_TWO_PI));

    inst->strike_timer = 0.0f;
    inst->next_strike_sec = rng_range(inst, 0.28f, 0.95f);

    inst->mem_az = rng_signed(inst) * 0.85f;
    inst->mem_el = rng_signed(inst) * 0.75f;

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

    mf_fire_strike(inst, 0.85f);
}

static synaps_dsp_status_t mf_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    mf_inst_t* inst = (mf_inst_t*)calloc(1, sizeof(mf_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (mf_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    mf_reset_state(inst, MF_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void mf_destroy(synaps_dsp_instance_t* instance) {
    mf_inst_t* inst = (mf_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t mf_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    mf_reset_state((mf_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mf_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mf_inst_t* inst = (mf_inst_t*)instance;
    if (mf_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    mf_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void mf_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const mf_inst_t* inst = (const mf_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t mf_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mf_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mf_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mf_inst_t* inst = (mf_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float mf_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const mf_inst_t* inst = (const mf_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t mf_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                mf_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                mf_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                mf_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mf_inst_t* inst = (mf_inst_t*)instance;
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
    float smooth_coeff = clampf(MF_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->mode_envs[0] < 0.20f) {
            mf_fire_strike(inst, clampf(0.85f + fabsf(cv1) * 0.25f, 0.50f, 1.35f));
        }

        float base_hz     = clampf(inst->smooth[PARAM_BASE_HZ]   * powf(2.0f, clampf(cv0 * 0.25f, -0.45f, 0.45f)), 45.0f, 660.0f);
        float tension_n   = clampf(inst->smooth[PARAM_TENSION]   + cv1 * 0.16f, 0.0f, 1.0f);
        float damping_n   = clampf(inst->smooth[PARAM_DAMPING]   + cv2 * 0.16f, 0.0f, 1.0f);
        float impulse_n   = clampf(inst->smooth[PARAM_IMPULSE]   + cv3 * 0.18f, 0.0f, 1.0f);
        float bend_amt    = clampf(inst->smooth[PARAM_BEND_AMT]  + cv2 * 0.10f, 0.0f, 1.0f);
        float lp_cut_hz   = clampf(inst->smooth[PARAM_LP_CUTOFF] + cv0 * 300.0f, 280.0f, 5200.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]   + cv3 * 0.10f, 0.0f, 1.0f);
        float space_n     = clampf(inst->smooth[PARAM_SPACE]     + cv3 * 0.14f, 0.0f, 1.0f);
        float stereo_n    = clampf(inst->smooth[PARAM_STEREO_W]  + cv2 * 0.12f, 0.0f, 1.0f);
        float level_n     = clampf(inst->smooth[PARAM_LEVEL]     + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_n <= 0.005f) level_n = 0.0f;

        inst->slow_phase_a = wrap_two_pi(inst->slow_phase_a + MF_TWO_PI * (0.012f + 0.055f * tension_n + rng_signed(inst) * 0.004f) * inv_sr);
        inst->slow_phase_b = wrap_two_pi(inst->slow_phase_b + MF_TWO_PI * (0.006f + 0.040f * damping_n + rng_signed(inst) * 0.004f) * inv_sr);
        float slow_a = sinf(inst->slow_phase_a);
        float slow_b = sinf(inst->slow_phase_b);

        float strike_rate = 0.35f + powf(impulse_n, 1.15f) * 2.60f;
        inst->strike_timer += inv_sr * strike_rate;
        if (inst->strike_timer >= inst->next_strike_sec) {
            inst->strike_timer = 0.0f;
            mf_fire_strike(inst, rng_range(inst, 0.55f, 1.15f));
            inst->next_strike_sec = rng_range(inst, 0.22f, 1.05f) / (0.65f + impulse_n * 0.85f);
        }

        float tension_scale = 0.75f + tension_n * 0.85f + 0.10f * slow_a;
        float base_decay_sec = 0.08f + (1.0f - damping_n) * 0.55f;

        float mem_sum = 0.0f;
        float max_env_01 = 0.0f;
        for (uint32_t m = 0u; m < MF_NUM_MODES; ++m) {
            float dec_sec = clampf(base_decay_sec / (1.0f + (float)m * (0.45f + 0.55f * damping_n)), 0.025f, 0.90f);
            float mode_decay = expf(-inv_sr / dec_sec);
            inst->mode_envs[m] *= mode_decay;
            if (fabsf(inst->mode_envs[m]) < 1e-12f) inst->mode_envs[m] = 0.0f;

            float bend = 1.0f + (1.0f - inst->mode_envs[m]) * (0.04f + 0.22f * bend_amt * (0.4f + 0.6f * tension_n));
            float m_hz = clampf(base_hz * g_mode_ratios[m] * tension_scale * (1.0f + 0.02f * slow_b), 38.0f, 4800.0f);
            inst->mode_phases[m] = wrap_two_pi(inst->mode_phases[m] + MF_TWO_PI * m_hz * bend * inv_sr);

            float w = (0.52f / (1.0f + (float)m * 0.55f)) * (0.45f + 0.75f * impulse_n);
            mem_sum += sinf(inst->mode_phases[m]) * inst->mode_envs[m] * w;
            if (m < 2u && inst->mode_envs[m] > max_env_01) max_env_01 = inst->mode_envs[m];
        }

        float micro_tex = rng_signed(inst) * (0.015f + 0.050f * impulse_n) * max_env_01;
        float core = soft_clip((mem_sum + micro_tex) * (1.05f + 0.55f * tension_n + 0.35f * impulse_n), 0.92f);

        float az = clampf(inst->mem_az * (0.20f + stereo_n * 0.95f), -1.0f, 1.0f);
        float pan = clampf(0.50f + 0.45f * az, 0.03f, 0.97f);
        float elev = 1.0f + inst->mem_el * 0.14f * stereo_n;
        int itd = (int)llroundf(az * (float)sr * 0.0008f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.15f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.15f;

        float spread = 0.20f + 0.45f * stereo_n;
        float raw_l = (core * cosf(pan * (float)M_PI * 0.5f) + d_itd_l) * elev;
        float raw_r = (core * sinf(pan * (float)M_PI * 0.5f) + d_itd_r) * (2.0f - elev);

        float s_l = raw_l * (0.5f + spread * 0.5f) + raw_r * (0.5f - spread * 0.5f);
        float s_r = raw_r * (0.5f + spread * 0.5f) + raw_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.055f + 0.18f * space_n), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.088f + 0.24f * space_n), 24.0f, max_tap);
        float fb = clampf(0.12f + 0.22f * space_n + 0.30f * echo_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.14f + 0.40f * space_n, 0.0f, 0.58f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.58f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.86f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.58f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.86f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float lp_hz = clampf(lp_cut_hz * (0.75f + 0.35f * (1.0f - damping_n)) + 320.0f * slow_a, 280.0f, 5600.0f);
        float lp_alpha = clampf(MF_TWO_PI * lp_hz * inv_sr, 0.02f, 0.82f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-MF_TWO_PI * 20.0f * inv_sr);
        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_n <= 0.01f) ? 0.0f : powf(clampf(level_n, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_mf_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mf_create,
    mf_destroy,
    mf_reset,
    mf_set_sample_rate,
    mf_get_io_spec,
    mf_get_param_count,
    mf_get_param_info,
    mf_set_param,
    mf_get_param,
    mf_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mf_api;
}
