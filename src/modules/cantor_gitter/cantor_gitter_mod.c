#include "synaps_dsp.h"

static const synaps_dsp_param_info_t g_params[] __attribute__((unused)) = {
    { 0u, "pitch_hz", "Pitch Hz", "Hz", "Osc", 32.0f, 4000.0f, 220.0f, 1.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 1u, "cutoff_hz", "Cutoff Hz", "Hz", "Filter", 80.0f, 12000.0f, 1800.0f, 10.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 2u, "reso", "Resonance", "", "Filter", 0.0f, 0.9f, 0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "mod", "Mod Depth", "", "Mod", 0.0f, 1.0f, 0.4f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "decay_ms", "Decay ms", "ms", "Env", 15.0f, 2500.0f, 320.0f, 5.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level", "Level", "", "Output", 0.0f, 1.0f, 0.8f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};


#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CG_TWO_PI (6.28318530717958647692f)
#define CG_LEVELS 5u
#define CG_NUM_RATIOS 9u
#define CG_MAX_DELAY_SEC 2.5f

typedef enum cg_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} cg_param_idx_t;

typedef struct cg_level_node {
    float phase;
    float env_phase;
    float cur_hz;
    float target_hz;
    float lp;
    uint32_t ratio_idx;
} cg_level_node_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    cg_level_node_t levels[CG_LEVELS];
    float drift_a;
    float drift_b;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float echo_lp_l;
    float echo_lp_r;
    float hp_l;
    float hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} synaps_dsp_instance_t;

static const float g_cantor_ratios[CG_NUM_RATIOS] = {
    0.500000f,
    0.666667f,
    0.750000f,
    0.888889f,
    1.000000f,
    1.125000f,
    1.333333f,
    1.500000f,
    2.000000f
};

static const float g_level_rate_mul[CG_LEVELS] = {
    0.61803399f,
    0.78615138f,
    1.00000000f,
    1.27201965f,
    1.61803399f
};

static const synaps_dsp_param_info_t g_cg_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core",   36.0f, 240.0f, 65.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "motion", 0.0f,  1.0f,   0.40f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "timbre", 0.0f,  1.0f,   0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "space",  0.0f,  1.0f,   0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",    0.0f,  1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, CG_TWO_PI);
    if (ph < 0.0f) ph += CG_TWO_PI;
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

static uint32_t pick_ratio_index(synaps_dsp_instance_t* inst, uint32_t lvl, float drift_mix) {
    int center = (int)lroundf((float)lvl * 1.6f + drift_mix * 2.0f);
    int spread = 1 + (int)lroundf(drift_mix * 2.5f);
    int delta = (int)lroundf((rng_unit(inst) * 2.0f - 1.0f) * (float)spread);
    int idx = center + delta;
    if (idx < 0) idx = 0;
    if (idx >= (int)CG_NUM_RATIOS) idx = (int)CG_NUM_RATIOS - 1;
    return (uint32_t)idx;
}

static synaps_dsp_status_t cg_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->drift_a = wrap_two_pi(rng_unit(inst) * CG_TWO_PI);
    inst->drift_b = wrap_two_pi(rng_unit(inst) * CG_TWO_PI);
    inst->dly_idx = 0u;
    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    float base_hz = inst->smooth[PARAM_BASE_HZ];
    for (uint32_t l = 0u; l < CG_LEVELS; ++l) {
        uint32_t r_idx = (l * 2u < CG_NUM_RATIOS) ? (l * 2u) : (CG_NUM_RATIOS - 1u);
        inst->levels[l].phase = wrap_two_pi(rng_unit(inst) * CG_TWO_PI);
        inst->levels[l].env_phase = wrap_two_pi(rng_unit(inst) * CG_TWO_PI);
        inst->levels[l].ratio_idx = r_idx;
        inst->levels[l].cur_hz = base_hz * 1.5f * g_cantor_ratios[r_idx];
        inst->levels[l].target_hz = inst->levels[l].cur_hz;
        inst->levels[l].lp = 0.0f;
    }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cg_create(double sample_rate,
                                   uint32_t max_block_frames,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)CG_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l); free(inst->dly_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_cg_params[i].default_val;
    }
    cg_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void cg_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t cg_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return cg_reset_internal(instance, seed);
}

static synaps_dsp_status_t cg_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)CG_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl); free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->dly_l); free(instance->dly_r);
    instance->dly_l = nl; instance->dly_r = nr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return cg_reset_internal(instance, instance->seed);
}

static void cg_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t cg_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t cg_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_cg_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cg_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_cg_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float cg_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t cg_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                cg_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                cg_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                cg_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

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
    float smooth_coeff = clampf(CG_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(CG_TWO_PI * 32.0f * inv_sr, 0.0004f, 0.04f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.45f), 36.0f, 240.0f);
        float rate_norm = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timbre_norm = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_norm = clampf(instance->smooth[PARAM_SPACE] + 0.30f * m3, 0.0f, 1.0f);
        float level_norm = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float drift_mix = clampf(0.25f + 0.65f * timbre_norm, 0.0f, 1.0f);
        float gap_carve = clampf(0.30f + 0.65f * rate_norm, 0.0f, 1.0f);
        float grid_hz = 0.65f + 4.2f * rate_norm;

        instance->drift_a = wrap_two_pi(instance->drift_a + CG_TWO_PI * (0.015f + 0.025f * drift_mix) * inv_sr);
        instance->drift_b = wrap_two_pi(instance->drift_b + CG_TWO_PI * (0.008f + 0.015f * drift_mix) * inv_sr);
        float slow_a = sinf(instance->drift_a);
        float slow_b = sinf(instance->drift_b);

        float pitch_drift = powf(2.0f, (0.015f * slow_a + 0.010f * slow_b) * drift_mix);
        float rate_drift = clampf(1.0f + 0.06f * slow_b * drift_mix, 0.80f, 1.25f);
        float gap_floor = clampf((1.0f - gap_carve) * 0.32f, 0.0f, 0.32f);

        float cut_hz = clampf((360.0f + powf(timbre_norm, 1.25f) * 3600.0f) * (0.95f + 0.05f * slow_a), 180.0f, 5200.0f);
        float lp_a = clampf(CG_TWO_PI * cut_hz * inv_sr, 0.004f, 0.65f);
        float hz_slew = clampf(CG_TWO_PI * (8.0f + 14.0f * timbre_norm) * inv_sr, 0.0005f, 0.04f);

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t l = 0u; l < CG_LEVELS; ++l) {
            cg_level_node_t* node = &instance->levels[l];
            float lvl_rate = grid_hz * (0.32f + 0.24f * (float)l) * g_level_rate_mul[l] * rate_drift;
            float prev_env = node->env_phase;
            node->env_phase = wrap_two_pi(node->env_phase + CG_TWO_PI * lvl_rate * inv_sr);

            if (node->env_phase < prev_env) {
                if (rng_unit(instance) < (0.18f + 0.32f * drift_mix)) {
                    node->ratio_idx = pick_ratio_index(instance, l, drift_mix);
                }
            }

            float ratio = g_cantor_ratios[node->ratio_idx];
            node->target_hz = clampf(base_hz * 1.5f * ratio * pitch_drift, 45.0f, 3200.0f);
            node->cur_hz += (node->target_hz - node->cur_hz) * hz_slew;

            float tri_env = 1.0f - fabsf((node->env_phase / (float)M_PI) - 1.0f);
            float carved = (tri_env > (0.35f + 0.40f * gap_carve))
                         ? clampf((tri_env - (0.35f + 0.40f * gap_carve)) / (0.65f - 0.35f * gap_carve + 1e-4f), 0.0f, 1.0f)
                         : gap_floor;

            node->phase = wrap_two_pi(node->phase + CG_TWO_PI * node->cur_hz * inv_sr);
            float fm_amt = timbre_norm * (0.12f + 0.06f * (float)l);
            float s1 = sinf(node->phase + fm_amt * sinf(node->phase * 2.0f));
            float s2 = sinf(node->phase * 3.0f) * (0.12f + 0.28f * timbre_norm);
            float raw = soft_clip((s1 + s2) * carved * 0.22f, 0.70f);

            node->lp += lp_a * (raw - node->lp);
            float pan = (((float)l / (float)(CG_LEVELS - 1u)) * 2.0f - 1.0f) * (0.35f + 0.60f * space_norm);
            dry_l += node->lp * 0.5f * (1.0f - pan);
            dry_r += node->lp * 0.5f * (1.0f + pan);
        }

        float space_span = 0.20f + 1.00f * space_norm;
        uint32_t tap_early_l = (uint32_t)clampf((float)sr * (0.10f + 0.28f * space_span), 64.0f, (float)(cap - 16u));
        uint32_t tap_early_r = (uint32_t)clampf((float)sr * (0.18f + 0.34f * space_span), 64.0f, (float)(cap - 16u));
        uint32_t tap_tail_l  = (uint32_t)clampf((float)sr * (0.36f + 0.68f * space_span), 96.0f, (float)(cap - 16u));
        uint32_t tap_tail_r  = (uint32_t)clampf((float)sr * (0.48f + 0.82f * space_span), 96.0f, (float)(cap - 16u));

        float echo_l = 0.55f * instance->dly_l[(instance->dly_idx + cap - tap_early_l) % cap]
                     + 0.45f * instance->dly_l[(instance->dly_idx + cap - tap_tail_l) % cap];
        float echo_r = 0.55f * instance->dly_r[(instance->dly_idx + cap - tap_early_r) % cap]
                     + 0.45f * instance->dly_r[(instance->dly_idx + cap - tap_tail_r) % cap];

        instance->echo_lp_l += 0.016f * (echo_l - instance->echo_lp_l);
        instance->echo_lp_r += 0.016f * (echo_r - instance->echo_lp_r);

        float fb = clampf((0.10f + 0.44f * space_norm), 0.05f, 0.58f);
        instance->dly_l[instance->dly_idx] = soft_clip(dry_l + instance->echo_lp_r * fb, 1.15f);
        instance->dly_r[instance->dly_idx] = soft_clip(dry_r + instance->echo_lp_l * fb, 1.15f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.08f + 0.48f * space_norm, 0.04f, 0.58f);
        float mix_l = dry_l * (1.0f - 0.14f * wet) + instance->echo_lp_l * wet;
        float mix_r = dry_r * (1.0f - 0.14f * wet) + instance->echo_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-CG_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain = (level_norm <= 0.01f) ? 0.0f : clampf(powf(level_norm, 0.72f) * 1.20f, 0.0f, 1.30f);
        out_l[i] = soft_clip(dc_l * gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_cg_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    cg_create,
    cg_destroy,
    cg_reset,
    cg_set_sample_rate,
    cg_get_io_spec,
    cg_get_param_count,
    cg_get_param_info,
    cg_set_param,
    cg_get_param,
    cg_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_cg_api;
}
