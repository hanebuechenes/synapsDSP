#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MYC_TWO_PI (6.28318530717958647692f)
#define MYC_HALF_PI (1.57079632679489661923f)
#define MYC_NUM_FILAMENTS 6u
#define MYC_MAX_DELAY_SEC 2.2f

typedef enum myc_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} myc_param_idx_t;

typedef struct myc_filament {
    uint32_t idx;
    float base_hz;
    float target_hz;
    float pulse_env;
    float growth_env;
    float phase_a;
    float phase_b;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp1;
    float lp2;
} myc_filament_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    myc_filament_t filaments[MYC_NUM_FILAMENTS];
    double spore_accum_sec;
    uint32_t spore_counter;
    float network_lfo_phase;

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

static const synaps_dsp_param_info_t g_myc_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 55.0f, 880.0f, 146.83f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,   1.0f,   0.38f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,   1.0f,   0.48f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,   1.0f,   0.52f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,   1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, MYC_TWO_PI);
    if (ph < 0.0f) ph += MYC_TWO_PI;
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
    return sign * (knee + span * (over / (over + span * 1.10f)));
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

static void trigger_filament_pulse(synaps_dsp_instance_t* inst,
                                   uint32_t f_idx,
                                   float base_hz,
                                   float timb_n) {
    static const float ratios[7] = { 1.0f, 1.125f, 1.25f, 1.5f, 1.6667f, 2.0f, 2.5f };
    myc_filament_t* f = &inst->filaments[f_idx % MYC_NUM_FILAMENTS];
    uint32_t r_idx = (inst->spore_counter + f_idx * 3u) % 7u;

    f->target_hz = clampf(base_hz * ratios[r_idx] * (1.0f + rng_signed(inst) * 0.025f), 45.0f, 2400.0f);
    f->pulse_env = clampf(f->pulse_env + (0.35f + 0.50f * rng_unit(inst)) * (0.5f + 0.5f * timb_n), 0.1f, 1.0f);
    f->growth_env = clampf(f->growth_env + 0.25f + 0.35f * rng_unit(inst), 0.2f, 1.0f);

    float slot = (MYC_NUM_FILAMENTS > 1u)
        ? ((float)f_idx / (float)(MYC_NUM_FILAMENTS - 1u))
        : 0.5f;
    f->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.90f + rng_signed(inst) * 0.10f, -0.95f, 0.95f);
}

static synaps_dsp_status_t myc_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->spore_accum_sec = 0.0;
    inst->spore_counter = 0u;
    inst->network_lfo_phase = wrap_two_pi(rng_unit(inst) * MYC_TWO_PI);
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
    for (uint32_t i = 0u; i < MYC_NUM_FILAMENTS; ++i) {
        myc_filament_t* f = &inst->filaments[i];
        memset(f, 0, sizeof(*f));
        f->idx = i;
        f->base_hz = clampf(base_hz * (0.75f + 0.15f * (float)i), 45.0f, 2400.0f);
        f->target_hz = f->base_hz;
        f->phase_a = wrap_two_pi(rng_unit(inst) * MYC_TWO_PI);
        f->phase_b = wrap_two_pi(rng_unit(inst) * MYC_TWO_PI);
        f->drift_phase = wrap_two_pi(rng_unit(inst) * MYC_TWO_PI);
        f->pan_l = 0.70710678f;
        f->pan_r = 0.70710678f;
        trigger_filament_pulse(inst, i, base_hz, timb_n);
        f->pulse_env *= (i < 2u) ? 0.75f : 0.35f;
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t myc_create(double sample_rate,
                                     uint32_t max_block_frames,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)MYC_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_myc_params[i].default_val;
    }
    myc_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void myc_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t myc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return myc_reset_internal(instance, seed);
}

static synaps_dsp_status_t myc_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)MYC_MAX_DELAY_SEC) + 16u;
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
    return myc_reset_internal(instance, instance->seed);
}

static void myc_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t myc_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t myc_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_myc_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t myc_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_myc_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float myc_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t myc_process(synaps_dsp_instance_t* instance,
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
    float smooth_coeff = clampf(MYC_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(MYC_TWO_PI * 32.0f * inv_sr, 0.0005f, 0.04f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 55.0f, 880.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float pulse_hz = 0.45f + 4.2f * rate_n;
        instance->spore_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)pulse_hz;
        while (instance->spore_accum_sec >= period) {
            instance->spore_accum_sec -= period;
            instance->spore_counter += 1u;
            uint32_t f_idx = (uint32_t)floorf(rng_unit(instance) * (float)MYC_NUM_FILAMENTS) % MYC_NUM_FILAMENTS;
            trigger_filament_pulse(instance, f_idx, base_hz, timb_n);
        }

        instance->network_lfo_phase = wrap_two_pi(instance->network_lfo_phase + MYC_TWO_PI * (0.06f + 0.65f * rate_n) * inv_sr);
        float net_lfo = sinf(instance->network_lfo_phase);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t f_idx = 0u; f_idx < MYC_NUM_FILAMENTS; ++f_idx) {
            myc_filament_t* f = &instance->filaments[f_idx];

            float p_decay = 2.6f + 5.0f * (1.0f - 0.35f * timb_n);
            float g_decay = 0.45f + 0.75f * (1.0f - 0.30f * rate_n);
            f->pulse_env *= expf(-p_decay * inv_sr);
            f->growth_env *= expf(-g_decay * inv_sr);
            if (f->pulse_env < 1e-6f) f->pulse_env = 0.0f;
            if (f->growth_env < 1e-6f) f->growth_env = 0.0f;

            f->drift_phase = wrap_two_pi(f->drift_phase + MYC_TWO_PI * (0.09f + 0.25f * rate_n + 0.04f * (float)f_idx) * inv_sr);
            float drift = sinf(f->drift_phase);

            float glide = clampf(MYC_TWO_PI * (1.8f + 5.5f * rate_n) * inv_sr, 0.0002f, 0.04f);
            f->base_hz += glide * (f->target_hz - f->base_hz);

            float freq_a = clampf(f->base_hz * (1.0f + 0.012f * drift), 35.0f, 3200.0f);
            float freq_b = clampf(freq_a * (1.5f + 0.5f * timb_n + 0.02f * net_lfo), 45.0f, 4800.0f);

            f->phase_a = wrap_two_pi(f->phase_a + MYC_TWO_PI * freq_a * inv_sr);
            f->phase_b = wrap_two_pi(f->phase_b + MYC_TWO_PI * freq_b * inv_sr);

            float s_a = sinf(f->phase_a);
            float s_b = sinf(f->phase_b + 0.45f * f->pulse_env * (0.4f + 0.8f * timb_n));
            float raw = s_a * (0.55f + 0.30f * f->growth_env) + s_b * (0.15f + 0.35f * timb_n) * (0.25f + 0.75f * f->pulse_env);
            raw = soft_clip(raw, 1.0f);

            float cut_hz = clampf(240.0f + 2800.0f * timb_n * (0.35f + 0.65f * f->pulse_env) + 650.0f * f->growth_env, 120.0f, 7500.0f);
            float lp_a = clampf(MYC_TWO_PI * cut_hz * inv_sr, 0.004f, 0.65f);
            f->lp1 += lp_a * (raw - f->lp1);
            f->lp2 += lp_a * (f->lp1 - f->lp2);

            float amp = (0.14f + 0.34f * f->pulse_env + 0.14f * f->growth_env) * 0.42f;
            float sig = f->lp2 * amp;

            float p_pos = clampf(f->pan_pos + 0.16f * net_lfo, -0.95f, 0.95f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * MYC_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * MYC_HALF_PI);
            f->pan_l += 0.004f * (tl - f->pan_l);
            f->pan_r += 0.004f * (tr - f->pan_r);

            sum_l += sig * f->pan_l;
            sum_r += sig * f->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.18f + 0.58f * space_n + 0.05f * net_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.27f + 0.74f * space_n - 0.05f * net_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.022f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.022f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.24f + 0.36f * space_n, 0.0f, 0.60f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.12f + 0.48f * space_n, 0.0f, 0.60f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float dc_r = expf(-MYC_TWO_PI * 20.0f * inv_sr);
        float dc_l = mix_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = mix_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = mix_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = mix_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.20f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_myc_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    myc_create,
    myc_destroy,
    myc_reset,
    myc_set_sample_rate,
    myc_get_io_spec,
    myc_get_param_count,
    myc_get_param_info,
    myc_set_param,
    myc_get_param,
    myc_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_myc_api;
}
