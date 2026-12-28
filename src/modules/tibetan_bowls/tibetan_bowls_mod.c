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

#define BOWL_TWO_PI (6.28318530717958647692f)
#define BOWL_HALF_PI (1.57079632679489661923f)
#define BOWL_NUM_BOWLS 5u
#define BOWL_MAX_DELAY_SEC 1.8f

typedef enum bowl_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} bowl_param_idx_t;

typedef struct bowl_mode_preset {
    float damp_scale;
    float beat_hz;
    float ratio_2;
    float ratio_3;
    float ratio_4;
} bowl_mode_preset_t;

typedef struct bowl_voice {
    uint32_t idx;
    uint32_t mode_idx;
    float base_hz;
    float strike_env;
    float ring_env;
    float transient_env;
    float ph1;
    float ph1_beat;
    float ph2;
    float ph3;
    float ph4;
    float beat_lfo_phase;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp_state;
} bowl_voice_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    bowl_voice_t bowls[BOWL_NUM_BOWLS];
    double strike_accum_sec;
    uint32_t strike_counter;

    float noise_lp;
    float shimmer_lp;
    float space_lfo_phase;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float dly_lp_l;
    float dly_lp_r;
    float hp_l;
    float hp_r;
} synaps_dsp_instance_t;

static const bowl_mode_preset_t g_bowl_modes[5] = {
    { 1.40f, 0.35f, 2.756f, 5.404f, 8.933f }, /* deep_temple */
    { 1.20f, 0.55f, 2.782f, 5.490f, 9.120f }, /* forged_bronze */
    { 0.90f, 0.85f, 2.710f, 5.290f, 8.650f }, /* bright_small */
    { 1.55f, 0.22f, 2.765f, 5.430f, 9.010f }, /* quartz_crystal */
    { 0.78f, 1.10f, 2.740f, 5.360f, 8.810f }  /* himalayan_bell */
};

static const synaps_dsp_param_info_t g_bowl_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 65.0f, 660.0f, 174.61f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,   1.0f,   0.32f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,   1.0f,   0.52f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,   1.0f,   0.55f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,   1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, BOWL_TWO_PI);
    if (ph < 0.0f) ph += BOWL_TWO_PI;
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

static void excite_bowl(synaps_dsp_instance_t* inst,
                        uint32_t b_idx,
                        float base_hz,
                        float timb_n,
                        float strength) {
    static const float scale_steps[6] = { 1.0f, 1.122462f, 1.334840f, 1.498307f, 1.781797f, 2.0f };
    bowl_voice_t* b = &inst->bowls[b_idx];
    uint32_t step = (inst->strike_counter + b_idx * 2u) % 6u;
    float f = clampf(base_hz * scale_steps[step] * (1.0f + rng_signed(inst) * 0.012f), 55.0f, 1400.0f);

    b->base_hz = f;
    b->mode_idx = (b_idx + (uint32_t)floorf(rng_unit(inst) * 5.0f)) % 5u;

    float u_a = rng_unit(inst);
    float u_b = rng_unit(inst);
    float amp_s = clampf(strength, 0.2f, 1.2f);
    b->strike_env = clampf((0.40f + 0.60f * u_a) * amp_s, 0.0f, 1.0f);
    b->ring_env = clampf(b->ring_env + (0.35f + 0.40f * u_b) * (0.4f + 0.6f * timb_n) * amp_s, 0.15f, 1.0f);
    b->transient_env = clampf((0.30f + 0.70f * u_b) * amp_s, 0.0f, 1.0f);

    float slot = (BOWL_NUM_BOWLS > 1u)
        ? ((float)b_idx / (float)(BOWL_NUM_BOWLS - 1u))
        : 0.5f;
    b->pan_pos = clampf(slot * 2.0f - 1.0f + rng_signed(inst) * 0.15f, -0.92f, 0.92f);
}

static void render_bowl_voice(bowl_voice_t* b,
                             float inv_sr,
                             float timb_n,
                             float noise_s,
                             float shimmer_lp_s,
                             float* out_l,
                             float* out_r) {
    const bowl_mode_preset_t* m = &g_bowl_modes[b->mode_idx % 5u];
    float d_scale = (m->damp_scale > 0.25f) ? m->damp_scale : 0.25f;

    float strike_decay = (3.6f + 4.5f * timb_n) / d_scale;
    float ring_decay = (0.32f + 0.45f * (1.0f - 0.35f * timb_n)) / d_scale;
    float trans_decay = (18.0f + 22.0f * timb_n) / d_scale;

    b->strike_env *= expf(-strike_decay * inv_sr);
    b->ring_env *= expf(-ring_decay * inv_sr);
    b->transient_env *= expf(-trans_decay * inv_sr);

    if (b->strike_env < 1e-6f) b->strike_env = 0.0f;
    if (b->ring_env < 1e-6f) b->ring_env = 0.0f;
    if (b->transient_env < 1e-6f) b->transient_env = 0.0f;

    float beat_hz = m->beat_hz * (0.65f + 0.90f * timb_n);
    b->beat_lfo_phase = wrap_two_pi(b->beat_lfo_phase + BOWL_TWO_PI * beat_hz * inv_sr);
    float beat = sinf(b->beat_lfo_phase);

    float f1 = clampf(b->base_hz, 40.0f, 2400.0f);
    float f1_b = clampf(f1 * (1.0f + 0.0045f * (0.4f + 0.8f * timb_n)), 40.0f, 2400.0f);
    float f2 = clampf(f1 * m->ratio_2, 80.0f, 6500.0f);
    float f3 = clampf(f1 * m->ratio_3, 160.0f, 11000.0f);
    float f4 = clampf(f1 * m->ratio_4, 240.0f, 14000.0f);

    b->ph1 = wrap_two_pi(b->ph1 + BOWL_TWO_PI * f1 * inv_sr);
    b->ph1_beat = wrap_two_pi(b->ph1_beat + BOWL_TWO_PI * f1_b * inv_sr);
    b->ph2 = wrap_two_pi(b->ph2 + BOWL_TWO_PI * f2 * inv_sr);
    b->ph3 = wrap_two_pi(b->ph3 + BOWL_TWO_PI * f3 * inv_sr);
    b->ph4 = wrap_two_pi(b->ph4 + BOWL_TWO_PI * f4 * inv_sr);

    float s1 = 0.5f * (sinf(b->ph1) + sinf(b->ph1_beat)) * (0.85f + 0.15f * beat);
    float s2 = sinf(b->ph2);
    float s3 = sinf(b->ph3);
    float s4 = sinf(b->ph4);

    float bowl_core = s1 * (0.42f + 0.24f * b->ring_env)
                    + s2 * (0.18f + 0.24f * timb_n) * (0.30f + 0.70f * b->strike_env)
                    + s3 * (0.10f + 0.22f * timb_n) * b->strike_env
                    + s4 * (0.05f + 0.20f * timb_n) * b->transient_env;

    float attack_click = (noise_s - shimmer_lp_s) * b->transient_env * (0.14f + 0.36f * timb_n);
    float raw = bowl_core + attack_click;

    float cut_hz = clampf(650.0f + 5200.0f * timb_n * (0.4f + 0.6f * b->strike_env) + 1400.0f * b->ring_env, 240.0f, 9500.0f);
    float lp_a = clampf(BOWL_TWO_PI * cut_hz * inv_sr, 0.01f, 0.75f);
    b->lp_state += lp_a * (raw - b->lp_state);

    float target_l = cosf((b->pan_pos * 0.5f + 0.5f) * BOWL_HALF_PI);
    float target_r = sinf((b->pan_pos * 0.5f + 0.5f) * BOWL_HALF_PI);
    b->pan_l += 0.004f * (target_l - b->pan_l);
    b->pan_r += 0.004f * (target_r - b->pan_r);

    float sig = b->lp_state * 0.38f;
    *out_l = sig * b->pan_l;
    *out_r = sig * b->pan_r;
}

static synaps_dsp_status_t bowl_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->strike_accum_sec = 0.0;
    inst->strike_counter = 0u;
    inst->noise_lp = 0.0f;
    inst->shimmer_lp = 0.0f;
    inst->space_lfo_phase = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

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
    for (uint32_t i = 0u; i < BOWL_NUM_BOWLS; ++i) {
        bowl_voice_t* b = &inst->bowls[i];
        memset(b, 0, sizeof(*b));
        b->idx = i;
        b->ph1 = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->ph1_beat = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->ph2 = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->ph3 = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->ph4 = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->beat_lfo_phase = wrap_two_pi(rng_unit(inst) * BOWL_TWO_PI);
        b->pan_l = 0.70710678f;
        b->pan_r = 0.70710678f;
        excite_bowl(inst, i, base_hz, timb_n, (i < 2u) ? 0.90f : 0.45f);
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bowl_create(double sample_rate,
                                      uint32_t max_block_frames,
                                      synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BOWL_MAX_DELAY_SEC) + 16u;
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
        inst->params[i] = g_bowl_params[i].default_val;
    }
    bowl_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bowl_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bowl_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bowl_reset_internal(instance, seed);
}

static synaps_dsp_status_t bowl_set_sample_rate(synaps_dsp_instance_t* instance,
                                               double sample_rate,
                                               uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BOWL_MAX_DELAY_SEC) + 16u;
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
    return bowl_reset_internal(instance, instance->seed);
}

static void bowl_get_io_spec(const synaps_dsp_instance_t* instance,
                            synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t bowl_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bowl_get_param_info(const synaps_dsp_instance_t* instance,
                                              uint32_t index,
                                              synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bowl_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bowl_set_param(synaps_dsp_instance_t* instance,
                                         uint32_t index,
                                         float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bowl_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float bowl_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t bowl_process(synaps_dsp_instance_t* instance,
                                       const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                bowl_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                bowl_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                bowl_set_param(instance, (uint32_t)_ev->data1, _ev->value);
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
    float smooth_coeff = clampf(BOWL_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(BOWL_TWO_PI * 38.0f * inv_sr, 0.0005f, 0.04f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 65.0f, 660.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float strike_hz = 0.05f + 0.55f * rate_n;
        instance->strike_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)strike_hz;
        while (instance->strike_accum_sec >= period) {
            instance->strike_accum_sec -= period;
            instance->strike_counter += 1u;
            uint32_t b_idx = (uint32_t)floorf(rng_unit(instance) * (float)BOWL_NUM_BOWLS) % BOWL_NUM_BOWLS;
            excite_bowl(instance, b_idx, base_hz, timb_n, 0.55f + 0.45f * rng_unit(instance));
        }

        float n_raw = rng_signed(instance);
        instance->noise_lp += 0.12f * (n_raw - instance->noise_lp);
        instance->shimmer_lp += 0.008f * (instance->noise_lp - instance->shimmer_lp);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t b_idx = 0u; b_idx < BOWL_NUM_BOWLS; ++b_idx) {
            float vl = 0.0f;
            float vr = 0.0f;
            render_bowl_voice(&instance->bowls[b_idx],
                              inv_sr,
                              timb_n,
                              instance->noise_lp,
                              instance->shimmer_lp,
                              &vl,
                              &vr);
            sum_l += vl;
            sum_r += vr;
        }

        instance->space_lfo_phase = wrap_two_pi(instance->space_lfo_phase + BOWL_TWO_PI * (0.04f + 0.45f * space_n) * inv_sr);
        float lfo_s = sinf(instance->space_lfo_phase);

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.14f + 0.48f * space_n + 0.04f * lfo_s), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.21f + 0.62f * space_n - 0.04f * lfo_s), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.025f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.025f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.25f + 0.36f * space_n, 0.0f, 0.62f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.10f + 0.48f * space_n, 0.0f, 0.58f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        static float rub_ph = 0.0f;
        static float rub_lp_l = 0.0f, rub_lp_r = 0.0f;
        static float dc2_xl = 0.0f, dc2_yl = 0.0f, dc2_xr = 0.0f, dc2_yr = 0.0f;

        rub_ph += BOWL_TWO_PI * (0.045f + 0.11f * rate_n) * inv_sr;
        if (rub_ph > BOWL_TWO_PI) rub_ph -= BOWL_TWO_PI;
        float rub_env = 0.55f + 0.45f * sinf(rub_ph);

        float rub_in_l = instance->dly_lp_l * (0.35f + 0.45f * timb_n) * rub_env;
        float rub_in_r = instance->dly_lp_r * (0.35f + 0.45f * timb_n) * rub_env;
        float rub_a = clampf(BOWL_TWO_PI * (320.0f + 900.0f * timb_n) * inv_sr, 0.002f, 0.25f);
        rub_lp_l += rub_a * (rub_in_l - rub_lp_l);
        rub_lp_r += rub_a * (rub_in_r - rub_lp_r);

        float hl = (mix_l - instance->hp_l) * 0.78f + rub_lp_l * (0.32f + 0.38f * space_n);
        float hr = (mix_r - instance->hp_r) * 0.78f + rub_lp_r * (0.32f + 0.38f * space_n);

        /* Sanfter Mid/Side-Spread für mehr Schalen-Raum ohne Überladung */
        float width = 1.0f + 0.35f * space_n;
        float mid = 0.5f * (hl + hr);
        float side = 0.5f * (hl - hr) * width;
        float sl = mid + side;
        float sr_s = mid - side;

        /* Zweiter DC-Blocker mit Denormal-Flush */
        const float dc2_pole = 0.9992f;
        float d2l = sl - dc2_xl + dc2_pole * dc2_yl;
        if (fabsf(d2l) < 1e-20f) d2l = 0.0f;
        dc2_xl = sl; dc2_yl = d2l;

        float d2r = sr_s - dc2_xr + dc2_pole * dc2_yr;
        if (fabsf(d2r) < 1e-20f) d2r = 0.0f;
        dc2_xr = sr_s; dc2_yr = d2r;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.28f);
        out_l[i] = clampf(soft_clip(d2l * gain_out, 0.92f), -0.98f, 0.98f);
        out_r[i] = clampf(soft_clip(d2r * gain_out, 0.92f), -0.98f, 0.98f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bowl_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bowl_create,
    bowl_destroy,
    bowl_reset,
    bowl_set_sample_rate,
    bowl_get_io_spec,
    bowl_get_param_count,
    bowl_get_param_info,
    bowl_set_param,
    bowl_get_param,
    bowl_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bowl_api;
}
