#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BIO_TWO_PI 6.28318530717958647692f
#define BIO_DEFAULT_SEED 1337ULL
#define BIO_MAX_DLY_SEC 3.0f
#define BIO_MAX_VOICES 6u

typedef enum bio_param_idx {
    PARAM_DRIFT = 0,
    PARAM_GLOW_HZ,
    PARAM_SHIMMER,
    PARAM_PULSE,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} bio_param_idx_t;

typedef struct bio_voice {
    int active;
    float age;
    float attack;
    float release;
    float peak;
    float pan;

    float f0;
    float f1;
    float f2;
    float fm_hz;
    float fm_depth;

    float ph0;
    float ph1;
    float ph2;
    float ph_fm;
    float lp_state;
} bio_voice_t;

typedef struct bio_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float drift_phase;
    float pulse_env;
    float event_timer;
    float pause_timer;

    float boid_pos[14];
    float boid_glow[14];
    float swarm_mean;
    float swarm_lum;
    float ph_shadow;
    float shadow_depth;
    float spark_env;
    float spark_phase;
    float spark_hz;
    uint32_t spark_step;

    bio_voice_t voices[BIO_MAX_VOICES];

    float* dly_l1;
    float* dly_r1;
    float* dly_l2;
    float* dly_r2;
    uint32_t dly_cap;
    uint32_t dly_idx;

    float lfo_l;
    float lfo_r;
    float fb_lp_l;
    float fb_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} bio_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "drift",    "Drift",    "",   "Bio",    0.0f,    1.0f,    0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "glow_hz",  "Glow Hz",  "Hz", "Core",   80.0f, 1100.0f,  260.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "shimmer",  "Shimmer",  "",   "Bio",    0.0f,    1.0f,    0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "pulse",    "Pulse",    "",   "Bio",    0.0f,    1.0f,    0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",    "Space",    "",   "Space",  0.0f,    1.0f,    0.64f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w", "Stereo W", "",   "Space",  0.0f,    1.0f,    0.82f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",    "Level",    "",   "Output", 0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, BIO_TWO_PI);
    if (x < 0.0f) x += BIO_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float a = fabsf(x);
    float k = lim * 0.74f;
    if (a <= k) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = a - k;
    float span = lim - k;
    if (span <= 1e-6f) return sign * lim;
    return sign * (k + span * (over / (over + span * 1.05f)));
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(bio_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(bio_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(bio_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static uint32_t count_active(const bio_inst_t* inst) {
    uint32_t c = 0u;
    for (uint32_t v = 0u; v < BIO_MAX_VOICES; ++v) {
        if (inst->voices[v].active) c++;
    }
    return c;
}

static uint32_t pick_slot(const bio_inst_t* inst) {
    for (uint32_t v = 0u; v < BIO_MAX_VOICES; ++v) {
        if (!inst->voices[v].active) return v;
    }
    uint32_t oldest = 0u;
    for (uint32_t v = 1u; v < BIO_MAX_VOICES; ++v) {
        if (inst->voices[v].age > inst->voices[oldest].age) oldest = v;
    }
    return oldest;
}

static void bio_spawn_voice(bio_inst_t* inst,
                            float glow_hz,
                            float shimmer_norm,
                            float pulse_norm,
                            float stereo_spread,
                            float level_norm,
                            float boost) {
    static const float ratios[6] = { 1.0f, 1.25f, 1.5f, 1.875f, 2.0f, 2.5f };
    uint32_t slot = pick_slot(inst);
    bio_voice_t* v = &inst->voices[slot];

    float r = ratios[(uint32_t)(rng01(inst) * 6.0f) % 6u];
    float base_f = clampf(glow_hz * r * rng_range(inst, 0.88f, 1.14f), 65.0f, 1800.0f);
    uint32_t act = count_active(inst);
    float poly_scale = 1.0f / sqrtf((float)((act > 1u) ? act : 1u));

    memset(v, 0, sizeof(*v));
    v->active = 1;
    v->age = 0.0f;
    v->attack = rng_range(inst, 0.06f, 0.34f);
    v->release = clampf(0.35f + pulse_norm * 1.45f + rng_range(inst, 0.08f, 0.55f), 0.30f, 2.4f);
    v->f0 = base_f;
    v->f1 = clampf(base_f * (1.0f + 0.015f + shimmer_norm * 0.045f), 70.0f, 2400.0f);
    v->f2 = clampf(base_f * 2.0f * (1.0f - shimmer_norm * 0.02f), 110.0f, 3600.0f);
    v->fm_hz = clampf(rng_range(inst, 1.8f, 7.5f) * (0.6f + shimmer_norm * 1.2f), 0.8f, 18.0f);
    v->fm_depth = clampf(base_f * (0.008f + shimmer_norm * 0.055f), 0.5f, 95.0f);
    v->peak = clampf(rng_range(inst, 0.12f, 0.28f) * (0.50f + 0.70f * level_norm) * boost * poly_scale * 1.35f, 0.02f, 0.38f);
    v->pan = clampf(rng_signed(inst) * stereo_spread, -0.96f, 0.96f);
    v->ph0 = wrap_two_pi(rng_range(inst, 0.0f, BIO_TWO_PI));
    v->ph1 = wrap_two_pi(rng_range(inst, 0.0f, BIO_TWO_PI));
    v->ph2 = wrap_two_pi(rng_range(inst, 0.0f, BIO_TWO_PI));
    v->ph_fm = wrap_two_pi(rng_range(inst, 0.0f, BIO_TWO_PI));
}

static synaps_dsp_status_t bio_realloc_delays(bio_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)BIO_MAX_DLY_SEC) + 64u;
    if (cap < 32768u) cap = 32768u;

    float* l1 = (float*)calloc((size_t)cap, sizeof(float));
    float* r1 = (float*)calloc((size_t)cap, sizeof(float));
    float* l2 = (float*)calloc((size_t)cap, sizeof(float));
    float* r2 = (float*)calloc((size_t)cap, sizeof(float));
    if (!l1 || !r1 || !l2 || !r2) {
        free(l1); free(r1); free(l2); free(r2);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->dly_l1);
    free(inst->dly_r1);
    free(inst->dly_l2);
    free(inst->dly_r2);
    inst->dly_l1 = l1;
    inst->dly_r1 = r1;
    inst->dly_l2 = l2;
    inst->dly_r2 = r2;
    inst->dly_cap = cap;
    inst->dly_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void bio_reset_state(bio_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : BIO_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->drift_phase = 0.15f;
    inst->pulse_env = 0.30f;
    inst->event_timer = rng_range(inst, 0.25f, 0.80f);
    inst->pause_timer = 0.0f;

    float pos_sum = 0.0f;
    float glow_sum = 0.0f;
    for (uint32_t b = 0u; b < 14u; ++b) {
        inst->boid_pos[b] = rng_range(inst, 0.0f, 1.0f);
        inst->boid_glow[b] = rng_range(inst, 0.0f, 1.0f) * 0.5f;
        pos_sum += inst->boid_pos[b];
        glow_sum += inst->boid_glow[b];
    }
    inst->swarm_mean = pos_sum / 14.0f;
    inst->swarm_lum = glow_sum / 14.0f;
    inst->ph_shadow = rng_range(inst, 0.0f, 1.0f) * BIO_TWO_PI;
    inst->shadow_depth = 0.0f;
    inst->spark_env = 0.0f;
    inst->spark_phase = 0.0f;
    inst->spark_hz = 440.0f;
    inst->spark_step = 0u;

    for (uint32_t v = 0u; v < BIO_MAX_VOICES; ++v) {
        memset(&inst->voices[v], 0, sizeof(bio_voice_t));
    }

    inst->dly_idx = 0u;
    if (inst->dly_cap > 0u) {
        if (inst->dly_l1) memset(inst->dly_l1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r1) memset(inst->dly_r1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_l2) memset(inst->dly_l2, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r2) memset(inst->dly_r2, 0, (size_t)inst->dly_cap * sizeof(float));
    }

    inst->lfo_l = 0.0f;
    inst->lfo_r = 0.0f;
    inst->fb_lp_l = 0.0f;
    inst->fb_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    bio_spawn_voice(inst, inst->params[PARAM_GLOW_HZ], inst->params[PARAM_SHIMMER],
                    inst->params[PARAM_PULSE], 0.85f, inst->params[PARAM_LEVEL], 1.10f);
    bio_spawn_voice(inst, inst->params[PARAM_GLOW_HZ] * 1.5f, inst->params[PARAM_SHIMMER],
                    inst->params[PARAM_PULSE], 0.85f, inst->params[PARAM_LEVEL], 1.00f);
}

static synaps_dsp_status_t bio_create(double sample_rate,
                                    uint32_t max_block_size,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    bio_inst_t* inst = (bio_inst_t*)calloc(1, sizeof(bio_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (bio_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    bio_reset_state(inst, BIO_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void bio_destroy(synaps_dsp_instance_t* instance) {
    bio_inst_t* inst = (bio_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l1);
    free(inst->dly_r1);
    free(inst->dly_l2);
    free(inst->dly_r2);
    free(inst);
}

static synaps_dsp_status_t bio_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    bio_reset_state((bio_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bio_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    bio_inst_t* inst = (bio_inst_t*)instance;
    if (bio_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    bio_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void bio_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const bio_inst_t* inst = (const bio_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t bio_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bio_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bio_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    bio_inst_t* inst = (bio_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float bio_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const bio_inst_t* inst = (const bio_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t bio_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                bio_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                bio_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                bio_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    bio_inst_t* inst = (bio_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float block_sec = (float)frames * inv_sr;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float cfg_drift    = clampf(inst->params[PARAM_DRIFT], 0.0f, 1.0f);
    float cfg_glow_hz  = clampf(inst->params[PARAM_GLOW_HZ], 80.0f, 1100.0f);
    float cfg_shimmer = clampf(inst->params[PARAM_SHIMMER], 0.0f, 1.0f);
    float cfg_pulse    = clampf(inst->params[PARAM_PULSE], 0.0f, 1.0f);
    float cfg_space    = clampf(inst->params[PARAM_SPACE], 0.0f, 1.0f);
    float cfg_stereo_w = clampf(inst->params[PARAM_STEREO_W], 0.0f, 1.0f);
    float cfg_level    = clampf(inst->params[PARAM_LEVEL], 0.0f, 1.0f);

    if (inst->pause_timer > 0.0f) {
        inst->pause_timer -= block_sec;
        if (inst->pause_timer < 0.0f) inst->pause_timer = 0.0f;
    } else {
        float rate_hz = clampf(0.45f + cfg_pulse * 2.8f + cfg_drift * 1.1f, 0.25f, 4.5f);
        inst->event_timer -= block_sec * rate_hz;
        if (inst->event_timer <= 0.0f) {
            inst->pulse_env = (inst->pulse_env > 0.85f) ? inst->pulse_env : 0.85f;
            float spread = clampf(0.48f + cfg_stereo_w * 0.49f, 0.2f, 0.98f);
            bio_spawn_voice(inst, cfg_glow_hz, cfg_shimmer, cfg_pulse, spread, cfg_level,
                            0.80f + 0.35f * inst->pulse_env);
            if (rng01(inst) < 0.32f) {
                bio_spawn_voice(inst, cfg_glow_hz * 1.5f, cfg_shimmer, cfg_pulse, spread, cfg_level,
                                0.72f + 0.25f * inst->pulse_env);
            }
            if (rng01(inst) < 0.16f) {
                inst->pause_timer = rng_range(inst, 0.35f, 1.10f);
            }
            inst->event_timer = rng_range(inst, 0.40f, 1.35f);
        }
    }

    uint32_t cap = inst->dly_cap;
    float max_dly = (float)(cap - 16u);
    float dly_l1_s = clampf(0.28f + cfg_space * 0.56f, 0.02f, 2.7f);
    float dly_r1_s = clampf(0.52f + cfg_space * 0.78f, 0.02f, 2.7f);
    float dly_l2_s = clampf(0.88f + cfg_space * 1.04f, 0.02f, 2.7f);
    float dly_r2_s = clampf(1.24f + cfg_space * 1.32f, 0.02f, 2.7f);

    float fb = clampf(0.26f + cfg_space * 0.34f, 0.0f, 0.60f);
    float wet = clampf(0.30f + cfg_space * 0.36f, 0.0f, 0.65f);
    float dry = 1.0f - 0.14f * wet;

    float fb_lp_a_l = clampf(1.0f - expf(-BIO_TWO_PI * 2400.0f * inv_sr), 0.01f, 0.92f);
    float fb_lp_a_r = clampf(1.0f - expf(-BIO_TWO_PI * 2600.0f * inv_sr), 0.01f, 0.92f);
    float param_smooth_coeff = clampf(BIO_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float pulse_decay = expf(-inv_sr * 1.65f);

    float lfo_inc_l = BIO_TWO_PI * 0.047f * inv_sr;
    float lfo_inc_r = BIO_TWO_PI * 0.033f * inv_sr;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * param_smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float drift_mod   = clampf(inst->smooth[PARAM_DRIFT]   + cv0 * 0.25f, 0.0f, 1.0f);
        float glow_hz     = clampf(inst->smooth[PARAM_GLOW_HZ] * powf(2.0f, clampf(cv1 * 0.35f, -0.7f, 0.7f)), 70.0f, 1400.0f);
        float shimmer_mod = clampf(inst->smooth[PARAM_SHIMMER] + cv2 * 0.25f, 0.0f, 1.0f);
        float pulse_mod   = clampf(inst->smooth[PARAM_PULSE]   + cv3 * 0.20f, 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]   + cv3 * 0.04f, 0.0f, 1.0f);

        inst->drift_phase = wrap_two_pi(inst->drift_phase + BIO_TWO_PI * (0.04f + drift_mod * 0.18f) * inv_sr);
        inst->pulse_env *= pulse_decay;

        float drift_slow = 0.5f + 0.5f * sinf(inst->drift_phase);

        float shadow_rate = 0.07f + drift_mod * 0.14f;
        inst->ph_shadow = wrap_two_pi(inst->ph_shadow + BIO_TWO_PI * shadow_rate * inv_sr);
        float raw_shadow = 0.5f - 0.5f * cosf(inst->ph_shadow);
        float target_shadow = powf(raw_shadow, 1.8f) * (0.35f + 0.45f * (1.0f - inst->swarm_lum));
        float shadow_a = clampf(1.0f - expf(-BIO_TWO_PI * 2.2f * inv_sr), 0.001f, 0.25f);
        inst->shadow_depth += (target_shadow - inst->shadow_depth) * shadow_a;

        if ((i & 15u) == 0u) {
            float p_sum = 0.0f;
            float g_sum = 0.0f;
            for (uint32_t b = 0u; b < 14u; ++b) {
                float step_dir = rng_signed(inst) * (0.015f + 0.035f * drift_mod);
                float pull = (inst->swarm_mean - inst->boid_pos[b]) * 0.02f;
                inst->boid_pos[b] += step_dir + pull;
                if (inst->boid_pos[b] < 0.0f) inst->boid_pos[b] += 1.0f;
                if (inst->boid_pos[b] >= 1.0f) inst->boid_pos[b] -= 1.0f;

                float hit = (rng_range(inst, 0.0f, 1.0f) < (0.04f + 0.10f * pulse_mod)) ? (0.3f + 0.5f * rng_range(inst, 0.0f, 1.0f)) : 0.0f;
                inst->boid_glow[b] = clampf(inst->boid_glow[b] * 0.94f + hit * 0.35f, 0.0f, 1.0f);
                p_sum += inst->boid_pos[b];
                g_sum += inst->boid_glow[b];
            }
            inst->swarm_mean = p_sum / 14.0f;
            inst->swarm_lum = g_sum / 14.0f;
        }

        if (rng_range(inst, 0.0f, 1.0f) < (0.8f + shimmer_mod * 7.5f + pulse_mod * 5.0f) * inv_sr) {
            static const float ratios[6] = { 1.0f, 1.25f, 1.5f, 1.875f, 2.0f, 2.5f };
            inst->spark_step += 1u;
            float r = ratios[inst->spark_step % 6u];
            inst->spark_hz = clampf(glow_hz * r * (0.95f + 0.10f * inst->swarm_mean), 120.0f, 4200.0f);
            inst->spark_env = clampf((0.06f + 0.14f * shimmer_mod) * (0.5f + 0.7f * inst->swarm_lum), 0.0f, 0.28f);
        }
        inst->spark_env *= expf(-inv_sr * 18.0f);
        if (inst->spark_env < 1e-6f) inst->spark_env = 0.0f;
        inst->spark_phase = wrap_two_pi(inst->spark_phase + BIO_TWO_PI * inst->spark_hz * inv_sr);

        float shade_factor = clampf(1.0f - inst->shadow_depth * 0.50f, 0.40f, 1.0f);
        float spark_sig = sinf(inst->spark_phase) * inst->spark_env * (0.5f + 0.5f * inst->swarm_lum);
        float spark_pan = clampf(0.5f + (inst->swarm_mean - 0.5f) * 0.6f, 0.05f, 0.95f);

        float sum_l = spark_sig * (1.0f - 0.75f * spark_pan) * shade_factor;
        float sum_r = spark_sig * (0.25f + 0.75f * spark_pan) * shade_factor;

        for (uint32_t v = 0u; v < BIO_MAX_VOICES; ++v) {
            bio_voice_t* voice = &inst->voices[v];
            if (!voice->active) continue;

            float total_dur = voice->attack + voice->release;
            if (voice->age >= total_dur) {
                voice->active = 0;
                continue;
            }

            float frac = clampf(voice->age / ((total_dur > 1e-4f) ? total_dur : 1e-4f), 0.0f, 1.0f);
            float env = 0.0f;
            if (voice->age < voice->attack) {
                env = voice->peak * clampf(voice->age / ((voice->attack > 1e-4f) ? voice->attack : 1e-4f), 0.0f, 1.0f);
            } else {
                float rel_t = voice->age - voice->attack;
                float rel_norm = clampf(rel_t / ((voice->release > 1e-4f) ? voice->release : 1e-4f), 0.0f, 1.0f);
                env = voice->peak * expf(-rel_norm * 3.8f);
            }

            voice->ph_fm = wrap_two_pi(voice->ph_fm + BIO_TWO_PI * voice->fm_hz * inv_sr);
            float fm_sig = sinf(voice->ph_fm) * voice->fm_depth * (0.4f + 0.9f * shimmer_mod);

            float pitch_scale = clampf(glow_hz / ((cfg_glow_hz > 1.0f) ? cfg_glow_hz : 260.0f), 0.5f, 2.2f);
            float f0_cur = clampf(voice->f0 * pitch_scale + fm_sig, 45.0f, 4500.0f);
            float f1_cur = clampf(voice->f1 * pitch_scale + fm_sig * 1.15f, 45.0f, 5500.0f);
            float f2_cur = clampf(voice->f2 * pitch_scale + fm_sig * 1.5f, 60.0f, 7500.0f);

            voice->ph0 = wrap_two_pi(voice->ph0 + BIO_TWO_PI * f0_cur * inv_sr);
            voice->ph1 = wrap_two_pi(voice->ph1 + BIO_TWO_PI * f1_cur * inv_sr);
            voice->ph2 = wrap_two_pi(voice->ph2 + BIO_TWO_PI * f2_cur * inv_sr);

            float cell = sinf(voice->ph0) * 0.65f
                       + sinf(voice->ph1) * (0.20f + 0.25f * shimmer_mod)
                       + sinf(voice->ph2) * (0.08f + 0.22f * shimmer_mod * (1.0f - 0.5f * frac));

            float lp_cut = clampf(f0_cur * (1.8f + shimmer_mod * 2.4f + drift_slow * 0.8f + inst->pulse_env * 0.9f), 140.0f, 5800.0f);
            float lp_a = clampf(1.0f - expf(-BIO_TWO_PI * lp_cut * inv_sr), 0.002f, 0.85f);
            voice->lp_state += lp_a * (cell - voice->lp_state);

            float sig = voice->lp_state * env;
            float pan_norm = clampf(0.5f + 0.5f * voice->pan, 0.0f, 1.0f);
            sum_l += sig * (1.0f - 0.75f * pan_norm);
            sum_r += sig * (0.25f + 0.75f * pan_norm);

            voice->age += inv_sr;
        }

        float bus_scale = (level_norm <= 0.01f) ? 0.0f : clampf(powf(level_norm, 0.72f) * 1.65f, 0.0f, 1.15f);
        float dry_l = sum_l * bus_scale;
        float dry_r = sum_r * bus_scale;

        inst->lfo_l = wrap_two_pi(inst->lfo_l + lfo_inc_l);
        inst->lfo_r = wrap_two_pi(inst->lfo_r + lfo_inc_r);

        float s_l2 = clampf(dly_l2_s + 0.014f * sinf(inst->lfo_l), 0.02f, 2.7f);
        float s_r2 = clampf(dly_r2_s + 0.018f * sinf(inst->lfo_r), 0.02f, 2.7f);

        uint32_t t_l1 = (uint32_t)clampf(dly_l1_s * (float)sr, 8.0f, max_dly);
        uint32_t t_r1 = (uint32_t)clampf(dly_r1_s * (float)sr, 8.0f, max_dly);
        uint32_t t_l2 = (uint32_t)clampf(s_l2 * (float)sr, 8.0f, max_dly);
        uint32_t t_r2 = (uint32_t)clampf(s_r2 * (float)sr, 8.0f, max_dly);

        float r1_l = inst->dly_l1[(inst->dly_idx + cap - t_l1) % cap];
        float r1_r = inst->dly_r1[(inst->dly_idx + cap - t_r1) % cap];
        float r2_l = inst->dly_l2[(inst->dly_idx + cap - t_l2) % cap];
        float r2_r = inst->dly_r2[(inst->dly_idx + cap - t_r2) % cap];

        inst->fb_lp_l += fb_lp_a_l * ((r1_l + r2_l * 0.65f) - inst->fb_lp_l);
        inst->fb_lp_r += fb_lp_a_r * ((r1_r + r2_r * 0.65f) - inst->fb_lp_r);

        inst->dly_l1[inst->dly_idx] = soft_clip(dry_l + inst->fb_lp_r * fb, 0.85f);
        inst->dly_r1[inst->dly_idx] = soft_clip(dry_r + inst->fb_lp_l * fb * 1.03f, 0.85f);
        inst->dly_l2[inst->dly_idx] = soft_clip(dry_l * 0.75f + inst->fb_lp_r * fb * 0.70f, 0.85f);
        inst->dly_r2[inst->dly_idx] = soft_clip(dry_r * 0.75f + inst->fb_lp_l * fb * 0.73f, 0.85f);
        inst->dly_idx = (inst->dly_idx + 1u) % cap;

        float wet_l = (r1_l + r2_l * 0.75f) * wet;
        float wet_r = (r1_r + r2_r * 0.75f) * wet * 1.03f;

        float width_n = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float mod_trim = clampf((1.0f + (drift_mod - cfg_drift) * 0.05f + (pulse_mod - cfg_pulse) * 0.04f) * (0.78f + 0.22f * shade_factor), 0.45f, 1.22f);
        float m_mix = (dry_l * dry + wet_l) * mod_trim;
        float s_mix = (dry_r * dry + wet_r) * mod_trim;
        float mid_s = 0.5f * (m_mix + s_mix);
        float side_s = 0.5f * (m_mix - s_mix) * (0.25f + 1.35f * width_n);
        float pre_l = mid_s + side_s;
        float pre_r = mid_s - side_s;

        float dc_r = expf(-BIO_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;

        out_l[i] = soft_clip(dc_l, 0.90f);
        out_r[i] = soft_clip(dc_r_val, 0.90f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bio_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bio_create,
    bio_destroy,
    bio_reset,
    bio_set_sample_rate,
    bio_get_io_spec,
    bio_get_param_count,
    bio_get_param_info,
    bio_set_param,
    bio_get_param,
    bio_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bio_api;
}
