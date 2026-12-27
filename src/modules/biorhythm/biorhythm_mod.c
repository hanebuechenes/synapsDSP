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

#define BIO_R_TWO_PI (6.28318530717958647692f)
#define BIO_R_CELLS 6u
#define BIO_R_MAX_DELAY_SEC 2.0f

typedef enum bior_param_idx {
    PARAM_WORLD = 0,
    PARAM_BASE_HZ = 1,
    PARAM_BREATH_RT = 2,
    PARAM_PULSE_RT = 3,
    PARAM_CELL_FUSE = 4,
    PARAM_DRIFT_MIX = 5,
    PARAM_SUB_DEPTH = 6,
    PARAM_FLUID_FLOW = 7,
    PARAM_CHAMBER_LP = 8,
    PARAM_CHORUS_MIX = 9,
    PARAM_SPACE = 10,
    PARAM_FEEDBACK = 11,
    PARAM_STEREO_W = 12,
    PARAM_LEVEL = 13,
    PARAM_COUNT = 14
} bior_param_idx_t;

typedef struct bior_cell {
    float phase;
    float env_phase;
    float rate_mod;
    float base_rate;
    float ratio;
    float lp;
    float pan;
} bior_cell_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];
    uint32_t world_hold;
    uint32_t world_ramp_rem;
    float world_ratio_cur;
    float world_ratio_target;

    bior_cell_t cells[BIO_R_CELLS];
    float breath_phase;
    float sub_phase;
    float fluid_lp;
    float chorus_lfo;

    float* ch_buf;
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

static const synaps_dsp_param_info_t g_bior_params[PARAM_COUNT] = {
    { 0u,  "world",      "World",       "",   "core",   0.0f,  3.0f,   0.00f,  1.0f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 1u,  "base_hz",    "Base Hz",     "Hz", "core",   36.0f, 240.0f, 88.00f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "breath_rt",  "Breath Rate", "",   "rhythm", 0.0f,  1.0f,   0.55f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "pulse_rt",   "Pulse Rate",  "",   "rhythm", 0.0f,  1.0f,   0.48f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "cell_fuse",  "Cell Fuse",   "",   "cells",  0.0f,  1.0f,   0.65f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "drift_mix",  "Drift Mix",   "",   "cells",  0.0f,  1.0f,   0.60f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "sub_depth",  "Sub Depth",   "",   "body",   0.0f,  1.0f,   0.56f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 7u,  "fluid_flow", "Fluid Flow",  "",   "body",   0.0f,  1.0f,   0.48f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "chamber_lp", "Chamber LP",  "Hz", "space",  180.0f,2200.0f,860.0f, 10.0f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "chorus_mix", "Chorus Mix",  "",   "space",  0.0f,  1.0f,   0.35f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 10u, "space",      "Space",       "",   "space",  0.0f,  1.0f,   0.64f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 11u, "feedback",   "Feedback",    "",   "space",  0.0f,  1.0f,   0.40f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 12u, "stereo_w",   "Stereo Width","",   "space",  0.0f,  1.0f,   0.86f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 13u, "level",      "Level",       "",   "out",    0.0f,  1.0f,   0.80f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, BIO_R_TWO_PI);
    if (ph < 0.0f) ph += BIO_R_TWO_PI;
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

static synaps_dsp_status_t bior_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    static const float ratios[BIO_R_CELLS] = { 1.0f, 1.5f, 1.25f, 2.0f, 0.75f, 2.5f };
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->breath_phase = wrap_two_pi(rng_unit(inst) * BIO_R_TWO_PI);
    inst->sub_phase = 0.0f;
    inst->fluid_lp = 0.0f;
    inst->chorus_lfo = 0.0f;
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->ch_buf && inst->dly_cap > 0u) memset(inst->ch_buf, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    inst->world_hold = 0u;
    inst->world_ramp_rem = 0u;
    inst->world_ratio_cur = 1.0f;
    inst->world_ratio_target = 1.0f;
    }

    for (uint32_t c = 0u; c < BIO_R_CELLS; ++c) {
        inst->cells[c].phase = wrap_two_pi(rng_unit(inst) * BIO_R_TWO_PI);
        inst->cells[c].env_phase = wrap_two_pi(rng_unit(inst) * BIO_R_TWO_PI);
        inst->cells[c].rate_mod = 1.0f;
        inst->cells[c].base_rate = 0.015f + (float)c * 0.014f;
        inst->cells[c].ratio = ratios[c];
        inst->cells[c].lp = 0.0f;
        inst->cells[c].pan = ((float)c / (float)(BIO_R_CELLS - 1u)) * 2.0f - 1.0f;
    }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bior_create(double sample_rate,
                                     uint32_t max_block_frames,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BIO_R_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->ch_buf = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->ch_buf || !inst->dly_l || !inst->dly_r) {
        free(inst->ch_buf); free(inst->dly_l); free(inst->dly_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_bior_params[i].default_val;
    }
    bior_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bior_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->ch_buf);
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bior_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bior_reset_internal(instance, seed);
}

static synaps_dsp_status_t bior_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BIO_R_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    float* cb = (float*)calloc((size_t)cap, sizeof(float));
    float* dl = (float*)calloc((size_t)cap, sizeof(float));
    float* dr = (float*)calloc((size_t)cap, sizeof(float));
    if (!cb || !dl || !dr) {
        free(cb); free(dl); free(dr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->ch_buf); free(instance->dly_l); free(instance->dly_r);
    instance->ch_buf = cb; instance->dly_l = dl; instance->dly_r = dr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return bior_reset_internal(instance, instance->seed);
}

static void bior_get_io_spec(const synaps_dsp_instance_t* instance,
                            synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t bior_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bior_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bior_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bior_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bior_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float bior_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t bior_process(synaps_dsp_instance_t* instance,
                                      const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                bior_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                bior_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                bior_set_param(instance, (uint32_t)_ev->data1, _ev->value);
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
    float smooth_coeff = clampf(BIO_R_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(BIO_R_TWO_PI * 28.0f * inv_sr, 0.0004f, 0.035f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        uint32_t world_idx = (uint32_t)lroundf(clampf(instance->smooth[PARAM_WORLD], 0.0f, 3.0f));
        float world_ratio_target = (world_idx == 1u) ? 1.059463f : ((world_idx == 2u) ? 1.33484f : ((world_idx == 3u) ? 0.74915f : 1.0f));
        if (world_idx != instance->world_hold) {
            instance->world_hold = world_idx;
            instance->world_ratio_target = world_ratio_target;
            instance->world_ramp_rem = 256u;
        }
        float world_ratio = instance->world_ratio_cur;
        if (instance->world_ramp_rem > 0u) {
            float step = (instance->world_ratio_target - instance->world_ratio_cur) / (float)instance->world_ramp_rem;
            world_ratio = instance->world_ratio_cur + step;
            instance->world_ratio_cur = world_ratio;
            --instance->world_ramp_rem;
        } else {
            world_ratio = instance->world_ratio_target;
            instance->world_ratio_cur = world_ratio;
        }
        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.25f), 36.0f, 240.0f);
        float breath_rt = clampf(instance->smooth[PARAM_BREATH_RT] + 0.25f * m0, 0.0f, 1.0f);
        float pulse_rt = clampf(instance->smooth[PARAM_PULSE_RT] + 0.25f * m1, 0.0f, 1.0f);
        float cell_fuse = clampf(instance->smooth[PARAM_CELL_FUSE] + 0.20f * m2, 0.0f, 1.0f);
        float drift_mix = clampf(instance->smooth[PARAM_DRIFT_MIX] + 0.20f * m2, 0.0f, 1.0f);
        float sub_depth = clampf(instance->smooth[PARAM_SUB_DEPTH], 0.0f, 1.0f);
        float fluid_flow = clampf(instance->smooth[PARAM_FLUID_FLOW], 0.0f, 1.0f);
        float chamber_lp = clampf(instance->smooth[PARAM_CHAMBER_LP] * (1.0f + 0.25f * m1), 180.0f, 2200.0f);
        float chorus_mix = clampf(instance->smooth[PARAM_CHORUS_MIX], 0.0f, 1.0f);
        float space = clampf(instance->smooth[PARAM_SPACE] + 0.25f * m3, 0.0f, 1.0f);
        float feedback = clampf(instance->smooth[PARAM_FEEDBACK] + 0.15f * m3, 0.0f, 1.0f);
        float stereo_w = clampf(instance->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float breath_hz = 0.08f + 0.55f * breath_rt;
        instance->breath_phase = wrap_two_pi(instance->breath_phase + BIO_R_TWO_PI * breath_hz * inv_sr);
        float breath_env = 0.5f + 0.5f * sinf(instance->breath_phase);
        float tempo_mul = 0.45f + 1.35f * pulse_rt;

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t c = 0u; c < BIO_R_CELLS; ++c) {
            bior_cell_t* cell = &instance->cells[c];
            bior_cell_t* next = &instance->cells[(c + 1u) % BIO_R_CELLS];

            float env_hz = clampf((cell->base_rate * 26.0f) * tempo_mul * (0.6f + 0.6f * breath_env), 0.15f, 8.0f);
            cell->env_phase = wrap_two_pi(cell->env_phase + BIO_R_TWO_PI * env_hz * inv_sr);
            float pulse_env = 0.5f + 0.5f * sinf(cell->env_phase);

            float coupling = (pulse_env - 0.5f) * cell_fuse * 0.015f;
            cell->rate_mod = clampf(cell->rate_mod + coupling, 0.60f, 1.40f);
            next->rate_mod = clampf(next->rate_mod - coupling * 0.75f, 0.60f, 1.40f);


            float drift_detune = 1.0f + drift_mix * 0.018f * sinf(cell->env_phase * 0.5f + (float)c);
            float f_cell = clampf(base_hz * cell->ratio * world_ratio * drift_detune * (0.96f + 0.08f * cell->rate_mod), 28.0f, 1400.0f);

            cell->phase = wrap_two_pi(cell->phase + BIO_R_TWO_PI * f_cell * inv_sr);
            float osc = sinf(cell->phase) + 0.25f * sinf(cell->phase * 2.0f + pulse_env * 1.4f);

            float cut_c = clampf(chamber_lp * (0.45f + 0.65f * pulse_env) + (float)c * 55.0f, 120.0f, 3600.0f);
            float a_c = clampf(BIO_R_TWO_PI * cut_c * inv_sr, 0.002f, 0.55f);
            cell->lp += a_c * (osc - cell->lp);

            float amp_c = (0.09f + 0.14f * pulse_env) * (0.55f + 0.65f * breath_env) / (float)BIO_R_CELLS * 2.2f;
            float p = clampf(cell->pan * stereo_w, -0.95f, 0.95f);
            dry_l += cell->lp * amp_c * 0.5f * (1.0f - p);
            dry_r += cell->lp * amp_c * 0.5f * (1.0f + p);
        }

        instance->sub_phase = wrap_two_pi(instance->sub_phase + BIO_R_TWO_PI * clampf(base_hz * 0.5f, 20.0f, 140.0f) * inv_sr);
        float sub_sig = sinf(instance->sub_phase) * sub_depth * (0.14f + 0.10f * breath_env);

        float n_fl = rng_signed(instance);
        float fl_a = clampf(BIO_R_TWO_PI * (140.0f + 950.0f * fluid_flow * breath_env) * inv_sr, 0.002f, 0.45f);
        instance->fluid_lp += fl_a * (n_fl - instance->fluid_lp);
        float fl_sig = instance->fluid_lp * fluid_flow * 0.16f;

        dry_l = soft_clip(dry_l + sub_sig * 0.85f + fl_sig * 0.7f, 0.92f);
        dry_r = soft_clip(dry_r + sub_sig * 0.85f - fl_sig * 0.7f, 0.92f);

        instance->chorus_lfo = wrap_two_pi(instance->chorus_lfo + BIO_R_TWO_PI * (0.22f + 0.35f * fluid_flow) * inv_sr);
        float ch_tap = (float)sr * (0.018f + 0.008f * sinf(instance->chorus_lfo));
        uint32_t ch_d = (uint32_t)clampf(ch_tap, 16.0f, (float)(cap - 8u));
        float ch_out = instance->ch_buf[(instance->dly_idx + cap - ch_d) % cap];
        instance->ch_buf[instance->dly_idx] = soft_clip(0.5f * (dry_l + dry_r) + ch_out * 0.25f, 1.0f);

        float c_mix = clampf(chorus_mix * 0.45f, 0.0f, 0.45f);
        float pre_l = dry_l * (1.0f - c_mix) + ch_out * c_mix;
        float pre_r = dry_r * (1.0f - c_mix) - ch_out * c_mix;

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.18f + 0.42f * space), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.28f + 0.52f * space), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l[(instance->dly_idx + cap - d_l) % cap];
        float tap_r = instance->dly_r[(instance->dly_idx + cap - d_r) % cap];
        instance->dly_lp_l += 0.016f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.016f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.08f + 0.46f * feedback, 0.04f, 0.56f);
        instance->dly_l[instance->dly_idx] = soft_clip(pre_l + instance->dly_lp_r * fb, 1.15f);
        instance->dly_r[instance->dly_idx] = soft_clip(pre_r + instance->dly_lp_l * fb, 1.15f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.10f + 0.34f * space, 0.04f, 0.44f);
        float mix_l = pre_l * (1.0f - 0.12f * wet) + instance->dly_lp_l * wet;
        float mix_r = pre_r * (1.0f - 0.12f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        pre_l = mix_l - instance->hp_l;
        pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-BIO_R_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain = (level <= 0.001f) ? 0.0f : clampf(powf(level, 0.72f) * 1.15f, 0.0f, 1.25f);
        out_l[i] = soft_clip(dc_l * gain, 0.70f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.70f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bior_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bior_create,
    bior_destroy,
    bior_reset,
    bior_set_sample_rate,
    bior_get_io_spec,
    bior_get_param_count,
    bior_get_param_info,
    bior_set_param,
    bior_get_param,
    bior_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bior_api;
}
