#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define GLC_TWO_PI (6.28318530717958647692f)
#define GLC_HALF_PI (1.57079632679489661923f)
#define GLC_NUM_CRYSTALS 5u
#define GLC_MAX_DELAY_SEC 2.6f

typedef enum glc_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} glc_param_idx_t;

typedef struct glc_crystal {
    uint32_t idx;
    float base_hz;
    float drift_hz;
    float crack_env;
    float sustain_env;
    float ph1;
    float ph2;
    float ph3;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp_state;
} glc_crystal_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    glc_crystal_t crystals[GLC_NUM_CRYSTALS];
    double crack_accum_sec;
    uint32_t crack_counter;
    float wind_lp;
    float space_lfo_phase;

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

static const synaps_dsp_param_info_t g_glc_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 80.0f, 1200.0f, 220.0f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,    1.0f,   0.30f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,    1.0f,   0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,    1.0f,   0.62f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,    1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, GLC_TWO_PI);
    if (ph < 0.0f) ph += GLC_TWO_PI;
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

static void trigger_ice_crack(synaps_dsp_instance_t* inst,
                              uint32_t c_idx,
                              float base_hz,
                              float timb_n,
                              float strength) {
    static const float intervals[6] = { 1.0f, 1.25f, 1.5f, 1.875f, 2.0f, 2.5f };
    glc_crystal_t* c = &inst->crystals[c_idx % GLC_NUM_CRYSTALS];
    uint32_t idx = (inst->crack_counter + c_idx * 2u) % 6u;
    float s = clampf(strength, 0.2f, 1.2f);

    c->base_hz = clampf(base_hz * intervals[idx] * (1.0f + rng_signed(inst) * 0.015f), 65.0f, 2800.0f);
    c->drift_hz = rng_signed(inst) * (0.35f + 1.25f * timb_n);
    c->crack_env = clampf((0.35f + 0.65f * rng_unit(inst)) * s, 0.0f, 1.0f);
    c->sustain_env = clampf(c->sustain_env + (0.30f + 0.45f * rng_unit(inst)) * s, 0.15f, 1.0f);

    float slot = (GLC_NUM_CRYSTALS > 1u)
        ? ((float)c_idx / (float)(GLC_NUM_CRYSTALS - 1u))
        : 0.5f;
    c->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.90f + rng_signed(inst) * 0.12f, -0.95f, 0.95f);
}

static synaps_dsp_status_t glc_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->crack_accum_sec = 0.0;
    inst->crack_counter = 0u;
    inst->wind_lp = 0.0f;
    inst->space_lfo_phase = wrap_two_pi(rng_unit(inst) * GLC_TWO_PI);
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
    for (uint32_t i = 0u; i < GLC_NUM_CRYSTALS; ++i) {
        glc_crystal_t* c = &inst->crystals[i];
        memset(c, 0, sizeof(*c));
        c->idx = i;
        c->ph1 = wrap_two_pi(rng_unit(inst) * GLC_TWO_PI);
        c->ph2 = wrap_two_pi(rng_unit(inst) * GLC_TWO_PI);
        c->ph3 = wrap_two_pi(rng_unit(inst) * GLC_TWO_PI);
        c->drift_phase = wrap_two_pi(rng_unit(inst) * GLC_TWO_PI);
        c->pan_l = 0.70710678f;
        c->pan_r = 0.70710678f;
        trigger_ice_crack(inst, i, base_hz, timb_n, (i < 2u) ? 0.85f : 0.40f);
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t glc_create(double sample_rate,
                                     uint32_t max_block_frames,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)GLC_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_glc_params[i].default_val;
    }
    glc_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void glc_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t glc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return glc_reset_internal(instance, seed);
}

static synaps_dsp_status_t glc_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)GLC_MAX_DELAY_SEC) + 16u;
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
    return glc_reset_internal(instance, instance->seed);
}

static void glc_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t glc_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t glc_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_glc_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t glc_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_glc_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float glc_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t glc_process(synaps_dsp_instance_t* instance,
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
    float smooth_coeff = clampf(GLC_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(GLC_TWO_PI * 45.0f * inv_sr, 0.0005f, 0.05f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 80.0f, 1200.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float crack_hz = 0.22f + 2.6f * rate_n;
        instance->crack_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)crack_hz;
        while (instance->crack_accum_sec >= period) {
            instance->crack_accum_sec -= period;
            instance->crack_counter += 1u;
            uint32_t c_idx = (uint32_t)floorf(rng_unit(instance) * (float)GLC_NUM_CRYSTALS) % GLC_NUM_CRYSTALS;
            trigger_ice_crack(instance, c_idx, base_hz, timb_n, 0.50f + 0.50f * rng_unit(instance));
        }

        instance->wind_lp += 0.003f * (rng_signed(instance) - instance->wind_lp);
        instance->space_lfo_phase = wrap_two_pi(instance->space_lfo_phase + GLC_TWO_PI * (0.03f + 0.35f * space_n) * inv_sr);
        float lfo_s = sinf(instance->space_lfo_phase);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t c_idx = 0u; c_idx < GLC_NUM_CRYSTALS; ++c_idx) {
            glc_crystal_t* c = &instance->crystals[c_idx];

            c->crack_env *= expf(-(14.0f + 18.0f * timb_n) * inv_sr);
            c->sustain_env *= expf(-(0.45f + 0.65f * (1.0f - 0.30f * timb_n)) * inv_sr);
            if (c->crack_env < 1e-6f) c->crack_env = 0.0f;
            if (c->sustain_env < 1e-6f) c->sustain_env = 0.0f;

            c->drift_phase = wrap_two_pi(c->drift_phase + GLC_TWO_PI * (0.05f + 0.25f * rate_n + 0.03f * (float)c_idx) * inv_sr);
            float glide_hz = sinf(c->drift_phase) * c->drift_hz + c->crack_env * 28.0f * (0.3f + 0.7f * timb_n);
            float f1 = clampf(c->base_hz + glide_hz, 55.0f, 3600.0f);
            float f2 = clampf(f1 * (2.0f + 0.015f * timb_n), 110.0f, 7200.0f);
            float f3 = clampf(f1 * (3.0f - 0.02f * timb_n), 165.0f, 10800.0f);

            c->ph1 = wrap_two_pi(c->ph1 + GLC_TWO_PI * f1 * inv_sr);
            c->ph2 = wrap_two_pi(c->ph2 + GLC_TWO_PI * f2 * inv_sr);
            c->ph3 = wrap_two_pi(c->ph3 + GLC_TWO_PI * f3 * inv_sr);

            float s1 = sinf(c->ph1);
            float s2 = sinf(c->ph2 + 0.35f * c->crack_env);
            float s3 = sinf(c->ph3);

            float raw = s1 * (0.48f + 0.28f * c->sustain_env)
                      + s2 * (0.14f + 0.28f * timb_n) * (0.35f + 0.65f * c->crack_env)
                      + s3 * (0.06f + 0.24f * timb_n) * c->crack_env
                      + instance->wind_lp * (0.12f + 0.18f * space_n);

            float cut_hz = clampf(520.0f + 4800.0f * timb_n * (0.35f + 0.65f * c->crack_env) + 1200.0f * c->sustain_env, 220.0f, 9200.0f);
            float lp_a = clampf(GLC_TWO_PI * cut_hz * inv_sr, 0.008f, 0.75f);
            c->lp_state += lp_a * (raw - c->lp_state);

            float tl = cosf((c->pan_pos * 0.5f + 0.5f) * GLC_HALF_PI);
            float tr = sinf((c->pan_pos * 0.5f + 0.5f) * GLC_HALF_PI);
            c->pan_l += 0.004f * (tl - c->pan_l);
            c->pan_r += 0.004f * (tr - c->pan_r);

            float sig = c->lp_state * 0.36f;
            sum_l += sig * c->pan_l;
            sum_r += sig * c->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.22f + 0.75f * space_n + 0.06f * lfo_s), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.31f + 0.92f * space_n - 0.06f * lfo_s), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.018f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.018f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.28f + 0.38f * space_n, 0.0f, 0.65f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.14f + 0.50f * space_n, 0.0f, 0.62f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-GLC_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.20f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_glc_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    glc_create,
    glc_destroy,
    glc_reset,
    glc_set_sample_rate,
    glc_get_io_spec,
    glc_get_param_count,
    glc_get_param_info,
    glc_set_param,
    glc_get_param,
    glc_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_glc_api;
}
