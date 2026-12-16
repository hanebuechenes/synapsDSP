#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAG_TWO_PI (6.28318530717958647692f)
#define MAG_HALF_PI (1.57079632679489661923f)
#define MAG_NUM_STREAMS 5u
#define MAG_MAX_DELAY_SEC 2.4f

typedef enum mag_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} mag_param_idx_t;

typedef struct mag_stream {
    uint32_t idx;
    float base_hz;
    float target_hz;
    float surge_env;
    float bubble_env;
    float ph_low;
    float ph_mid;
    float ph_bub;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp1;
    float lp2;
} mag_stream_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    mag_stream_t streams[MAG_NUM_STREAMS];
    double surge_accum_sec;
    uint32_t surge_counter;
    float conv_lfo_phase;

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

static const synaps_dsp_param_info_t g_mag_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 40.0f, 360.0f, 82.41f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,  1.0f,   0.34f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,  1.0f,   0.52f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,  1.0f,   0.54f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,  1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, MAG_TWO_PI);
    if (ph < 0.0f) ph += MAG_TWO_PI;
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

static void trigger_magma_surge(synaps_dsp_instance_t* inst,
                                uint32_t s_idx,
                                float base_hz,
                                float timb_n) {
    static const float ratios[6] = { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f };
    mag_stream_t* s = &inst->streams[s_idx % MAG_NUM_STREAMS];
    uint32_t idx = (inst->surge_counter + s_idx * 2u) % 6u;

    s->target_hz = clampf(base_hz * ratios[idx] * (1.0f + rng_signed(inst) * 0.02f), 25.0f, 900.0f);
    s->surge_env = clampf(s->surge_env + (0.35f + 0.55f * rng_unit(inst)), 0.20f, 1.0f);
    s->bubble_env = clampf((0.25f + 0.75f * rng_unit(inst)) * (0.35f + 0.65f * timb_n), 0.0f, 1.0f);

    float slot = (MAG_NUM_STREAMS > 1u)
        ? ((float)s_idx / (float)(MAG_NUM_STREAMS - 1u))
        : 0.5f;
    s->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.88f + rng_signed(inst) * 0.10f, -0.94f, 0.94f);
}

static synaps_dsp_status_t mag_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->surge_accum_sec = 0.0;
    inst->surge_counter = 0u;
    inst->conv_lfo_phase = wrap_two_pi(rng_unit(inst) * MAG_TWO_PI);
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
    for (uint32_t i = 0u; i < MAG_NUM_STREAMS; ++i) {
        mag_stream_t* s = &inst->streams[i];
        memset(s, 0, sizeof(*s));
        s->idx = i;
        s->base_hz = clampf(base_hz * (0.6f + 0.25f * (float)i), 25.0f, 900.0f);
        s->target_hz = s->base_hz;
        s->ph_low = wrap_two_pi(rng_unit(inst) * MAG_TWO_PI);
        s->ph_mid = wrap_two_pi(rng_unit(inst) * MAG_TWO_PI);
        s->ph_bub = wrap_two_pi(rng_unit(inst) * MAG_TWO_PI);
        s->drift_phase = wrap_two_pi(rng_unit(inst) * MAG_TWO_PI);
        s->pan_l = 0.70710678f;
        s->pan_r = 0.70710678f;
        trigger_magma_surge(inst, i, base_hz, timb_n);
        s->surge_env *= (i < 2u) ? 0.85f : 0.40f;
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mag_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)MAG_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_mag_params[i].default_val;
    }
    mag_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void mag_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t mag_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return mag_reset_internal(instance, seed);
}

static synaps_dsp_status_t mag_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)MAG_MAX_DELAY_SEC) + 16u;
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
    return mag_reset_internal(instance, instance->seed);
}

static void mag_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t mag_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mag_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_mag_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mag_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_mag_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float mag_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t mag_process(synaps_dsp_instance_t* instance,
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
    float smooth_coeff = clampf(MAG_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(MAG_TWO_PI * 26.0f * inv_sr, 0.0003f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 40.0f, 360.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float surge_hz = 0.30f + 2.8f * rate_n;
        instance->surge_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)surge_hz;
        while (instance->surge_accum_sec >= period) {
            instance->surge_accum_sec -= period;
            instance->surge_counter += 1u;
            uint32_t s_idx = (uint32_t)floorf(rng_unit(instance) * (float)MAG_NUM_STREAMS) % MAG_NUM_STREAMS;
            trigger_magma_surge(instance, s_idx, base_hz, timb_n);
        }

        instance->conv_lfo_phase = wrap_two_pi(instance->conv_lfo_phase + MAG_TWO_PI * (0.05f + 0.42f * rate_n) * inv_sr);
        float conv_lfo = sinf(instance->conv_lfo_phase);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t s_idx = 0u; s_idx < MAG_NUM_STREAMS; ++s_idx) {
            mag_stream_t* s = &instance->streams[s_idx];

            s->surge_env *= expf(-(0.48f + 0.72f * (1.0f - 0.30f * space_n)) * inv_sr);
            s->bubble_env *= expf(-(7.5f + 11.0f * timb_n) * inv_sr);
            if (s->surge_env < 1e-6f) s->surge_env = 0.0f;
            if (s->bubble_env < 1e-6f) s->bubble_env = 0.0f;

            s->drift_phase = wrap_two_pi(s->drift_phase + MAG_TWO_PI * (0.07f + 0.30f * rate_n + 0.035f * (float)s_idx) * inv_sr);
            float glide = clampf(MAG_TWO_PI * (1.8f + 5.2f * rate_n) * inv_sr, 0.0002f, 0.035f);
            s->base_hz += glide * (s->target_hz - s->base_hz);

            float f_low = clampf(s->base_hz * (0.5f + 0.015f * sinf(s->drift_phase)), 22.0f, 900.0f);
            float f_mid = clampf(s->base_hz * (1.5f + 0.015f * conv_lfo + 0.18f * s->bubble_env), 35.0f, 1800.0f);
            float f_bub = clampf(f_mid * (2.2f + 1.4f * timb_n * s->bubble_env), 80.0f, 3600.0f);

            s->ph_low = wrap_two_pi(s->ph_low + MAG_TWO_PI * f_low * inv_sr);
            s->ph_mid = wrap_two_pi(s->ph_mid + MAG_TWO_PI * f_mid * inv_sr);
            s->ph_bub = wrap_two_pi(s->ph_bub + MAG_TWO_PI * f_bub * inv_sr);

            float s_low = sinf(s->ph_low);
            float s_mid = sinf(s->ph_mid + (0.35f + 1.25f * timb_n) * s_low);
            float s_bub = sinf(s->ph_bub) * s->bubble_env;

            float raw = s_low * (0.52f + 0.28f * s->surge_env)
                      + s_mid * (0.22f + 0.36f * timb_n) * (0.30f + 0.70f * s->surge_env)
                      + s_bub * (0.10f + 0.35f * timb_n);
            raw = soft_clip(raw, 1.05f);

            float cut_hz = clampf(160.0f + 2100.0f * timb_n * (0.35f + 0.65f * s->bubble_env) + 460.0f * s->surge_env, 90.0f, 4800.0f);
            float lp_a = clampf(MAG_TWO_PI * cut_hz * inv_sr, 0.003f, 0.60f);
            s->lp1 += lp_a * (raw - s->lp1);
            s->lp2 += lp_a * (s->lp1 - s->lp2);

            float amp = (0.16f + 0.36f * s->surge_env) * 0.40f;
            float sig = soft_clip(s->lp2 * amp, 0.95f);

            float p_pos = clampf(s->pan_pos + 0.14f * conv_lfo, -0.94f, 0.94f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * MAG_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * MAG_HALF_PI);
            s->pan_l += 0.004f * (tl - s->pan_l);
            s->pan_r += 0.004f * (tr - s->pan_r);

            sum_l += sig * s->pan_l;
            sum_r += sig * s->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.18f + 0.64f * space_n + 0.05f * conv_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.27f + 0.80f * space_n - 0.05f * conv_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.018f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.018f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.24f + 0.36f * space_n, 0.0f, 0.60f);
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

        float raw_l = mix_l - instance->hp_l;
        float raw_r = mix_r - instance->hp_r;

        float dc_r = expf(-MAG_TWO_PI * 20.0f * inv_sr);
        float dc_l = raw_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = raw_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = raw_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = raw_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.20f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_mag_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mag_create,
    mag_destroy,
    mag_reset,
    mag_set_sample_rate,
    mag_get_io_spec,
    mag_get_param_count,
    mag_get_param_info,
    mag_set_param,
    mag_get_param,
    mag_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mag_api;
}
