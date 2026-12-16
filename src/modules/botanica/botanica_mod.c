#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BOT_TWO_PI (6.28318530717958647692f)
#define BOT_HALF_PI (1.57079632679489661923f)
#define BOT_NUM_NODES 5u
#define BOT_MAX_DELAY_SEC 2.6f

typedef enum bot_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_PULSE_RATE = 1,
    PARAM_GROWTH = 2,
    PARAM_LEAF_RUSTLE = 3,
    PARAM_WOOD_CRACK = 4,
    PARAM_SPACE_3D = 5,
    PARAM_WARMTH = 6,
    PARAM_STEREO_W = 7,
    PARAM_LEVEL = 8,
    PARAM_COUNT = 9
} bot_param_idx_t;

typedef struct bot_node {
    uint32_t idx;
    float base_hz;
    float target_hz;
    float sap_env;
    float spore_env;
    float ph_root;
    float ph_stem;
    float ph_spore;
    float drift_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp1;
    float lp2;
} bot_node_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    bot_node_t nodes[BOT_NUM_NODES];
    double pulse_accum_sec;
    uint32_t pulse_counter;
    float canopy_lfo_phase;
    float fm_lfo_phase;
    float leaf_lp;
    float leaf_hp;
    float crack_phase;
    float crack_env;
    float crack_hz;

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

static const synaps_dsp_param_info_t g_bot_params[PARAM_COUNT] = {
    { 0u, "base_hz",     "Base Hz",      "Hz", "Pitch",   140.0f, 320.0f, 196.0f, 0.5f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "pulse_rate",  "Pulse Rate",   "",   "Rhythm",  0.05f,  1.0f,   0.48f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "growth",      "Growth",       "",   "Organic", 0.05f,  1.0f,   0.62f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "leaf_rustle", "Leaf Rustle",  "",   "Canopy",  0.0f,   1.0f,   0.36f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "wood_crack",  "Wood Crack",   "",   "Timber",  0.0f,   1.0f,   0.58f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 5u, "space_3d",    "Space 3D",     "",   "Space",   0.0f,   1.0f,   0.74f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 6u, "warmth",      "Warmth",       "",   "Tone",    0.1f,   1.0f,   0.66f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 7u, "stereo_w",    "Stereo Width", "",   "Space",   0.0f,   1.0f,   0.96f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 8u, "level",       "Level",        "",   "Output",  0.0f,   1.0f,   0.78f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, BOT_TWO_PI);
    if (ph < 0.0f) ph += BOT_TWO_PI;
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

static void excite_bot_node(synaps_dsp_instance_t* inst,
                            uint32_t n_idx,
                            float base_hz,
                            float timb_n) {
    static const float ratios[6] = { 0.5f, 1.0f, 1.25f, 1.5f, 2.0f, 2.5f };
    bot_node_t* n = &inst->nodes[n_idx % BOT_NUM_NODES];
    uint32_t idx = (inst->pulse_counter + n_idx * 2u) % 6u;

    n->target_hz = clampf(base_hz * ratios[idx] * (1.0f + rng_signed(inst) * 0.012f), 32.0f, 1400.0f);
    n->sap_env = clampf(n->sap_env + (0.35f + 0.55f * rng_unit(inst)), 0.20f, 1.0f);
    n->spore_env = clampf((0.20f + 0.80f * rng_unit(inst)) * (0.35f + 0.65f * timb_n), 0.0f, 1.0f);

    float slot = (BOT_NUM_NODES > 1u)
        ? ((float)n_idx / (float)(BOT_NUM_NODES - 1u))
        : 0.5f;
    n->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.88f + rng_signed(inst) * 0.10f, -0.94f, 0.94f);
}

static synaps_dsp_status_t bot_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->pulse_accum_sec = 0.0;
    inst->pulse_counter = 0u;
    inst->canopy_lfo_phase = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
    inst->fm_lfo_phase = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
    inst->leaf_lp = 0.0f;
    inst->leaf_hp = 0.0f;
    inst->crack_phase = 0.0f;
    inst->crack_env = 0.0f;
    inst->crack_hz = 220.0f;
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
    float timb_n = inst->smooth[PARAM_GROWTH];
    for (uint32_t i = 0u; i < BOT_NUM_NODES; ++i) {
        bot_node_t* n = &inst->nodes[i];
        memset(n, 0, sizeof(*n));
        n->idx = i;
        n->base_hz = clampf(base_hz * (0.5f + 0.5f * (float)i), 32.0f, 1400.0f);
        n->target_hz = n->base_hz;
        n->ph_root = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->ph_stem = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->ph_spore = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->drift_phase = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->pan_l = 0.70710678f;
        n->pan_r = 0.70710678f;
        excite_bot_node(inst, i, base_hz, timb_n);
        n->sap_env *= (i < 2u) ? 0.85f : 0.40f;
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bot_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BOT_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_bot_params[i].default_val;
    }
    bot_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bot_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bot_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bot_reset_internal(instance, seed);
}

static synaps_dsp_status_t bot_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BOT_MAX_DELAY_SEC) + 16u;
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
    return bot_reset_internal(instance, instance->seed);
}

static void bot_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t bot_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bot_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bot_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bot_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bot_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float bot_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t bot_process(synaps_dsp_instance_t* instance,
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
    float smooth_coeff = clampf(BOT_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(BOT_TWO_PI * 28.0f * inv_sr, 0.0003f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 55.0f, 620.0f);
        float rate_n = clampf(instance->smooth[PARAM_PULSE_RATE] + 0.35f * m1, 0.05f, 1.0f);
        float growth_n = clampf(instance->smooth[PARAM_GROWTH] + 0.35f * m2, 0.05f, 1.0f);
        float rustle_n = clampf(instance->smooth[PARAM_LEAF_RUSTLE] + 0.35f * m2, 0.0f, 1.0f);
        float crack_n = clampf(instance->smooth[PARAM_WOOD_CRACK] + 0.35f * m1, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE_3D] + 0.35f * m3, 0.0f, 1.0f);
        float warmth_n = clampf(instance->smooth[PARAM_WARMTH], 0.1f, 1.0f);
        float width_n = clampf(instance->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float pulse_hz = 0.28f + 3.4f * rate_n;
        instance->pulse_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)pulse_hz;
        while (instance->pulse_accum_sec >= period) {
            instance->pulse_accum_sec -= period;
            instance->pulse_counter += 1u;
            uint32_t n_idx = (uint32_t)floorf(rng_unit(instance) * (float)BOT_NUM_NODES) % BOT_NUM_NODES;
            excite_bot_node(instance, n_idx, base_hz, growth_n);
            if (crack_n > 0.02f && (instance->pulse_counter % 2u) == 0u) {
                static const float ratios[6] = { 1.0f, 1.25f, 1.5f, 1.875f, 2.0f, 2.5f };
                instance->crack_hz = clampf(base_hz * ratios[instance->pulse_counter % 6u], 55.0f, 2800.0f);
                instance->crack_env = clampf((0.12f + 0.26f * crack_n) * (0.6f + 0.4f * rng_unit(instance)), 0.0f, 0.42f);
            }
        }

        instance->canopy_lfo_phase = wrap_two_pi(instance->canopy_lfo_phase + BOT_TWO_PI * (0.08f + 0.85f * rate_n) * inv_sr);
        float canopy_lfo = sinf(instance->canopy_lfo_phase);

        instance->fm_lfo_phase = wrap_two_pi(instance->fm_lfo_phase + BOT_TWO_PI * (0.4f + 9.0f * growth_n) * inv_sr);
        float fm_mod = sinf(instance->fm_lfo_phase) * (0.05f + 0.35f * growth_n);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t n_idx = 0u; n_idx < BOT_NUM_NODES; ++n_idx) {
            bot_node_t* n = &instance->nodes[n_idx];

            n->sap_env *= expf(-(0.35f + 0.55f * (1.0f - 0.30f * space_n)) * inv_sr);
            n->spore_env *= expf(-(6.5f + 10.0f * growth_n) * inv_sr);
            if (n->sap_env < 1e-6f) n->sap_env = 0.0f;
            if (n->spore_env < 1e-6f) n->spore_env = 0.0f;

            n->drift_phase = wrap_two_pi(n->drift_phase + BOT_TWO_PI * (0.08f + 0.35f * rate_n + 0.04f * (float)n_idx) * inv_sr);
            float glide = clampf(BOT_TWO_PI * (2.0f + 5.0f * rate_n) * inv_sr, 0.0002f, 0.03f);
            n->base_hz += glide * (n->target_hz - n->base_hz);

            float f_root = clampf(n->base_hz * (0.5f + 0.015f * sinf(n->drift_phase) + 0.05f * fm_mod), 35.0f, 900.0f);
            float f_stem = clampf(n->base_hz * (1.498f + 0.02f * canopy_lfo + 0.14f * n->spore_env + 0.08f * fm_mod), 55.0f, 1800.0f);
            float f_spore = clampf(f_stem * (1.5f + 0.6f * growth_n), 90.0f, 3600.0f);

            n->ph_root = wrap_two_pi(n->ph_root + BOT_TWO_PI * f_root * inv_sr);
            n->ph_stem = wrap_two_pi(n->ph_stem + BOT_TWO_PI * f_stem * inv_sr);
            n->ph_spore = wrap_two_pi(n->ph_spore + BOT_TWO_PI * f_spore * inv_sr);

            float tri_root = 1.0f - fabsf((n->ph_root / BOT_TWO_PI) * 4.0f - 2.0f);
            float s_stem = sinf(n->ph_stem + (0.25f + 0.90f * growth_n + fm_mod) * tri_root);
            float s_spore = sinf(n->ph_spore);

            float raw = tri_root * (0.45f + 0.30f * n->sap_env)
                      + s_stem * (0.30f + 0.35f * growth_n) * (0.35f + 0.65f * n->sap_env)
                      + s_spore * (0.10f + 0.30f * growth_n) * n->spore_env;

            float cut_hz = clampf(220.0f + 2400.0f * growth_n * (0.35f + 0.65f * n->spore_env) + 520.0f * n->sap_env + 450.0f * (1.0f - warmth_n), 140.0f, 5600.0f);
            float lp_a = clampf(BOT_TWO_PI * cut_hz * inv_sr, 0.003f, 0.68f);
            float res = 0.12f + 0.48f * growth_n * (1.0f - 0.5f * warmth_n);
            n->lp1 += lp_a * ((raw + res * (n->lp1 - n->lp2)) - n->lp1);
            n->lp2 += lp_a * (n->lp1 - n->lp2);

            float amp = (0.18f + 0.36f * n->sap_env) * (0.32f + 0.24f * warmth_n);
            float sig = soft_clip(n->lp2 * amp, 0.95f);

            float p_pos = clampf(n->pan_pos + 0.22f * canopy_lfo * width_n, -0.95f, 0.95f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * BOT_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * BOT_HALF_PI);
            n->pan_l += 0.004f * (tl - n->pan_l);
            n->pan_r += 0.004f * (tr - n->pan_r);

            sum_l += sig * n->pan_l;
            sum_r += sig * n->pan_r;
        }

        float n_raw = rng_unit(instance) * 2.0f - 1.0f;
        float bp_hz = clampf(350.0f + 3200.0f * (0.35f + 0.65f * rustle_n) * (0.5f + 0.5f * canopy_lfo), 220.0f, 4500.0f);
        float lp_n_a = clampf(BOT_TWO_PI * bp_hz * inv_sr, 0.004f, 0.65f);
        float hp_n_a = clampf(BOT_TWO_PI * (bp_hz * 0.45f) * inv_sr, 0.002f, 0.35f);
        instance->leaf_lp += lp_n_a * (n_raw - instance->leaf_lp);
        instance->leaf_hp += hp_n_a * (instance->leaf_lp - instance->leaf_hp);
        float bp_leaf = (instance->leaf_lp - instance->leaf_hp) * (0.04f + 0.36f * rustle_n);

        instance->crack_env *= expf(-11.0f * inv_sr);
        if (instance->crack_env < 1e-6f) instance->crack_env = 0.0f;
        instance->crack_phase = wrap_two_pi(instance->crack_phase + BOT_TWO_PI * instance->crack_hz * inv_sr);
        float crack_sig = sinf(instance->crack_phase) * instance->crack_env;

        sum_l += bp_leaf * (0.85f + 0.25f * canopy_lfo * width_n) + crack_sig * 0.65f;
        sum_r += bp_leaf * (0.85f - 0.25f * canopy_lfo * width_n) + crack_sig * 0.55f;

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.13f + 0.55f * space_n + 0.04f * canopy_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.19f + 0.72f * space_n - 0.04f * canopy_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        float dly_lp_a = clampf(BOT_TWO_PI * (1400.0f + 2200.0f * warmth_n) * inv_sr, 0.005f, 0.65f);
        instance->dly_lp_l += dly_lp_a * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += dly_lp_a * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.20f + 0.36f * space_n, 0.0f, 0.58f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.12f + 0.44f * space_n, 0.0f, 0.58f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.25f + 1.35f * width_n);
        mix_l = mid + side;
        mix_r = mid - side;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-BOT_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.15f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bot_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bot_create,
    bot_destroy,
    bot_reset,
    bot_set_sample_rate,
    bot_get_io_spec,
    bot_get_param_count,
    bot_get_param_info,
    bot_set_param,
    bot_get_param,
    bot_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bot_api;
}
