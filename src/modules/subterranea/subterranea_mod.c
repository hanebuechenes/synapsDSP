#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SUB_TWO_PI (6.28318530717958647692f)
#define SUB_HALF_PI (1.57079632679489661923f)
#define SUB_NUM_CELLS 5u
#define SUB_MAX_DELAY_SEC 2.6f

typedef enum sub_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} sub_param_idx_t;

typedef struct sub_cell {
    uint32_t idx;
    float base_hz;
    float target_hz;
    float rumble_env;
    float drop_env;
    float ph_sub;
    float ph_body;
    float ph_over;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp1;
    float lp2;
} sub_cell_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    sub_cell_t cells[SUB_NUM_CELLS];
    double tremor_accum_sec;
    uint32_t tremor_counter;
    float cavern_lfo_phase;
    float fm_lfo_phase;
    float noise_lp;
    float noise_hp;
    float pulse_phase;
    float pulse_env;
    float pulse_hz;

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

static const synaps_dsp_param_info_t g_sub_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 36.0f, 320.0f, 73.42f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,  1.0f,   0.28f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,  1.0f,   0.45f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,  1.0f,   0.58f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,  1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, SUB_TWO_PI);
    if (ph < 0.0f) ph += SUB_TWO_PI;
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

static void trigger_cavern_tremor(synaps_dsp_instance_t* inst,
                                   uint32_t c_idx,
                                   float base_hz,
                                   float timb_n) {
    static const float ratios[6] = { 0.5f, 0.75f, 1.0f, 1.125f, 1.5f, 2.0f };
    sub_cell_t* c = &inst->cells[c_idx % SUB_NUM_CELLS];
    uint32_t idx = (inst->tremor_counter + c_idx * 2u) % 6u;

    c->target_hz = clampf(base_hz * ratios[idx] * (1.0f + rng_signed(inst) * 0.02f), 28.0f, 950.0f);
    c->rumble_env = clampf(c->rumble_env + (0.35f + 0.55f * rng_unit(inst)), 0.20f, 1.0f);
    c->drop_env = clampf((0.25f + 0.75f * rng_unit(inst)) * (0.4f + 0.6f * timb_n), 0.0f, 1.0f);

    float slot = (SUB_NUM_CELLS > 1u)
        ? ((float)c_idx / (float)(SUB_NUM_CELLS - 1u))
        : 0.5f;
    c->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.85f + rng_signed(inst) * 0.10f, -0.92f, 0.92f);
}

static synaps_dsp_status_t sub_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->tremor_accum_sec = 0.0;
    inst->tremor_counter = 0u;
    inst->cavern_lfo_phase = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
    inst->fm_lfo_phase = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
    inst->noise_lp = 0.0f;
    inst->noise_hp = 0.0f;
    inst->pulse_phase = 0.0f;
    inst->pulse_env = 0.0f;
    inst->pulse_hz = 110.0f;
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
    for (uint32_t i = 0u; i < SUB_NUM_CELLS; ++i) {
        sub_cell_t* c = &inst->cells[i];
        memset(c, 0, sizeof(*c));
        c->idx = i;
        c->base_hz = clampf(base_hz * (0.5f + 0.25f * (float)i), 28.0f, 950.0f);
        c->target_hz = c->base_hz;
        c->ph_sub = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
        c->ph_body = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
        c->ph_over = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
        c->drift_phase = wrap_two_pi(rng_unit(inst) * SUB_TWO_PI);
        c->pan_l = 0.70710678f;
        c->pan_r = 0.70710678f;
        trigger_cavern_tremor(inst, i, base_hz, timb_n);
        c->rumble_env *= (i < 2u) ? 0.85f : 0.40f;
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sub_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)SUB_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_sub_params[i].default_val;
    }
    sub_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void sub_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t sub_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return sub_reset_internal(instance, seed);
}

static synaps_dsp_status_t sub_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)SUB_MAX_DELAY_SEC) + 16u;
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
    return sub_reset_internal(instance, instance->seed);
}

static void sub_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t sub_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sub_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_sub_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sub_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_sub_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float sub_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t sub_process(synaps_dsp_instance_t* instance,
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
    float smooth_coeff = clampf(SUB_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(SUB_TWO_PI * 24.0f * inv_sr, 0.0003f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        instance->cavern_lfo_phase = wrap_two_pi(instance->cavern_lfo_phase + SUB_TWO_PI * (0.08f + 0.65f * instance->smooth[PARAM_RATE]) * inv_sr);
        float cav_lfo = sinf(instance->cavern_lfo_phase);
        float slow_mod = 0.5f + 0.5f * sinf(instance->cavern_lfo_phase * 0.5f + 0.7f);

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f + cav_lfo * 0.16f * instance->smooth[PARAM_RATE]), 36.0f, 320.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1 + 0.12f * cav_lfo, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2 + 0.16f * slow_mod, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3 + 0.10f * cav_lfo, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float tremor_hz = 0.45f + 3.2f * rate_n;
        instance->tremor_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)tremor_hz;
        while (instance->tremor_accum_sec >= period) {
            instance->tremor_accum_sec -= period;
            instance->tremor_counter += 1u;
            uint32_t c_idx = (uint32_t)floorf(rng_unit(instance) * (float)SUB_NUM_CELLS) % SUB_NUM_CELLS;
            trigger_cavern_tremor(instance, c_idx, base_hz, timb_n);
            if ((instance->tremor_counter % 3u) == 0u) {
                static const float p_ratios[5] = { 0.5f, 1.0f, 1.498f, 2.0f, 2.5f };
                instance->pulse_hz = clampf(base_hz * p_ratios[instance->tremor_counter % 5u], 55.0f, 2200.0f);
                instance->pulse_env = clampf(0.14f + 0.22f * timb_n, 0.05f, 0.36f);
            }
        }

        instance->fm_lfo_phase = wrap_two_pi(instance->fm_lfo_phase + SUB_TWO_PI * (0.4f + 10.5f * rate_n) * inv_sr);
        float fm_sig = sinf(instance->fm_lfo_phase) * (0.04f + 0.35f * timb_n);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t c_idx = 0u; c_idx < SUB_NUM_CELLS; ++c_idx) {
            sub_cell_t* c = &instance->cells[c_idx];

            c->rumble_env *= expf(-(0.42f + 0.65f * (1.0f - 0.30f * space_n)) * inv_sr);
            c->drop_env *= expf(-(6.0f + 9.0f * timb_n) * inv_sr);
            if (c->rumble_env < 1e-6f) c->rumble_env = 0.0f;
            if (c->drop_env < 1e-6f) c->drop_env = 0.0f;

            c->drift_phase = wrap_two_pi(c->drift_phase + SUB_TWO_PI * (0.05f + 0.22f * rate_n + 0.03f * (float)c_idx) * inv_sr);
            float glide = clampf(SUB_TWO_PI * (1.5f + 4.5f * rate_n) * inv_sr, 0.0002f, 0.03f);
            c->base_hz += glide * (c->target_hz - c->base_hz);

            float f_sub = clampf(c->base_hz * (0.5f + 0.015f * sinf(c->drift_phase)), 20.0f, 800.0f);
            float f_body = clampf(c->base_hz * (1.0f + 0.01f * cav_lfo + 0.12f * c->drop_env), 28.0f, 1400.0f);
            float f_over = clampf(f_body * (2.0f + 0.5f * timb_n), 55.0f, 2800.0f);

            c->ph_sub = wrap_two_pi(c->ph_sub + SUB_TWO_PI * f_sub * inv_sr);
            c->ph_body = wrap_two_pi(c->ph_body + SUB_TWO_PI * f_body * inv_sr);
            c->ph_over = wrap_two_pi(c->ph_over + SUB_TWO_PI * f_over * inv_sr);

            float saw_sub = (c->ph_sub / SUB_TWO_PI) * 2.0f - 1.0f;
            float saw_body = (c->ph_body / SUB_TWO_PI) * 2.0f - 1.0f;
            float s_body = sinf(c->ph_body + (0.35f + 1.25f * timb_n + fm_sig) * saw_sub);
            float s_over = sinf(c->ph_over + fm_sig * 0.6f);

            float raw = (0.55f * saw_sub + 0.45f * sinf(c->ph_sub)) * (0.48f + 0.36f * c->rumble_env)
                      + (0.50f * saw_body + 0.50f * s_body) * (0.28f + 0.42f * timb_n) * (0.35f + 0.65f * c->rumble_env)
                      + s_over * (0.10f + 0.32f * timb_n) * (0.20f + 0.80f * c->drop_env);

            float cut_hz = clampf(180.0f + 2400.0f * timb_n * (0.45f + 0.75f * c->drop_env) + 520.0f * c->rumble_env, 120.0f, 5200.0f);
            float lp_a = clampf(SUB_TWO_PI * cut_hz * inv_sr, 0.004f, 0.72f);
            float res_boost = 0.15f + 0.55f * timb_n * c->drop_env;
            c->lp1 += lp_a * ((raw + res_boost * (c->lp1 - c->lp2)) - c->lp1);
            c->lp2 += lp_a * (c->lp1 - c->lp2);

            float amp = (0.22f + 0.44f * c->rumble_env) * 0.52f;
            float sig = soft_clip(c->lp2 * amp, 0.98f);

            float p_pos = clampf(c->pan_pos + 0.24f * cav_lfo, -0.92f, 0.92f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * SUB_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * SUB_HALF_PI);
            c->pan_l += 0.004f * (tl - c->pan_l);
            c->pan_r += 0.004f * (tr - c->pan_r);

            sum_l += sig * c->pan_l;
            sum_r += sig * c->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.20f + 0.70f * space_n + 0.05f * cav_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.29f + 0.88f * space_n - 0.05f * cav_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        /* Kontinuierliches Bandpass-Rauschen + Transient-Puls wie in subterranea.js */
        float w_noise = rng_signed(instance);
        float bp_hz = clampf(450.0f + 3200.0f * (0.35f + 0.65f * timb_n) * (0.5f + 0.5f * cav_lfo), 250.0f, 4500.0f);
        float lp_n_a = clampf(SUB_TWO_PI * bp_hz * inv_sr, 0.005f, 0.65f);
        float hp_n_a = clampf(SUB_TWO_PI * (bp_hz * 0.45f) * inv_sr, 0.002f, 0.35f);
        instance->noise_lp += lp_n_a * (w_noise - instance->noise_lp);
        instance->noise_hp += hp_n_a * (instance->noise_lp - instance->noise_hp);
        float bp_noise = (instance->noise_lp - instance->noise_hp) * (0.06f + 0.24f * timb_n);

        instance->pulse_env *= expf(-3.2f * inv_sr);
        if (instance->pulse_env < 1e-6f) instance->pulse_env = 0.0f;
        instance->pulse_phase = wrap_two_pi(instance->pulse_phase + SUB_TWO_PI * instance->pulse_hz * inv_sr);
        float tri_pulse = (1.0f - fabsf((instance->pulse_phase / SUB_TWO_PI) * 4.0f - 2.0f)) * instance->pulse_env;

        sum_l += bp_noise * (0.85f + 0.25f * cav_lfo) + tri_pulse * 0.55f;
        sum_r += bp_noise * (0.85f - 0.25f * cav_lfo) + tri_pulse * 0.45f;

        float dly_lp_a = clampf(SUB_TWO_PI * 2600.0f * inv_sr, 0.01f, 0.6f);
        instance->dly_lp_l += dly_lp_a * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += dly_lp_a * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.22f + 0.32f * space_n, 0.0f, 0.54f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.14f + 0.44f * space_n, 0.0f, 0.58f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-SUB_TWO_PI * 20.0f * inv_sr);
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

static const synaps_dsp_api_t g_sub_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sub_create,
    sub_destroy,
    sub_reset,
    sub_set_sample_rate,
    sub_get_io_spec,
    sub_get_param_count,
    sub_get_param_info,
    sub_set_param,
    sub_get_param,
    sub_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_sub_api;
}
