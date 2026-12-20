#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define AIR_TWO_PI 6.28318530717958647692f
#define AIR_DEFAULT_SEED 1337ULL
#define AIR_MAX_DLY_SEC 3.2f
#define AIR_MAX_GUSTS 3u

typedef enum air_param_idx {
    PARAM_WIND_SPD = 0,
    PARAM_GUST_AMT,
    PARAM_RESO,
    PARAM_TONE_HZ,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} air_param_idx_t;

typedef struct air_gust_voice {
    int active;
    float age;
    float attack;
    float release;
    float peak;
    float pan;
    float f_start;
    float f_end;
    float lp_state;
    float bp_x1;
    float bp_x2;
    float bp_y1;
    float bp_y2;
} air_gust_voice_t;

typedef struct air_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float gust_phase;
    float gust_env;
    float air_drift_phase;
    float event_timer;
    float pause_timer;

    float bed_lp_l;
    float bed_lp_r;
    float bed_hp_l;
    float bed_hp_r;

    air_gust_voice_t gusts[AIR_MAX_GUSTS];

    float* dly_l1;
    float* dly_r1;
    float* dly_l2;
    float* dly_r2;
    uint32_t dly_cap;
    uint32_t dly_idx;

    float mod_lfo_l;
    float mod_lfo_r;
    float fb_lp_l;
    float fb_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} air_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "wind_spd", "Wind Spd", "",   "Air",    0.0f,    1.0f,   0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "gust_amt", "Gust Amt", "",   "Air",    0.0f,    1.0f,   0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "reso",     "Reso",     "",   "Filter", 0.0f,    1.0f,   0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "tone_hz",  "Tone Hz",  "Hz", "Filter", 120.0f, 2200.0f, 495.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",    "Space",    "",   "Space",  0.0f,    1.0f,   0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w", "Stereo W", "",   "Space",  0.0f,    1.0f,   0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",    "Level",    "",   "Output", 0.0f,    1.0f,   0.70f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, AIR_TWO_PI);
    if (x < 0.0f) x += AIR_TWO_PI;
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

static float rng01(air_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(air_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(air_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void air_spawn_gust(air_inst_t* inst,
                           float tone_hz,
                           float gust_norm,
                           float reso_norm,
                           float stereo_spread,
                           float level_norm,
                           float boost) {
    uint32_t slot = AIR_MAX_GUSTS;
    for (uint32_t g = 0u; g < AIR_MAX_GUSTS; ++g) {
        if (!inst->gusts[g].active) {
            slot = g;
            break;
        }
    }
    if (slot == AIR_MAX_GUSTS) {
        slot = 0u;
        for (uint32_t g = 1u; g < AIR_MAX_GUSTS; ++g) {
            if (inst->gusts[g].age > inst->gusts[slot].age) {
                slot = g;
            }
        }
    }

    air_gust_voice_t* v = &inst->gusts[slot];
    v->active = 1;
    v->age = 0.0f;
    v->attack = rng_range(inst, 0.28f, 0.85f);
    v->release = rng_range(inst, 0.95f, 2.25f);
    v->f_start = clampf(tone_hz * rng_range(inst, 0.55f, 1.45f) * (0.8f + 0.45f * gust_norm), 120.0f, 2200.0f);
    v->f_end = clampf(v->f_start * rng_range(inst, 0.6f, 1.5f), 100.0f, 2200.0f);
    v->peak = clampf(rng_range(inst, 0.14f, 0.30f) * (0.55f + 0.70f * level_norm) * boost, 0.02f, 0.42f);
    v->pan = clampf(rng_signed(inst) * stereo_spread, -0.96f, 0.96f);
    v->lp_state = 0.0f;
    v->bp_x1 = 0.0f;
    v->bp_x2 = 0.0f;
    v->bp_y1 = 0.0f;
    v->bp_y2 = 0.0f;
    (void)reso_norm;
}

static synaps_dsp_status_t air_realloc_delays(air_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)AIR_MAX_DLY_SEC) + 64u;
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

static void air_reset_state(air_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : AIR_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->gust_phase = 0.0f;
    inst->gust_env = 0.35f;
    inst->air_drift_phase = 0.25f;
    inst->event_timer = rng_range(inst, 0.5f, 1.3f);
    inst->pause_timer = 0.0f;

    inst->bed_lp_l = 0.0f;
    inst->bed_lp_r = 0.0f;
    inst->bed_hp_l = 0.0f;
    inst->bed_hp_r = 0.0f;

    for (uint32_t g = 0u; g < AIR_MAX_GUSTS; ++g) {
        memset(&inst->gusts[g], 0, sizeof(air_gust_voice_t));
    }

    inst->dly_idx = 0u;
    if (inst->dly_cap > 0u) {
        if (inst->dly_l1) memset(inst->dly_l1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r1) memset(inst->dly_r1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_l2) memset(inst->dly_l2, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r2) memset(inst->dly_r2, 0, (size_t)inst->dly_cap * sizeof(float));
    }

    inst->mod_lfo_l = 0.0f;
    inst->mod_lfo_r = 0.0f;
    inst->fb_lp_l = 0.0f;
    inst->fb_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t air_create(double sample_rate,
                                    uint32_t max_block_size,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    air_inst_t* inst = (air_inst_t*)calloc(1, sizeof(air_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (air_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    air_reset_state(inst, AIR_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void air_destroy(synaps_dsp_instance_t* instance) {
    air_inst_t* inst = (air_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l1);
    free(inst->dly_r1);
    free(inst->dly_l2);
    free(inst->dly_r2);
    free(inst);
}

static synaps_dsp_status_t air_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    air_reset_state((air_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t air_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    air_inst_t* inst = (air_inst_t*)instance;
    if (air_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    air_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void air_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const air_inst_t* inst = (const air_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t air_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t air_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t air_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    air_inst_t* inst = (air_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float air_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const air_inst_t* inst = (const air_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t air_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                air_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                air_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                air_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    air_inst_t* inst = (air_inst_t*)instance;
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

    float cfg_wind_spd = clampf(inst->params[PARAM_WIND_SPD], 0.0f, 1.0f);
    float cfg_gust_amt = clampf(inst->params[PARAM_GUST_AMT], 0.0f, 1.0f);
    float cfg_reso     = clampf(inst->params[PARAM_RESO], 0.0f, 1.0f);
    float cfg_tone_hz  = clampf(inst->params[PARAM_TONE_HZ], 120.0f, 2200.0f);
    float cfg_space    = clampf(inst->params[PARAM_SPACE], 0.0f, 1.0f);
    float cfg_stereo_w = clampf(inst->params[PARAM_STEREO_W], 0.0f, 1.0f);
    float cfg_level    = clampf(inst->params[PARAM_LEVEL], 0.0f, 1.0f);

    float gust_inc = AIR_TWO_PI * (0.09f + cfg_wind_spd * 0.55f) * block_sec;
    float drift_inc = AIR_TWO_PI * (0.035f + cfg_gust_amt * 0.12f) * block_sec;
    float gust_at_block_end = wrap_two_pi(inst->gust_phase + gust_inc);
    float gust_mod_blk = 0.5f + 0.5f * sinf(gust_at_block_end);

    if (inst->pause_timer > 0.0f) {
        inst->pause_timer -= block_sec;
        if (inst->pause_timer < 0.0f) inst->pause_timer = 0.0f;
    } else {
        float pace = clampf(0.55f + cfg_wind_spd * 0.75f + gust_mod_blk * cfg_gust_amt * 0.4f, 0.3f, 1.6f);
        inst->event_timer -= block_sec * pace;
        if (inst->event_timer <= 0.0f) {
            float spread = clampf(0.45f + cfg_stereo_w * 0.52f, 0.2f, 0.98f);
            air_spawn_gust(inst, cfg_tone_hz, cfg_gust_amt, cfg_reso, spread, cfg_level, 0.8f + 0.55f * inst->gust_env);
            if (rng01(inst) < 0.22f) {
                inst->pause_timer = rng_range(inst, 0.9f, 2.2f);
            }
            inst->event_timer = rng_range(inst, 0.9f, 2.4f);
        }
    }

    uint32_t cap = inst->dly_cap;
    float max_dly = (float)(cap - 16u);
    float dly_l1_s = clampf(0.30f + cfg_space * 0.55f, 0.02f, 2.8f);
    float dly_r1_s = clampf(0.54f + cfg_space * 0.78f, 0.02f, 2.8f);
    float dly_l2_s = clampf(0.86f + cfg_space * 1.05f, 0.02f, 2.8f);
    float dly_r2_s = clampf(1.22f + cfg_space * 1.35f, 0.02f, 2.8f);

    float fb = clampf(0.24f + cfg_space * 0.32f, 0.0f, 0.58f);
    float wet = clampf(0.28f + cfg_space * 0.35f, 0.0f, 0.65f);
    float dry = 1.0f - 0.15f * wet;

    float fb_lp_a_l = clampf(1.0f - expf(-AIR_TWO_PI * 1850.0f * inv_sr), 0.01f, 0.9f);
    float fb_lp_a_r = clampf(1.0f - expf(-AIR_TWO_PI * 2050.0f * inv_sr), 0.01f, 0.9f);
    float hp_a_l = clampf(1.0f - expf(-AIR_TWO_PI * 85.0f * inv_sr), 0.0005f, 0.15f);
    float hp_a_r = clampf(1.0f - expf(-AIR_TWO_PI * 95.0f * inv_sr), 0.0005f, 0.15f);
    float param_smooth_coeff = clampf(AIR_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float gust_decay = expf(-inv_sr * 1.15f);

    float lfo_inc_l = AIR_TWO_PI * 0.045f * inv_sr;
    float lfo_inc_r = AIR_TWO_PI * 0.031f * inv_sr;

    (void)drift_inc;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * param_smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float wind_spd   = clampf(inst->smooth[PARAM_WIND_SPD] + cv0 * 0.25f, 0.0f, 1.0f);
        float gust_amt   = clampf(inst->smooth[PARAM_GUST_AMT] + cv1 * 0.25f, 0.0f, 1.0f);
        float reso       = clampf(inst->smooth[PARAM_RESO]     + cv2 * 0.20f, 0.0f, 1.0f);
        float tone_hz    = clampf(inst->smooth[PARAM_TONE_HZ] * powf(2.0f, clampf(cv0 * 0.25f, -0.5f, 0.5f)), 120.0f, 2200.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL]    + cv3 * 0.05f, 0.0f, 1.0f);

        float spd_delta = wind_spd - cfg_wind_spd;
        float gust_delta = gust_amt - cfg_gust_amt;
        float reso_delta = reso - cfg_reso;

        inst->gust_phase = wrap_two_pi(inst->gust_phase + AIR_TWO_PI * (0.09f + wind_spd * 0.55f) * inv_sr);
        inst->air_drift_phase = wrap_two_pi(inst->air_drift_phase + AIR_TWO_PI * (0.035f + gust_amt * 0.12f) * inv_sr);
        inst->gust_env *= gust_decay;

        float air_slow = 0.5f + 0.5f * sinf(inst->air_drift_phase);
        float gust_mod = 0.5f + 0.5f * sinf(inst->gust_phase);
        float gust_mod_r = 0.5f + 0.5f * cosf(inst->gust_phase * 0.8f);

        float cut_l = clampf(tone_hz * (0.55f + 0.65f * gust_mod * gust_amt + 0.22f * air_slow + 0.30f * inst->gust_env), 160.0f, 2200.0f);
        float cut_r = clampf(tone_hz * (0.65f + 0.65f * gust_mod_r * gust_amt + 0.30f * inst->gust_env), 180.0f, 2400.0f);
        float lp_a_l = clampf(1.0f - expf(-AIR_TWO_PI * cut_l * inv_sr), 0.002f, 0.75f);
        float lp_a_r = clampf(1.0f - expf(-AIR_TWO_PI * cut_r * inv_sr), 0.002f, 0.75f);

        float n_l = rng_signed(inst);
        float n_r = rng_signed(inst);

        inst->bed_lp_l += lp_a_l * (n_l - inst->bed_lp_l);
        inst->bed_lp_r += lp_a_r * (n_r - inst->bed_lp_r);
        inst->bed_hp_l += hp_a_l * (inst->bed_lp_l - inst->bed_hp_l);
        inst->bed_hp_r += hp_a_r * (inst->bed_lp_r - inst->bed_hp_r);

        float bed_vol = clampf((0.28f + wind_spd * 0.72f + gust_mod * gust_amt * 0.24f) * (0.25f + 1.10f * level_norm), 0.02f, 1.15f);
        float bed_l = (inst->bed_lp_l - inst->bed_hp_l) * bed_vol;
        float bed_r = (inst->bed_lp_r - inst->bed_hp_r) * bed_vol * (0.90f + 0.20f * cfg_stereo_w);

        float gust_l = 0.0f;
        float gust_r = 0.0f;
        for (uint32_t g = 0u; g < AIR_MAX_GUSTS; ++g) {
            air_gust_voice_t* v = &inst->gusts[g];
            if (!v->active) continue;

            float total_dur = v->attack + v->release;
            if (v->age >= total_dur) {
                v->active = 0;
                continue;
            }

            float frac = clampf(v->age / ((total_dur > 1e-4f) ? total_dur : 1e-4f), 0.0f, 1.0f);
            float env = 0.0f;
            if (v->age < v->attack) {
                env = v->peak * clampf(v->age / ((v->attack > 1e-4f) ? v->attack : 1e-4f), 0.0f, 1.0f);
            } else {
                float rel_t = v->age - v->attack;
                float rel_norm = clampf(rel_t / ((v->release > 1e-4f) ? v->release : 1e-4f), 0.0f, 1.0f);
                env = v->peak * expf(-rel_norm * 4.5f);
            }

            float f_cur = v->f_start * powf(v->f_end / ((v->f_start > 1.0f) ? v->f_start : 1.0f), frac);
            f_cur = clampf(f_cur, 90.0f, 2400.0f);
            float q_cur = clampf(0.65f + reso * 1.85f, 0.6f, 2.6f);

            double w0 = (double)AIR_TWO_PI * (double)f_cur / sr;
            double cos_w = cos(w0);
            double sin_w = sin(w0);
            double alpha = sin_w / (2.0 * (double)q_cur);
            double a0 = 1.0 + alpha;
            float b0 = (float)(alpha / a0);
            float b2 = (float)(-alpha / a0);
            float a1 = (float)((-2.0 * cos_w) / a0);
            float a2 = (float)((1.0 - alpha) / a0);

            float gs = rng_signed(inst);
            float bp_y = b0 * gs + b2 * v->bp_x2 - a1 * v->bp_y1 - a2 * v->bp_y2;
            v->bp_x2 = v->bp_x1;
            v->bp_x1 = gs;
            v->bp_y2 = v->bp_y1;
            v->bp_y1 = isfinite(bp_y) ? bp_y : 0.0f;

            float glp_cut = clampf(f_cur * (2.0f - 0.4f * frac), 180.0f, 2800.0f);
            float glp_a = clampf(1.0f - expf(-AIR_TWO_PI * glp_cut * inv_sr), 0.003f, 0.8f);
            v->lp_state += glp_a * (v->bp_y1 - v->lp_state);

            float sig = v->lp_state * env * 2.2f;
            float pan_norm = clampf(0.5f + 0.5f * v->pan, 0.0f, 1.0f);
            gust_l += sig * (1.0f - 0.75f * pan_norm);
            gust_r += sig * (0.25f + 0.75f * pan_norm);

            v->age += inv_sr;
        }

        float sway = 0.12f * sinf(inst->gust_phase * 0.5f);
        float pan_l = clampf(-0.55f - cfg_stereo_w * 0.42f + sway, -0.98f, -0.35f);
        float pan_r = clampf( 0.55f + cfg_stereo_w * 0.42f + sway,  0.35f,  0.98f);
        float wl = clampf(0.5f + 0.5f * pan_l, 0.0f, 1.0f);
        float wr = clampf(0.5f + 0.5f * pan_r, 0.0f, 1.0f);

        float dry_l = bed_l * (1.0f - 0.35f * wl) + gust_l * 0.65f;
        float dry_r = bed_r * (1.0f - 0.35f * (1.0f - wr)) + gust_r * 0.65f;

        inst->mod_lfo_l = wrap_two_pi(inst->mod_lfo_l + lfo_inc_l);
        inst->mod_lfo_r = wrap_two_pi(inst->mod_lfo_r + lfo_inc_r);

        float s_l1 = clampf(dly_l1_s + 0.02f * sinf(inst->gust_phase), 0.02f, 2.8f);
        float s_r1 = clampf(dly_r1_s - 0.02f * sinf(inst->gust_phase * 0.7f), 0.02f, 2.8f);
        float s_l2 = clampf(dly_l2_s + 0.014f * sinf(inst->mod_lfo_l), 0.02f, 2.8f);
        float s_r2 = clampf(dly_r2_s + 0.018f * sinf(inst->mod_lfo_r), 0.02f, 2.8f);

        uint32_t t_l1 = (uint32_t)clampf(s_l1 * (float)sr, 8.0f, max_dly);
        uint32_t t_r1 = (uint32_t)clampf(s_r1 * (float)sr, 8.0f, max_dly);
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

        float mix_l = dry_l * dry + wet_l;
        float mix_r = dry_r * dry + wet_r;

        float dc_r = expf(-AIR_TWO_PI * 20.0f * inv_sr);
        float dc_l = mix_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = mix_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = mix_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = mix_r;
        inst->dc_y_r = dc_r_val;

        float mod_trim = clampf(1.0f + spd_delta * 0.08f + gust_delta * 0.06f + reso_delta * 0.05f, 0.75f, 1.25f);
        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.72f) * 1.25f * mod_trim);

        out_l[i] = soft_clip(dc_l * out_gain, 0.90f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.90f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_air_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    air_create,
    air_destroy,
    air_reset,
    air_set_sample_rate,
    air_get_io_spec,
    air_get_param_count,
    air_get_param_info,
    air_set_param,
    air_get_param,
    air_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_air_api;
}
