#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TEC_TWO_PI (6.28318530717958647692f)
#define TEC_HALF_PI (1.57079632679489661923f)
#define TEC_NUM_PLATES 5u
#define TEC_MAX_DELAY_SEC 2.6f

typedef enum tec_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} tec_param_idx_t;

typedef struct tec_plate {
    uint32_t idx;
    float base_hz;
    float target_hz;
    float shift_env;
    float fault_env;
    float ph_sub;
    float ph_fault;
    float ph_grit;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp1;
    float lp2;
} tec_plate_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    tec_plate_t plates[TEC_NUM_PLATES];
    double slip_accum_sec;
    uint32_t slip_counter;
    float stress_lfo_phase;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float dly_lp_l;
    float dly_lp_r;
    float hp_l;
    float hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_tec_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 32.0f, 280.0f, 65.41f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,  1.0f,   0.26f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,  1.0f,   0.48f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,  1.0f,   0.56f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,  1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, TEC_TWO_PI);
    if (ph < 0.0f) ph += TEC_TWO_PI;
    return ph;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ax = fabsf(x);
    float knee = lim * 0.65f;
    if (ax <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span * 1.15f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng_unit(synaps_dsp_instance_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(synaps_dsp_instance_t* inst) {
    return rng_unit(inst) * 2.0f - 1.0f;
}

static void trigger_plate_slip(synaps_dsp_instance_t* inst,
                               uint32_t p_idx,
                               float base_hz,
                               float timb_n) {
    static const float ratios[6] = { 0.5f, 0.75f, 1.0f, 1.125f, 1.3333f, 1.75f };
    tec_plate_t* p = &inst->plates[p_idx % TEC_NUM_PLATES];
    uint32_t idx = (inst->slip_counter + p_idx * 2u) % 6u;

    p->target_hz = clampf(base_hz * ratios[idx] * (1.0f + rng_signed(inst) * 0.015f), 22.0f, 750.0f);
    p->shift_env = clampf(p->shift_env + (0.35f + 0.55f * rng_unit(inst)), 0.20f, 1.0f);
    p->fault_env = clampf((0.25f + 0.75f * rng_unit(inst)) * (0.35f + 0.65f * timb_n), 0.0f, 1.0f);

    float slot = (TEC_NUM_PLATES > 1u)
        ? ((float)p_idx / (float)(TEC_NUM_PLATES - 1u))
        : 0.5f;
    p->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.85f + rng_signed(inst) * 0.10f, -0.92f, 0.92f);
}

static synaps_dsp_status_t tec_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->slip_accum_sec = 0.0;
    inst->slip_counter = 0u;
    inst->stress_lfo_phase = wrap_two_pi(rng_unit(inst) * TEC_TWO_PI);
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) {
        memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    }
    if (inst->dly_r && inst->dly_cap > 0u) {
        memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    float base_hz = inst->smooth[PARAM_BASE_HZ];
    float timb_n = inst->smooth[PARAM_TIMBRE];
    for (uint32_t i = 0u; i < TEC_NUM_PLATES; ++i) {
        tec_plate_t* p = &inst->plates[i];
        memset(p, 0, sizeof(*p));
        p->idx = i;
        p->base_hz = clampf(base_hz * (0.5f + 0.25f * (float)i), 22.0f, 750.0f);
        p->target_hz = p->base_hz;
        p->ph_sub = wrap_two_pi(rng_unit(inst) * TEC_TWO_PI);
        p->ph_fault = wrap_two_pi(rng_unit(inst) * TEC_TWO_PI);
        p->ph_grit = wrap_two_pi(rng_unit(inst) * TEC_TWO_PI);
        p->drift_phase = wrap_two_pi(rng_unit(inst) * TEC_TWO_PI);
        p->pan_l = 0.70710678f;
        p->pan_r = 0.70710678f;
        trigger_plate_slip(inst, i, base_hz, timb_n);
        p->shift_env *= (i < 2u) ? 0.85f : 0.40f;
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tec_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)TEC_MAX_DELAY_SEC) + 16u;
    if (cap < 256u) cap = 256u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l);
        free(inst->dly_r);
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_tec_params[i].default_val;
    }
    tec_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void tec_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t tec_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return tec_reset_internal(instance, seed);
}

static synaps_dsp_status_t tec_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)TEC_MAX_DELAY_SEC) + 16u;
    if (cap < 256u) cap = 256u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl);
        free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->dly_l);
    free(instance->dly_r);
    instance->dly_l = nl;
    instance->dly_r = nr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return tec_reset_internal(instance, instance->seed);
}

static void tec_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t tec_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t tec_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_tec_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tec_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_tec_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float tec_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t tec_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : instance->sample_rate;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    uint32_t cap = instance->dly_cap;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    float smooth_coeff = clampf(TEC_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(TEC_TWO_PI * 22.0f * inv_sr, 0.0003f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 32.0f, 280.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float slip_hz = 0.18f + 1.85f * rate_n;
        instance->slip_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)slip_hz;
        while (instance->slip_accum_sec >= period) {
            instance->slip_accum_sec -= period;
            instance->slip_counter += 1u;
            uint32_t p_idx = (uint32_t)floorf(rng_unit(instance) * (float)TEC_NUM_PLATES) % TEC_NUM_PLATES;
            trigger_plate_slip(instance, p_idx, base_hz, timb_n);
        }

        instance->stress_lfo_phase = wrap_two_pi(instance->stress_lfo_phase + TEC_TWO_PI * (0.03f + 0.25f * rate_n) * inv_sr);
        float stress_lfo = sinf(instance->stress_lfo_phase);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t p_idx = 0u; p_idx < TEC_NUM_PLATES; ++p_idx) {
            tec_plate_t* p = &instance->plates[p_idx];

            p->shift_env *= expf(-(0.38f + 0.58f * (1.0f - 0.30f * space_n)) * inv_sr);
            p->fault_env *= expf(-(5.5f + 8.5f * timb_n) * inv_sr);
            if (p->shift_env < 1e-6f) p->shift_env = 0.0f;
            if (p->fault_env < 1e-6f) p->fault_env = 0.0f;

            p->drift_phase = wrap_two_pi(p->drift_phase + TEC_TWO_PI * (0.04f + 0.18f * rate_n + 0.02f * (float)p_idx) * inv_sr);
            float glide = clampf(TEC_TWO_PI * (1.2f + 3.6f * rate_n) * inv_sr, 0.00015f, 0.025f);
            p->base_hz += glide * (p->target_hz - p->base_hz);

            float f_sub = clampf(p->base_hz * (0.5f + 0.012f * sinf(p->drift_phase)), 18.0f, 650.0f);
            float f_fault = clampf(p->base_hz * (1.0f + 0.01f * stress_lfo + 0.08f * p->fault_env), 24.0f, 1200.0f);
            float f_grit = clampf(f_fault * (1.5f + 0.8f * timb_n), 45.0f, 2200.0f);

            p->ph_sub = wrap_two_pi(p->ph_sub + TEC_TWO_PI * f_sub * inv_sr);
            p->ph_fault = wrap_two_pi(p->ph_fault + TEC_TWO_PI * f_fault * inv_sr);
            p->ph_grit = wrap_two_pi(p->ph_grit + TEC_TWO_PI * f_grit * inv_sr);

            float s_sub = sinf(p->ph_sub);
            float s_fault = sinf(p->ph_fault + (0.20f + 0.75f * timb_n) * s_sub);
            float s_grit = sinf(p->ph_grit) * p->fault_env;

            float raw = s_sub * (0.58f + 0.28f * p->shift_env)
                      + s_fault * (0.20f + 0.30f * timb_n) * (0.30f + 0.70f * p->shift_env)
                      + s_grit * (0.06f + 0.22f * timb_n);
            raw = soft_clip(raw, 1.0f);

            float cut_hz = clampf(110.0f + 1300.0f * timb_n * (0.35f + 0.65f * p->fault_env) + 320.0f * p->shift_env, 70.0f, 3400.0f);
            float lp_a = clampf(TEC_TWO_PI * cut_hz * inv_sr, 0.002f, 0.50f);
            p->lp1 += lp_a * (raw - p->lp1);
            p->lp2 += lp_a * (p->lp1 - p->lp2);

            float amp = (0.18f + 0.34f * p->shift_env) * 0.40f;
            float sig = soft_clip(p->lp2 * amp, 0.95f);

            float p_pos = clampf(p->pan_pos + 0.10f * stress_lfo, -0.92f, 0.92f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * TEC_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * TEC_HALF_PI);
            p->pan_l += 0.004f * (tl - p->pan_l);
            p->pan_r += 0.004f * (tr - p->pan_r);

            sum_l += sig * p->pan_l;
            sum_r += sig * p->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.22f + 0.74f * space_n + 0.05f * stress_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.32f + 0.92f * space_n - 0.05f * stress_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.014f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.014f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.24f + 0.34f * space_n, 0.0f, 0.58f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.12f + 0.46f * space_n, 0.0f, 0.58f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-TEC_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(clampf(level_n, 0.0f, 1.0f), 0.72f) * 1.20f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_tec_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    tec_create,
    tec_destroy,
    tec_reset,
    tec_set_sample_rate,
    tec_get_io_spec,
    tec_get_param_count,
    tec_get_param_info,
    tec_set_param,
    tec_get_param,
    tec_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_tec_api;
}
