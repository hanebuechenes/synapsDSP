#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ATOM_TWO_PI 6.28318530717958647692f
#define ATOM_DEFAULT_SEED 1337ULL
#define ATOM_MAX_DLY_SEC 3.0f
#define ATOM_MAX_VOICES 8u

typedef enum atom_param_idx {
    PARAM_WORLD = 0,
    PARAM_FLUX,
    PARAM_CAR_HZ,
    PARAM_FM_IDX,
    PARAM_DECAY,
    PARAM_CHAOS,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} atom_param_idx_t;

typedef enum atom_voice_kind {
    VOICE_ORBITAL = 0,
    VOICE_PUFF = 1
} atom_voice_kind_t;

typedef struct atom_voice {
    int active;
    atom_voice_kind_t kind;
    int world_idx;
    float age;
    float attack;
    float release;
    float peak;
    float pan;

    float f_car_start;
    float f_car_end;
    float f_mod_start;
    float f_mod_end;
    float mod_amt_start;
    float f_center_start;
    float f_center_end;
    float q_val;
    float sub_gain;

    float ph_car;
    float ph_sub;
    float ph_mod;
    float lp_state;
    float bp_x1;
    float bp_x2;
    float bp_y1;
    float bp_y2;
} atom_voice_t;

typedef struct atom_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float pulse_env;
    float event_timer;
    float pause_timer;

    atom_voice_t voices[ATOM_MAX_VOICES];

    float* dly_l1;
    float* dly_r1;
    float* dly_l2;
    float* dly_r2;
    float* chr_l;
    float* chr_r;
    uint32_t dly_cap;
    uint32_t chr_cap;
    uint32_t dly_idx;

    float lfo_l;
    float lfo_r;
    float fb_lp_l;
    float fb_lp_r;
    float post_lp_l;
    float post_lp_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;
} atom_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "world",    "World",    "",   "Core",   0.0f,   3.0f,    0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "flux",     "Flux",     "",   "Core",   0.0f,   1.0f,    0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "car_hz",   "Car Hz",   "Hz", "Core",   55.0f, 1200.0f, 220.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "fm_idx",   "FM Idx",   "",   "Shell",  0.0f,   1.0f,    0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "decay",    "Decay",    "",   "Shell",  0.0f,   1.0f,    0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "chaos",    "Chaos",    "",   "Shell",  0.0f,   1.0f,    0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "space",    "Space",    "",   "Space",  0.0f,   1.0f,    0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "stereo_w", "Stereo W", "",   "Space",  0.0f,   1.0f,    0.78f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "level",    "Level",    "",   "Output", 0.0f,   1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, ATOM_TWO_PI);
    if (x < 0.0f) x += ATOM_TWO_PI;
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

static float soft_drive(float x, float amt) {
    float k = 1.0f + clampf(amt, 0.0f, 1.0f) * 5.5f;
    float norm = tanhf(k);
    if (norm <= 1e-5f) return x;
    return tanhf(k * clampf(x, -1.5f, 1.5f)) / norm;
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(atom_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(atom_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(atom_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static uint32_t count_active_voices(const atom_inst_t* inst) {
    uint32_t c = 0u;
    for (uint32_t v = 0u; v < ATOM_MAX_VOICES; ++v) {
        if (inst->voices[v].active) c++;
    }
    return c;
}

static uint32_t pick_voice_slot(const atom_inst_t* inst) {
    for (uint32_t v = 0u; v < ATOM_MAX_VOICES; ++v) {
        if (!inst->voices[v].active) return v;
    }
    uint32_t oldest = 0u;
    for (uint32_t v = 1u; v < ATOM_MAX_VOICES; ++v) {
        if (inst->voices[v].age > inst->voices[oldest].age) {
            oldest = v;
        }
    }
    return oldest;
}

static void atom_spawn_orbital(atom_inst_t* inst,
                               int world_idx,
                               float car_hz,
                               float fm_norm,
                               float decay_norm,
                               float stereo_spread,
                               float level_norm,
                               float chaos_norm,
                               float boost) {
    uint32_t slot = pick_voice_slot(inst);
    atom_voice_t* v = &inst->voices[slot];

    static const float lattice_ratios[5] = { 1.0f, 1.414f, 1.732f, 2.236f, 2.828f };
    static const float plasma_ratios[4]  = { 0.5f, 1.0f, 1.5f, 2.0f };
    static const float orbit_ratios[5]   = { 1.0f, 1.25f, 1.5f, 2.0f, 2.5f };

    static const float lattice_mods[4]   = { 1.414f, 2.236f, 3.162f, 1.732f };
    static const float plasma_mods[4]    = { 0.5f, 1.0f, 2.0f, 3.0f };

    float ratio = 1.0f;
    float mod_mult = 1.25f;
    if (world_idx == 3) {
        ratio = lattice_ratios[(uint32_t)(rng01(inst) * 5.0f) % 5u];
        mod_mult = lattice_mods[(uint32_t)(rng01(inst) * 4.0f) % 4u];
    } else if (world_idx == 2) {
        ratio = plasma_ratios[(uint32_t)(rng01(inst) * 4.0f) % 4u];
        mod_mult = plasma_mods[(uint32_t)(rng01(inst) * 4.0f) % 4u];
    } else {
        ratio = orbit_ratios[(uint32_t)(rng01(inst) * 5.0f) % 5u];
        mod_mult = 1.25f + rng_range(inst, -0.2f, 0.5f) + fm_norm * 1.4f;
    }

    float f_car = clampf(car_hz * ratio * rng_range(inst, 0.85f, 1.18f), 55.0f, 1600.0f);
    float f_mod = clampf(f_car * mod_mult, 70.0f, 3200.0f);
    float detune_cents = rng_signed(inst) * (8.0f + chaos_norm * 32.0f);
    float detune_ratio = powf(2.0f, detune_cents / 1200.0f);

    uint32_t active_n = count_active_voices(inst);
    float poly_scale = 1.0f / sqrtf((float)((active_n > 1u) ? active_n : 1u));

    memset(v, 0, sizeof(*v));
    v->active = 1;
    v->kind = VOICE_ORBITAL;
    v->world_idx = world_idx;
    v->age = 0.0f;
    v->attack = rng_range(inst, 0.012f, (world_idx == 2) ? 0.24f : 0.14f);
    v->release = clampf(0.18f + decay_norm * 1.55f + rng_range(inst, 0.04f, 0.5f), 0.16f, 2.4f);
    v->f_car_start = f_car * detune_ratio;
    v->f_car_end = clampf(f_car * detune_ratio * rng_range(inst, 0.78f, 1.16f), 50.0f, 1600.0f);
    v->f_mod_start = f_mod;
    v->f_mod_end = clampf(f_mod * rng_range(inst, 0.7f, 1.25f), 65.0f, 3000.0f);
    v->mod_amt_start = clampf(f_car * (0.2f + fm_norm * ((world_idx == 3) ? 3.2f : 2.1f)), 12.0f, 2000.0f);
    v->f_center_start = clampf(f_car * (1.7f + fm_norm * 2.6f), 160.0f, 3600.0f);
    v->f_center_end = clampf(f_car * 0.8f + 85.0f, 100.0f, 1800.0f);
    v->q_val = clampf(((world_idx == 3) ? 2.2f : 0.8f) + fm_norm * 1.6f, 0.6f, 4.0f);
    v->sub_gain = (world_idx == 2) ? 0.45f : 0.20f;
    v->peak = clampf(rng_range(inst, 0.11f, 0.28f) * (0.50f + 0.75f * level_norm) * boost * poly_scale * 1.35f, 0.015f, 0.40f);
    v->pan = clampf(rng_signed(inst) * stereo_spread, -0.96f, 0.96f);
    v->ph_car = wrap_two_pi(rng_range(inst, 0.0f, ATOM_TWO_PI));
    v->ph_sub = wrap_two_pi(rng_range(inst, 0.0f, ATOM_TWO_PI));
    v->ph_mod = wrap_two_pi(rng_range(inst, 0.0f, ATOM_TWO_PI));
}

static void atom_spawn_puff(atom_inst_t* inst,
                            int world_idx,
                            float car_hz,
                            float decay_norm,
                            float stereo_spread,
                            float level_norm,
                            float boost) {
    uint32_t slot = pick_voice_slot(inst);
    atom_voice_t* v = &inst->voices[slot];

    float f_center = clampf(car_hz * rng_range(inst, (world_idx == 1) ? 1.4f : 1.0f, 3.2f), 180.0f, 3600.0f);
    uint32_t active_n = count_active_voices(inst);
    float poly_scale = 1.0f / sqrtf((float)((active_n > 1u) ? active_n : 1u));

    memset(v, 0, sizeof(*v));
    v->active = 1;
    v->kind = VOICE_PUFF;
    v->world_idx = world_idx;
    v->age = 0.0f;
    v->attack = rng_range(inst, 0.008f, (world_idx == 2) ? 0.14f : 0.07f);
    v->release = clampf(0.12f + decay_norm * 1.0f + rng_range(inst, 0.03f, 0.35f), 0.12f, 1.6f);
    v->f_center_start = f_center;
    v->f_center_end = clampf(f_center * rng_range(inst, 0.6f, 1.4f), 140.0f, 3200.0f);
    v->q_val = clampf(((world_idx == 1) ? 1.8f : 0.85f) + rng_range(inst, 0.1f, 1.4f), 0.65f, 3.2f);
    v->peak = clampf(rng_range(inst, 0.09f, 0.24f) * (0.50f + 0.75f * level_norm) * boost * poly_scale * 1.3f, 0.015f, 0.36f);
    v->pan = clampf(rng_signed(inst) * stereo_spread, -0.96f, 0.96f);
}

static void atom_trigger_pulse_burst(atom_inst_t* inst,
                                    int world_idx,
                                    float car_hz,
                                    float fm_norm,
                                    float decay_norm,
                                    float stereo_spread,
                                    float level_norm,
                                    float chaos_norm,
                                    float boost_scale) {
    inst->pause_timer = 0.0f;
    inst->pulse_env = 1.0f;

    atom_spawn_orbital(inst, world_idx, car_hz, fm_norm, decay_norm, stereo_spread, level_norm, chaos_norm, boost_scale * 0.92f);
    atom_spawn_orbital(inst, world_idx, car_hz * 1.25f, fm_norm, decay_norm, stereo_spread, level_norm, chaos_norm, boost_scale * 0.85f);
    if (world_idx == 0) {
        atom_spawn_orbital(inst, world_idx, car_hz * 1.5f, fm_norm, decay_norm, stereo_spread, level_norm, chaos_norm, boost_scale * 0.80f);
    }
    atom_spawn_puff(inst, world_idx, car_hz * 1.4f, decay_norm, stereo_spread, level_norm, boost_scale * 0.9f);
}

static synaps_dsp_status_t atom_realloc_buffers(atom_inst_t* inst, double sr) {
    uint32_t dly_cap = (uint32_t)(sr * (double)ATOM_MAX_DLY_SEC) + 64u;
    if (dly_cap < 32768u) dly_cap = 32768u;
    uint32_t chr_cap = (uint32_t)(sr * 0.12) + 32u;
    if (chr_cap < 2048u) chr_cap = 2048u;

    float* l1 = (float*)calloc((size_t)dly_cap, sizeof(float));
    float* r1 = (float*)calloc((size_t)dly_cap, sizeof(float));
    float* l2 = (float*)calloc((size_t)dly_cap, sizeof(float));
    float* r2 = (float*)calloc((size_t)dly_cap, sizeof(float));
    float* cl = (float*)calloc((size_t)chr_cap, sizeof(float));
    float* cr = (float*)calloc((size_t)chr_cap, sizeof(float));
    if (!l1 || !r1 || !l2 || !r2 || !cl || !cr) {
        free(l1); free(r1); free(l2); free(r2); free(cl); free(cr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->dly_l1);
    free(inst->dly_r1);
    free(inst->dly_l2);
    free(inst->dly_r2);
    free(inst->chr_l);
    free(inst->chr_r);
    inst->dly_l1 = l1;
    inst->dly_r1 = r1;
    inst->dly_l2 = l2;
    inst->dly_r2 = r2;
    inst->chr_l = cl;
    inst->chr_r = cr;
    inst->dly_cap = dly_cap;
    inst->chr_cap = chr_cap;
    inst->dly_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void atom_reset_state(atom_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : ATOM_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pulse_env = 0.25f;
    inst->event_timer = rng_range(inst, 0.25f, 0.85f);
    inst->pause_timer = 0.0f;

    for (uint32_t v = 0u; v < ATOM_MAX_VOICES; ++v) {
        memset(&inst->voices[v], 0, sizeof(atom_voice_t));
    }

    inst->dly_idx = 0u;
    if (inst->dly_cap > 0u) {
        if (inst->dly_l1) memset(inst->dly_l1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r1) memset(inst->dly_r1, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_l2) memset(inst->dly_l2, 0, (size_t)inst->dly_cap * sizeof(float));
        if (inst->dly_r2) memset(inst->dly_r2, 0, (size_t)inst->dly_cap * sizeof(float));
    }
    if (inst->chr_cap > 0u) {
        if (inst->chr_l) memset(inst->chr_l, 0, (size_t)inst->chr_cap * sizeof(float));
        if (inst->chr_r) memset(inst->chr_r, 0, (size_t)inst->chr_cap * sizeof(float));
    }

    inst->lfo_l = 0.0f;
    inst->lfo_r = 0.0f;
    inst->fb_lp_l = 0.0f;
    inst->fb_lp_r = 0.0f;
    inst->post_lp_l = 0.0f;
    inst->post_lp_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    int w0 = ((int)llroundf(clampf(inst->params[PARAM_WORLD], 0.0f, 3.0f)) % 4 + 4) % 4;
    atom_trigger_pulse_burst(inst, w0, inst->params[PARAM_CAR_HZ], inst->params[PARAM_FM_IDX],
                             inst->params[PARAM_DECAY], 0.85f, inst->params[PARAM_LEVEL],
                             inst->params[PARAM_CHAOS], 1.15f);
}

static synaps_dsp_status_t atom_create(double sample_rate,
                                     uint32_t max_block_size,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    atom_inst_t* inst = (atom_inst_t*)calloc(1, sizeof(atom_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (atom_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    atom_reset_state(inst, ATOM_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void atom_destroy(synaps_dsp_instance_t* instance) {
    atom_inst_t* inst = (atom_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l1);
    free(inst->dly_r1);
    free(inst->dly_l2);
    free(inst->dly_r2);
    free(inst->chr_l);
    free(inst->chr_r);
    free(inst);
}

static synaps_dsp_status_t atom_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    atom_reset_state((atom_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t atom_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    atom_inst_t* inst = (atom_inst_t*)instance;
    if (atom_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    atom_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void atom_get_io_spec(const synaps_dsp_instance_t* instance,
                            synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const atom_inst_t* inst = (const atom_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t atom_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t atom_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t atom_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    atom_inst_t* inst = (atom_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float atom_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const atom_inst_t* inst = (const atom_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t atom_process(synaps_dsp_instance_t* instance,
                                      const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                atom_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                atom_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                atom_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    atom_inst_t* inst = (atom_inst_t*)instance;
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

    float cfg_flux     = clampf(inst->params[PARAM_FLUX], 0.0f, 1.0f);
    float cfg_car_hz   = clampf(inst->params[PARAM_CAR_HZ], 55.0f, 1200.0f);
    float cfg_fm_idx   = clampf(inst->params[PARAM_FM_IDX], 0.0f, 1.0f);
    float cfg_decay    = clampf(inst->params[PARAM_DECAY], 0.0f, 1.0f);
    float cfg_space    = clampf(inst->params[PARAM_SPACE], 0.0f, 1.0f);
    float cfg_stereo_w = clampf(inst->params[PARAM_STEREO_W], 0.0f, 1.0f);
    float cfg_level    = clampf(inst->params[PARAM_LEVEL], 0.0f, 1.0f);
    float cfg_chaos    = clampf(inst->params[PARAM_CHAOS], 0.0f, 1.0f);
    int world_idx      = ((int)llroundf(clampf(inst->params[PARAM_WORLD], 0.0f, 3.0f)) % 4 + 4) % 4;

    if (inst->pause_timer > 0.0f) {
        inst->pause_timer -= block_sec;
        if (inst->pause_timer < 0.0f) inst->pause_timer = 0.0f;
    } else {
        float rate_hz = clampf(0.45f + cfg_flux * 4.4f, 0.3f, 5.5f);
        inst->event_timer -= block_sec * rate_hz;
        if (inst->event_timer <= 0.0f) {
            inst->pulse_env = (inst->pulse_env > 0.85f) ? inst->pulse_env : 0.85f;
            float spread = clampf(0.45f + cfg_stereo_w * 0.52f, 0.2f, 0.98f);
            float r = rng01(inst);
            uint32_t v_cnt = (world_idx == 0) ? ((r < 0.45f) ? 2u : 1u) : ((r < 0.35f) ? 2u : 1u);
            float puff_thresh = (world_idx == 1) ? 0.45f : 0.65f;

            if (r < puff_thresh) {
                for (uint32_t v = 0u; v < v_cnt; ++v) {
                    atom_spawn_orbital(inst, world_idx, cfg_car_hz, cfg_fm_idx, cfg_decay,
                                       spread, cfg_level, cfg_chaos, 0.82f + 0.32f * inst->pulse_env);
                }
            } else {
                atom_spawn_puff(inst, world_idx, cfg_car_hz, cfg_decay, spread, cfg_level, 0.82f + 0.32f * inst->pulse_env);
                if (world_idx == 1 && rng01(inst) < 0.55f) {
                    atom_spawn_orbital(inst, world_idx, cfg_car_hz * 1.5f, cfg_fm_idx, cfg_decay * 0.6f,
                                       spread, cfg_level, cfg_chaos, 0.75f);
                }
            }

            float pause_prob = clampf(0.18f - cfg_chaos * 0.10f, 0.05f, 0.22f);
            if (rng01(inst) < pause_prob) {
                inst->pause_timer = rng_range(inst, 0.30f, 1.05f);
            }
            inst->event_timer = rng_range(inst, 0.45f, 1.45f);
        }
    }

    uint32_t dly_cap = inst->dly_cap;
    float max_dly = (float)(dly_cap - 16u);
    float dly_l1_s = clampf(0.24f + cfg_space * 0.54f, 0.02f, 2.7f);
    float dly_r1_s = clampf(0.46f + cfg_space * 0.76f, 0.02f, 2.7f);
    float dly_l2_s = clampf(0.80f + cfg_space * 1.00f, 0.02f, 2.7f);
    float dly_r2_s = clampf(1.14f + cfg_space * 1.30f, 0.02f, 2.7f);

    float fb = clampf(0.24f + cfg_space * 0.34f, 0.0f, 0.60f);
    float wet = clampf(0.28f + cfg_space * 0.36f, 0.0f, 0.65f);
    float dry = 1.0f - 0.15f * wet;
    float chr_mix = clampf(0.12f + cfg_stereo_w * 0.26f, 0.05f, 0.42f);
    float drive_amt = (world_idx == 2) ? clampf(0.35f + cfg_fm_idx * 0.45f, 0.1f, 0.85f)
                                     : clampf(0.12f + cfg_fm_idx * 0.25f, 0.05f, 0.55f);

    float fb_lp_a_l = clampf(1.0f - expf(-ATOM_TWO_PI * 2200.0f * inv_sr), 0.01f, 0.92f);
    float fb_lp_a_r = clampf(1.0f - expf(-ATOM_TWO_PI * 2400.0f * inv_sr), 0.01f, 0.92f);
    float param_smooth_coeff = clampf(ATOM_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);

    float lfo_inc_l = ATOM_TWO_PI * 0.053f * inv_sr;
    float lfo_inc_r = ATOM_TWO_PI * 0.037f * inv_sr;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * param_smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float flux_mod   = clampf(inst->smooth[PARAM_FLUX] + cv0 * 0.25f, 0.0f, 1.0f);
        float car_hz     = clampf(inst->smooth[PARAM_CAR_HZ] * powf(2.0f, clampf(cv1 * 0.35f, -0.7f, 0.7f)), 55.0f, 1400.0f);
        float fm_mod     = clampf(inst->smooth[PARAM_FM_IDX] + cv2 * 0.25f, 0.0f, 1.0f);
        float decay_mod  = clampf(inst->smooth[PARAM_DECAY] + cv3 * 0.20f, 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL] + cv3 * 0.04f, 0.0f, 1.0f);

        float pulse_decay = expf(-inv_sr * (1.8f + (1.0f - decay_mod) * 4.2f));
        inst->pulse_env *= pulse_decay;

        if (inst->pause_timer > 0.0f) {
            inst->pause_timer -= inv_sr;
            if (inst->pause_timer < 0.0f) inst->pause_timer = 0.0f;
        } else {
            float rate_hz = clampf(0.35f + flux_mod * 3.8f, 0.25f, 4.8f);
            inst->event_timer -= inv_sr * rate_hz;
            if (inst->event_timer <= 0.0f) {
                float stereo_spread = clampf(0.45f + clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f) * 0.52f, 0.20f, 0.98f);
                float chaos_norm = clampf(inst->smooth[PARAM_CHAOS], 0.0f, 1.0f);
                inst->pulse_env = fmaxf(inst->pulse_env, 0.85f);
                if (rng_range(inst, 0.0f, 1.0f) < 0.62f) {
                    atom_spawn_orbital(inst, world_idx, car_hz, fm_mod, decay_mod, stereo_spread, level_norm, chaos_norm, 0.85f + 0.30f * inst->pulse_env);
                } else {
                    atom_spawn_puff(inst, world_idx, car_hz * 1.25f, decay_mod, stereo_spread, level_norm, 0.85f + 0.30f * inst->pulse_env);
                }
                if (rng_range(inst, 0.0f, 1.0f) < 0.20f) {
                    inst->pause_timer = rng_range(inst, 0.45f, 1.40f);
                }
                inst->event_timer = rng_range(inst, 0.55f, 1.65f);
            }
        }

        float v_sum_l = 0.0f;
        float v_sum_r = 0.0f;

        for (uint32_t v = 0u; v < ATOM_MAX_VOICES; ++v) {
            atom_voice_t* voice = &inst->voices[v];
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
                env = voice->peak * expf(-rel_norm * 4.2f);
            }

            float sig = 0.0f;
            if (voice->kind == VOICE_ORBITAL) {
                float f_c = voice->f_car_start * powf(voice->f_car_end / ((voice->f_car_start > 1.0f) ? voice->f_car_start : 1.0f), frac);
                float f_m = voice->f_mod_start * powf(voice->f_mod_end / ((voice->f_mod_start > 1.0f) ? voice->f_mod_start : 1.0f), frac);
                float mod_dev = voice->mod_amt_start * (0.4f + 0.8f * fm_mod) * expf(-frac * 3.0f);

                voice->ph_mod = wrap_two_pi(voice->ph_mod + ATOM_TWO_PI * clampf(f_m, 20.0f, 8000.0f) * inv_sr);
                float mod_sig = (voice->world_idx == 3)
                    ? (1.0f - fabsf(fmodf(voice->ph_mod, ATOM_TWO_PI) / (float)M_PI - 1.0f)) * 2.0f - 1.0f
                    : sinf(voice->ph_mod);

                float inst_f = clampf(f_c + mod_sig * mod_dev, 25.0f, 9500.0f);
                voice->ph_car = wrap_two_pi(voice->ph_car + ATOM_TWO_PI * inst_f * inv_sr);
                voice->ph_sub = wrap_two_pi(voice->ph_sub + ATOM_TWO_PI * clampf(f_c * 0.5f, 20.0f, 4500.0f) * inv_sr);

                float car_wave = 0.0f;
                if (voice->world_idx == 2) {
                    car_wave = (voice->ph_car / (float)M_PI) - 1.0f;
                } else {
                    car_wave = sinf(voice->ph_car);
                }
                float sub_wave = sinf(voice->ph_sub) * voice->sub_gain;
                float raw_v = car_wave + sub_wave;

                float cut = clampf(voice->f_center_start + (voice->f_center_end - voice->f_center_start) * frac, 90.0f, 5200.0f);
                float lp_a = clampf(1.0f - expf(-ATOM_TWO_PI * cut * inv_sr), 0.002f, 0.85f);
                voice->lp_state += lp_a * (raw_v - voice->lp_state);
                sig = voice->lp_state * env;
            } else {
                float f_ctr = clampf(voice->f_center_start + (voice->f_center_end - voice->f_center_start) * frac, 120.0f, 4800.0f);
                double w0 = (double)ATOM_TWO_PI * (double)f_ctr / sr;
                double cos_w = cos(w0);
                double sin_w = sin(w0);
                double alpha = sin_w / (2.0 * (double)voice->q_val);
                double a0 = 1.0 + alpha;
                float b0 = (float)(alpha / a0);
                float b2 = (float)(-alpha / a0);
                float a1 = (float)((-2.0 * cos_w) / a0);
                float a2 = (float)((1.0 - alpha) / a0);

                float ns = rng_signed(inst);
                float bp_y = b0 * ns + b2 * voice->bp_x2 - a1 * voice->bp_y1 - a2 * voice->bp_y2;
                voice->bp_x2 = voice->bp_x1;
                voice->bp_x1 = ns;
                voice->bp_y2 = voice->bp_y1;
                voice->bp_y1 = isfinite(bp_y) ? bp_y : 0.0f;
                sig = voice->bp_y1 * env * 1.9f;
            }

            float pan_norm = clampf(0.5f + 0.5f * voice->pan, 0.0f, 1.0f);
            v_sum_l += sig * (1.0f - 0.75f * pan_norm);
            v_sum_r += sig * (0.25f + 0.75f * pan_norm);

            voice->age += inv_sr;
        }

        float bus_scale = (level_norm <= 0.01f) ? 0.0f : clampf(powf(level_norm, 0.72f) * 1.65f, 0.0f, 1.15f);
        float dry_l = soft_drive(v_sum_l * bus_scale, drive_amt);
        float dry_r = soft_drive(v_sum_r * bus_scale, drive_amt);

        float post_cut = clampf(1200.0f + level_norm * 3800.0f + fm_mod * 1400.0f + inst->pulse_env * 2200.0f, 700.0f, 9200.0f);
        float post_a = clampf(1.0f - expf(-ATOM_TWO_PI * post_cut * inv_sr), 0.01f, 0.95f);
        inst->post_lp_l += post_a * (dry_l - inst->post_lp_l);
        inst->post_lp_r += post_a * (dry_r - inst->post_lp_r);

        inst->lfo_l = wrap_two_pi(inst->lfo_l + lfo_inc_l);
        inst->lfo_r = wrap_two_pi(inst->lfo_r + lfo_inc_r);

        uint32_t chr_idx = inst->dly_idx % inst->chr_cap;
        inst->chr_l[chr_idx] = dry_l;
        inst->chr_r[chr_idx] = dry_r;
        float chr_tap_l = clampf((0.019f + 0.004f * sinf(inst->lfo_l)) * (float)sr, 8.0f, (float)(inst->chr_cap - 4u));
        float chr_tap_r = clampf((0.027f + 0.005f * sinf(inst->lfo_r)) * (float)sr, 8.0f, (float)(inst->chr_cap - 4u));
        float c_out_l = inst->chr_l[(chr_idx + inst->chr_cap - (uint32_t)chr_tap_l) % inst->chr_cap];
        float c_out_r = inst->chr_r[(chr_idx + inst->chr_cap - (uint32_t)chr_tap_r) % inst->chr_cap];

        float s_l2 = clampf(dly_l2_s + 0.014f * sinf(inst->lfo_l), 0.02f, 2.7f);
        float s_r2 = clampf(dly_r2_s + 0.018f * sinf(inst->lfo_r), 0.02f, 2.7f);

        uint32_t t_l1 = (uint32_t)clampf(dly_l1_s * (float)sr, 8.0f, max_dly);
        uint32_t t_r1 = (uint32_t)clampf(dly_r1_s * (float)sr, 8.0f, max_dly);
        uint32_t t_l2 = (uint32_t)clampf(s_l2 * (float)sr, 8.0f, max_dly);
        uint32_t t_r2 = (uint32_t)clampf(s_r2 * (float)sr, 8.0f, max_dly);

        float r1_l = inst->dly_l1[(inst->dly_idx + dly_cap - t_l1) % dly_cap];
        float r1_r = inst->dly_r1[(inst->dly_idx + dly_cap - t_r1) % dly_cap];
        float r2_l = inst->dly_l2[(inst->dly_idx + dly_cap - t_l2) % dly_cap];
        float r2_r = inst->dly_r2[(inst->dly_idx + dly_cap - t_r2) % dly_cap];

        inst->fb_lp_l += fb_lp_a_l * ((r1_l + r2_l * 0.65f) - inst->fb_lp_l);
        inst->fb_lp_r += fb_lp_a_r * ((r1_r + r2_r * 0.65f) - inst->fb_lp_r);

        inst->dly_l1[inst->dly_idx] = soft_clip(dry_l + inst->fb_lp_r * fb, 0.85f);
        inst->dly_r1[inst->dly_idx] = soft_clip(dry_r + inst->fb_lp_l * fb * 1.03f, 0.85f);
        inst->dly_l2[inst->dly_idx] = soft_clip(dry_l * 0.75f + inst->fb_lp_r * fb * 0.70f, 0.85f);
        inst->dly_r2[inst->dly_idx] = soft_clip(dry_r * 0.75f + inst->fb_lp_l * fb * 0.73f, 0.85f);
        inst->dly_idx = (inst->dly_idx + 1u) % dly_cap;

        float wet_l = (r1_l + r2_l * 0.75f) * wet;
        float wet_r = (r1_r + r2_r * 0.75f) * wet * 1.03f;

        float mod_trim = clampf(1.0f + (flux_mod - cfg_flux) * 0.06f + (car_hz / cfg_car_hz - 1.0f) * 0.04f, 0.80f, 1.25f);
        float y_l = inst->post_lp_l * dry + (c_out_l * chr_mix + wet_l) * mod_trim;
        float y_r = inst->post_lp_r * dry + (c_out_r * chr_mix + wet_r) * mod_trim;

        float dc_r = expf(-ATOM_TWO_PI * 20.0f * inv_sr);

        float dc_l = y_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = y_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = y_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = y_r;
        inst->dc_y_r = dc_r_val;

        out_l[i] = soft_clip(dc_l * 0.78f, 0.90f);
        out_r[i] = soft_clip(dc_r_val * 0.78f, 0.90f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_atom_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    atom_create,
    atom_destroy,
    atom_reset,
    atom_set_sample_rate,
    atom_get_io_spec,
    atom_get_param_count,
    atom_get_param_info,
    atom_set_param,
    atom_get_param,
    atom_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_atom_api;
}
