#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MC_TWO_PI 6.28318530717958647692f
#define MC_DEFAULT_SEED 1337ULL
#define MC_NUM_TICK_SLOTS 6u
#define MC_NUM_METAL_SLOTS 5u
#define MC_NUM_SPRING_SLOTS 4u
#define MC_NUM_PULSE_VOICES 3u
#define MC_TICK_RATIO_COUNT 7u
#define MC_METAL_RATIO_COUNT 7u
#define MC_PULSE_RATIO_COUNT 4u
#define MC_MAX_DELAY_SEC 2.50f

typedef enum mc_param_idx {
    PARAM_TEMPO = 0,
    PARAM_MECHANICS,
    PARAM_PERCUSSION,
    PARAM_SPACE_3D,
    PARAM_WARMTH,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_BASE_HZ,
    PARAM_COUNT
} mc_param_idx_t;

typedef struct mc_pulse_voice {
    float base_pan;
    float phase;
    float rate;
    uint32_t ratio_idx;
    float bp_state;
} mc_pulse_voice_t;

typedef struct mc_tick_slot {
    float pan;
    float timer_sec;
    uint32_t ratio_idx;
    int burst_left;
    float burst_gap;
    int active;
    float elapsed;
    float dur;
    float f_start;
    float f_end;
    float peak;
    float env;
    float phase;
    float bp_state;
} mc_tick_slot_t;

typedef struct mc_metal_slot {
    float pan;
    float timer_sec;
    uint32_t ratio_idx;
    int active;
    float elapsed;
    float dur;
    float f1;
    float f2;
    float peak;
    float env;
    float ph1;
    float ph2;
    float bp_state;
} mc_metal_slot_t;

typedef struct mc_spring_slot {
    float pan;
    float timer_sec;
    uint32_t mode_idx;
    int active;
    float elapsed;
    float dur;
    float f_base;
    float peak;
    float env;
    float phase;
    float bp_state;
} mc_spring_slot_t;

typedef struct mc_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    mc_pulse_voice_t pulses[MC_NUM_PULSE_VOICES];
    mc_tick_slot_t ticks[MC_NUM_TICK_SLOTS];
    mc_metal_slot_t metals[MC_NUM_METAL_SLOTS];
    mc_spring_slot_t springs[MC_NUM_SPRING_SLOTS];

    float hp_l;
    float hp_r;
    float lp_l;
    float lp_r;
    float echo_lp_l;
    float echo_lp_r;

    float* dly_l;
    float* dly_r;
    float* far_l;
    float* far_r;
    uint32_t dly_len;
    uint32_t dly_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} mc_inst_t;

static const float g_tick_ratios[MC_TICK_RATIO_COUNT] = { 1.0f, 1.5f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f };
static const float g_metal_ratios[MC_METAL_RATIO_COUNT] = { 1.25f, 1.5f, 2.0f, 2.6667f, 3.0f, 3.75f, 4.5f };
static const float g_pulse_ratios[MC_PULSE_RATIO_COUNT] = { 1.0f, 1.5f, 2.0f, 2.5f };

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "tempo",      "Tempo",      "",   "Clock",  0.05f,   1.0f,   0.48f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "mechanics",  "Mechanics",  "",   "Mech",   0.05f,   1.0f,   0.64f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "percussion", "Percussion", "",   "Clock",  0.0f,    1.0f,   0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space_3d",   "Space 3D",   "",   "Space",  0.0f,    1.0f,   0.76f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "warmth",     "Warmth",     "",   "Filter", 0.10f,   1.0f,   0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,    1.0f,   0.96f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",      "Level",      "",   "Output", 0.0f,    1.0f,   0.80f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "base_hz",    "Base Hz",    "Hz", "Mech",   140.0f,  320.0f, 220.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MC_TWO_PI);
    if (x < 0.0f) x += MC_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    if (span <= 1e-6f) return sign * ceiling;
    return sign * (knee + span * (over / (over + span)));
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(mc_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(mc_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static void mc_start_tick(mc_inst_t* inst, mc_tick_slot_t* ts, float pan_pos, float base_hz, float perc_amt, float warmth_amt, int is_accent) {
    float ratio = g_tick_ratios[ts->ratio_idx % MC_TICK_RATIO_COUNT];
    ts->active = 1;
    ts->elapsed = 0.0f;
    ts->f_start = clampf(base_hz * ratio * (is_accent ? 1.25f : 1.0f), 440.0f, 4600.0f);
    ts->f_end = clampf(ts->f_start * 0.68f, 240.0f, 3200.0f);
    ts->dur = is_accent ? 0.042f : 0.026f;
    ts->peak = clampf((is_accent ? 0.17f : 0.11f) * (0.5f + 0.85f * perc_amt) * lerpf(0.85f, 1.20f, warmth_amt), 0.03f, 0.25f);
    ts->pan = clampf(pan_pos + rng_signed(inst) * 0.14f, -0.96f, 0.96f);
    ts->phase = 0.0f;
    ts->env = 0.0f;
}

static void mc_start_metal(mc_inst_t* inst, mc_metal_slot_t* ms, float pan_pos, float base_hz, float mech_amt, float warmth_amt) {
    float ratio = g_metal_ratios[ms->ratio_idx % MC_METAL_RATIO_COUNT];
    ms->active = 1;
    ms->elapsed = 0.0f;
    ms->f1 = clampf(base_hz * ratio, 280.0f, 2600.0f);
    ms->f2 = clampf(ms->f1 * (1.414f + rng_signed(inst) * 0.03f), 380.0f, 4200.0f);
    ms->dur = lerpf(0.16f, 0.36f, rng01(inst));
    ms->peak = clampf((0.08f + 0.15f * mech_amt) * lerpf(0.85f, 1.18f, warmth_amt), 0.03f, 0.22f);
    ms->pan = clampf(pan_pos + rng_signed(inst) * 0.15f, -0.96f, 0.96f);
    ms->ph1 = 0.0f;
    ms->ph2 = 0.0f;
    ms->env = 0.0f;
}

static void mc_start_spring(mc_inst_t* inst, mc_spring_slot_t* ss, float pan_pos, float base_hz, float mech_amt, float warmth_amt) {
    ss->active = 1;
    ss->elapsed = 0.0f;
    ss->f_base = clampf(base_hz * lerpf(1.2f, 3.0f, rng01(inst)), 280.0f, 2400.0f);
    ss->peak = clampf((0.08f + 0.14f * mech_amt) * lerpf(0.85f, 1.18f, warmth_amt), 0.03f, 0.20f);
    ss->pan = clampf(pan_pos + rng_signed(inst) * 0.16f, -0.96f, 0.96f);
    ss->phase = 0.0f;
    ss->env = 0.0f;
    if (ss->mode_idx == 0u) ss->dur = 0.19f;
    else if (ss->mode_idx == 1u) ss->dur = 0.17f;
    else ss->dur = 0.23f;
}

static synaps_dsp_status_t mc_realloc_delays(mc_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)MC_MAX_DELAY_SEC) + 256u;
    if (len < 32768u) len = 32768u;

    float* dl = (float*)calloc((size_t)len, sizeof(float));
    float* dr = (float*)calloc((size_t)len, sizeof(float));
    float* fl = (float*)calloc((size_t)len, sizeof(float));
    float* fr = (float*)calloc((size_t)len, sizeof(float));
    if (!dl || !dr || !fl || !fr) {
        free(dl); free(dr); free(fl); free(fr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->dly_l); free(inst->dly_r); free(inst->far_l); free(inst->far_r);
    inst->dly_l = dl; inst->dly_r = dr; inst->far_l = fl; inst->far_r = fr;
    inst->dly_len = len;
    inst->dly_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void mc_reset_state(mc_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : MC_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t i = 0u; i < MC_NUM_PULSE_VOICES; ++i) {
        inst->pulses[i].base_pan = -0.82f + (1.64f * (float)i) / (float)(MC_NUM_PULSE_VOICES - 1u);
        inst->pulses[i].phase = rng01(inst) * MC_TWO_PI;
        inst->pulses[i].rate = 0.08f + (float)i * 0.03f;
        inst->pulses[i].ratio_idx = i % MC_PULSE_RATIO_COUNT;
        inst->pulses[i].bp_state = 0.0f;
    }

    for (uint32_t i = 0u; i < MC_NUM_TICK_SLOTS; ++i) {
        memset(&inst->ticks[i], 0, sizeof(mc_tick_slot_t));
        inst->ticks[i].pan = -0.90f + (1.80f * (float)i) / (float)(MC_NUM_TICK_SLOTS - 1u);
        inst->ticks[i].timer_sec = 0.15f + (float)i * 0.35f;
        inst->ticks[i].ratio_idx = i % MC_TICK_RATIO_COUNT;
        inst->ticks[i].burst_gap = 0.10f;
    }

    for (uint32_t i = 0u; i < MC_NUM_METAL_SLOTS; ++i) {
        memset(&inst->metals[i], 0, sizeof(mc_metal_slot_t));
        inst->metals[i].pan = -0.84f + (1.68f * (float)i) / (float)(MC_NUM_METAL_SLOTS - 1u);
        inst->metals[i].timer_sec = 0.45f + (float)i * 0.75f;
        inst->metals[i].ratio_idx = i % MC_METAL_RATIO_COUNT;
    }

    for (uint32_t i = 0u; i < MC_NUM_SPRING_SLOTS; ++i) {
        memset(&inst->springs[i], 0, sizeof(mc_spring_slot_t));
        inst->springs[i].pan = -0.90f + (1.56f * (float)i) / (float)(MC_NUM_SPRING_SLOTS - 1u);
        inst->springs[i].timer_sec = 0.75f + (float)i * 0.95f;
        inst->springs[i].mode_idx = i % 3u;
    }

    inst->hp_l = 0.0f; inst->hp_r = 0.0f;
    inst->lp_l = 0.0f; inst->lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->echo_lp_l = 0.0f; inst->echo_lp_r = 0.0f;
    inst->dly_idx = 0u;

    if (inst->dly_len > 0u) {
        memset(inst->dly_l, 0, (size_t)inst->dly_len * sizeof(float));
        memset(inst->dly_r, 0, (size_t)inst->dly_len * sizeof(float));
        memset(inst->far_l, 0, (size_t)inst->dly_len * sizeof(float));
        memset(inst->far_r, 0, (size_t)inst->dly_len * sizeof(float));
    }
}

static synaps_dsp_status_t mc_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    mc_inst_t* inst = (mc_inst_t*)calloc(1, sizeof(mc_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (mc_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    mc_reset_state(inst, MC_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void mc_destroy(synaps_dsp_instance_t* instance) {
    mc_inst_t* inst = (mc_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst->far_l);
    free(inst->far_r);
    free(inst);
}

static synaps_dsp_status_t mc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    mc_reset_state((mc_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mc_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mc_inst_t* inst = (mc_inst_t*)instance;
    if (mc_realloc_delays(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    mc_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void mc_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const mc_inst_t* inst = (const mc_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t mc_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mc_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mc_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mc_inst_t* inst = (mc_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float mc_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const mc_inst_t* inst = (const mc_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t mc_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                mc_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                mc_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                mc_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mc_inst_t* inst = (mc_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    uint32_t dlen = inst->dly_len;
    float smooth_coeff = clampf(MC_TWO_PI * 25.0f * inv_sr, 0.001f, 0.20f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float s_tempo  = clampf(inst->smooth[PARAM_TEMPO]      + cv1 * 0.15f, 0.05f, 1.0f);
        float s_mech   = clampf(inst->smooth[PARAM_MECHANICS]  + cv2 * 0.15f, 0.05f, 1.0f);
        float s_perc   = clampf(inst->smooth[PARAM_PERCUSSION] + cv2 * 0.12f, 0.0f,  1.0f);
        float s_space  = clampf(inst->smooth[PARAM_SPACE_3D]   + cv3 * 0.15f, 0.0f,  1.0f);
        float s_warm   = clampf(inst->smooth[PARAM_WARMTH]     + cv0 * 0.10f, 0.10f, 1.0f);
        float s_stereo = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float s_level  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f,  1.0f);
        float base_hz  = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, clampf(cv0 * 0.18f, -0.35f, 0.35f)), 140.0f, 320.0f);
        if (s_level <= 0.005f) s_level = 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && !inst->ticks[0].active) {
            mc_start_tick(inst, &inst->ticks[0], inst->ticks[0].pan * s_stereo, base_hz, clampf(s_perc + 0.2f, 0.2f, 1.0f), s_warm, 1);
        }

        float mix_l = 0.0f;
        float mix_r = 0.0f;

        for (uint32_t v = 0u; v < MC_NUM_PULSE_VOICES; ++v) {
            mc_pulse_voice_t* pv = &inst->pulses[v];
            pv->phase = wrap_two_pi(pv->phase + inv_sr * pv->rate * lerpf(0.6f, 1.7f, s_tempo));
            float raw_wave = 0.5f + 0.5f * sinf(pv->phase);
            float p_swell = (raw_wave > 0.42f) ? powf((raw_wave - 0.42f) / 0.58f, 1.6f) : 0.0f;
            if (p_swell < 0.01f && rng01(inst) < inv_sr * 0.25f) {
                pv->ratio_idx = (pv->ratio_idx + 1u) % MC_PULSE_RATIO_COUNT;
            }
            float f_pulse = clampf(base_hz * g_pulse_ratios[pv->ratio_idx], 190.0f, 950.0f);
            float tri = 2.0f * fabsf(2.0f * (pv->phase / MC_TWO_PI) - 1.0f) - 1.0f;
            float bp_a = clampf(MC_TWO_PI * clampf(f_pulse * lerpf(1.1f, 1.6f, s_warm), 240.0f, 1650.0f) * inv_sr, 0.01f, 0.65f);
            pv->bp_state += bp_a * (tri - pv->bp_state);
            float p_amp = (p_swell <= 0.002f) ? 0.0005f : clampf(p_swell * 0.08f * s_mech, 0.0005f, 0.10f);
            float sig = pv->bp_state * p_amp * 0.75f;
            float pan_norm = clampf(0.5f + 0.5f * clampf(pv->base_pan * s_stereo, -0.92f, 0.92f), 0.0f, 1.0f);
            mix_l += sig * (1.0f - pan_norm);
            mix_r += sig * pan_norm;
        }

        for (uint32_t t = 0u; t < MC_NUM_TICK_SLOTS; ++t) {
            mc_tick_slot_t* ts = &inst->ticks[t];
            if (ts->burst_left > 0) {
                ts->burst_gap -= inv_sr;
                if (ts->burst_gap <= 0.0f) {
                    ts->burst_left -= 1;
                    ts->burst_gap = lerpf(0.075f, 0.15f, rng01(inst)) * lerpf(1.35f, 0.65f, s_tempo);
                    ts->ratio_idx = (ts->ratio_idx + 1u) % MC_TICK_RATIO_COUNT;
                    mc_start_tick(inst, ts, ts->pan * s_stereo, base_hz, s_perc, s_warm, (ts->burst_left == 0) ? 1 : 0);
                }
            }
            ts->timer_sec -= inv_sr;
            if (ts->timer_sec <= 0.0f) {
                if (s_perc > 0.02f) {
                    ts->ratio_idx = (ts->ratio_idx + 1u + (uint32_t)floorf(rng01(inst) * 2.0f)) % MC_TICK_RATIO_COUNT;
                    mc_start_tick(inst, ts, ts->pan * s_stereo, base_hz, s_perc, s_warm, (rng01(inst) < 0.35f) ? 1 : 0);
                    if (rng01(inst) < 0.34f * s_perc) {
                        ts->burst_left = 1 + (int)floorf(rng01(inst) * 3.0f);
                        ts->burst_gap = lerpf(0.08f, 0.15f, rng01(inst)) * lerpf(1.3f, 0.7f, s_tempo);
                    }
                }
                float phrase_pause = (rng01(inst) < 0.22f) ? 1.6f : 1.0f;
                float avg_sec = lerpf(2.1f, 0.30f, clampf(s_perc * 0.65f + s_tempo * 0.35f, 0.0f, 1.0f)) * phrase_pause;
                ts->timer_sec = fmaxf(0.14f, avg_sec * (0.45f + rng01(inst) * 1.1f));
            }
            if (ts->active) {
                ts->elapsed += inv_sr;
                if (ts->elapsed >= ts->dur) {
                    ts->active = 0;
                } else {
                    float frac = ts->elapsed / ts->dur;
                    float hz = ts->f_start * powf(fmaxf(ts->f_end / ts->f_start, 0.05f), frac);
                    ts->phase = wrap_two_pi(ts->phase + MC_TWO_PI * hz * inv_sr);
                    float atk = 0.0025f;
                    ts->env = (ts->elapsed < atk) ? (ts->peak * (ts->elapsed / atk)) : (ts->peak * expf(-4.5f * (ts->elapsed - atk) / fmaxf(ts->dur - atk, 0.005f)));
                    float tri = 2.0f * fabsf(2.0f * (ts->phase / MC_TWO_PI) - 1.0f) - 1.0f;
                    float bp_a = clampf(MC_TWO_PI * clampf(hz * lerpf(1.0f, 1.3f, s_warm), 400.0f, 5600.0f) * inv_sr, 0.02f, 0.80f);
                    ts->bp_state += bp_a * (tri * ts->env - ts->bp_state);
                    float sig = ts->bp_state * 1.25f;
                    float pan_norm = clampf(0.5f + 0.5f * ts->pan, 0.0f, 1.0f);
                    mix_l += sig * (1.0f - pan_norm);
                    mix_r += sig * pan_norm;
                }
            }
        }

        for (uint32_t m = 0u; m < MC_NUM_METAL_SLOTS; ++m) {
            mc_metal_slot_t* ms = &inst->metals[m];
            ms->timer_sec -= inv_sr;
            if (ms->timer_sec <= 0.0f) {
                if (s_mech > 0.03f) {
                    ms->ratio_idx = (ms->ratio_idx + 1u + (uint32_t)floorf(rng01(inst) * 2.0f)) % MC_METAL_RATIO_COUNT;
                    mc_start_metal(inst, ms, ms->pan * s_stereo, base_hz, s_mech, s_warm);
                }
                float avg_m = lerpf(2.8f, 0.65f, clampf(s_mech * 0.6f + s_tempo * 0.4f, 0.0f, 1.0f));
                ms->timer_sec = fmaxf(0.30f, avg_m * (0.55f + rng01(inst) * 1.15f));
            }
            if (ms->active) {
                ms->elapsed += inv_sr;
                if (ms->elapsed >= ms->dur) {
                    ms->active = 0;
                } else {
                    float frac = ms->elapsed / ms->dur;
                    float hz1 = ms->f1 * powf(0.96f, frac);
                    float hz2 = ms->f2 * powf(0.94f, frac);
                    ms->ph1 = wrap_two_pi(ms->ph1 + MC_TWO_PI * hz1 * inv_sr);
                    ms->ph2 = wrap_two_pi(ms->ph2 + MC_TWO_PI * hz2 * inv_sr);
                    float atk = 0.006f;
                    ms->env = (ms->elapsed < atk) ? (ms->peak * (ms->elapsed / atk)) : (ms->peak * expf(-4.5f * (ms->elapsed - atk) / fmaxf(ms->dur - atk, 0.01f)));
                    float raw = (sinf(ms->ph1) + sinf(ms->ph2) * 0.45f) * ms->env;
                    float bp_a = clampf(MC_TWO_PI * clampf(hz1 * lerpf(1.1f, 1.5f, s_warm), 340.0f, 4200.0f) * inv_sr, 0.015f, 0.75f);
                    ms->bp_state += bp_a * (raw - ms->bp_state);
                    float sig = ms->bp_state * 1.25f;
                    float pan_norm = clampf(0.5f + 0.5f * ms->pan, 0.0f, 1.0f);
                    mix_l += sig * (1.0f - pan_norm);
                    mix_r += sig * pan_norm;
                }
            }
        }

        for (uint32_t s = 0u; s < MC_NUM_SPRING_SLOTS; ++s) {
            mc_spring_slot_t* ss = &inst->springs[s];
            ss->timer_sec -= inv_sr;
            if (ss->timer_sec <= 0.0f) {
                if (s_mech > 0.03f) {
                    ss->mode_idx = (ss->mode_idx + 1u) % 3u;
                    mc_start_spring(inst, ss, ss->pan * s_stereo, base_hz, s_mech, s_warm);
                }
                float avg_s = lerpf(3.2f, 0.80f, clampf(s_mech * 0.55f + s_tempo * 0.45f, 0.0f, 1.0f));
                ss->timer_sec = fmaxf(0.40f, avg_s * (0.55f + rng01(inst) * 1.15f));
            }
            if (ss->active) {
                ss->elapsed += inv_sr;
                if (ss->elapsed >= ss->dur) {
                    ss->active = 0;
                } else {
                    float hz = ss->f_base;
                    float bp_hz = clampf(ss->f_base * 1.25f, 340.0f, 3800.0f);
                    if (ss->mode_idx == 0u) {
                        hz = (ss->elapsed < 0.09f) ? (ss->f_base * 0.85f * powf(1.38f / 0.85f, ss->elapsed / 0.09f))
                                                   : (ss->f_base * 1.38f * powf(0.95f / 1.38f, (ss->elapsed - 0.09f) / 0.09f));
                    } else if (ss->mode_idx == 1u) {
                        hz = (ss->elapsed < 0.085f) ? ss->f_base : (ss->f_base * 1.25f);
                        bp_hz = clampf(ss->f_base * 1.20f, 340.0f, 3800.0f);
                    } else {
                        hz = (ss->elapsed < 0.075f) ? (ss->f_base * 1.33f) : ((ss->elapsed < 0.15f) ? ss->f_base : (ss->f_base * 1.50f));
                        bp_hz = clampf(ss->f_base * 1.30f, 340.0f, 4200.0f);
                    }
                    ss->phase = wrap_two_pi(ss->phase + MC_TWO_PI * hz * inv_sr);
                    float atk = 0.005f;
                    ss->env = (ss->elapsed < atk) ? (ss->peak * (ss->elapsed / atk)) : (ss->peak * expf(-4.5f * (ss->elapsed - atk) / fmaxf(ss->dur - atk, 0.01f)));
                    float wave = (ss->mode_idx == 1u) ? (2.0f * fabsf(2.0f * (ss->phase / MC_TWO_PI) - 1.0f) - 1.0f) : sinf(ss->phase);
                    float bp_a = clampf(MC_TWO_PI * bp_hz * inv_sr, 0.015f, 0.75f);
                    ss->bp_state += bp_a * (wave * ss->env - ss->bp_state);
                    float sig = ss->bp_state * 1.15f;
                    float pan_norm = clampf(0.5f + 0.5f * ss->pan, 0.0f, 1.0f);
                    mix_l += sig * (1.0f - pan_norm);
                    mix_r += sig * pan_norm;
                }
            }
        }

        float hp_hz = lerpf(165.0f, 250.0f, 1.0f - s_warm * 0.5f);
        float hp_a = clampf(MC_TWO_PI * hp_hz * inv_sr, 0.001f, 0.25f);
        inst->hp_l += hp_a * (mix_l - inst->hp_l);
        inst->hp_r += hp_a * (mix_r - inst->hp_r);
        float hl = mix_l - inst->hp_l;
        float hr = mix_r - inst->hp_r;

        float top_hz = lerpf(3800.0f, 8800.0f, s_warm);
        float top_a = clampf(MC_TWO_PI * top_hz * inv_sr, 0.02f, 0.92f);
        inst->lp_l += top_a * (hl - inst->lp_l);
        inst->lp_r += top_a * (hr - inst->lp_r);

        float d_base = lerpf(0.18f, 0.48f, s_space);
        uint32_t tap_l   = (uint32_t)clampf(d_base * (float)sr, 16.0f, (float)(dlen - 8u));
        uint32_t tap_r   = (uint32_t)clampf(d_base * 1.46f * (float)sr, 16.0f, (float)(dlen - 8u));
        uint32_t tap_fl  = (uint32_t)clampf(d_base * 2.10f * (float)sr, 16.0f, (float)(dlen - 8u));
        uint32_t tap_fr  = (uint32_t)clampf(d_base * 2.72f * (float)sr, 16.0f, (float)(dlen - 8u));

        float dl = inst->dly_l[(inst->dly_idx + dlen - tap_l) % dlen];
        float dr = inst->dly_r[(inst->dly_idx + dlen - tap_r) % dlen];
        float dfl = inst->far_l[(inst->dly_idx + dlen - tap_fl) % dlen];
        float dfr = inst->far_r[(inst->dly_idx + dlen - tap_fr) % dlen];

        float fb_amt = clampf(0.05f + 0.09f * s_space, 0.03f, 0.14f);
        float elp_a = clampf(MC_TWO_PI * 3400.0f * inv_sr, 0.02f, 0.80f);
        inst->echo_lp_l += elp_a * (dl - inst->echo_lp_l);
        inst->echo_lp_r += elp_a * (dr - inst->echo_lp_r);

        inst->dly_l[inst->dly_idx] = soft_clip(inst->lp_l + inst->echo_lp_r * fb_amt, 0.85f);
        inst->dly_r[inst->dly_idx] = soft_clip(inst->lp_r + inst->echo_lp_l * fb_amt, 0.85f);
        inst->far_l[inst->dly_idx] = soft_clip(inst->lp_l * 0.65f, 0.85f);
        inst->far_r[inst->dly_idx] = soft_clip(inst->lp_r * 0.65f, 0.85f);
        inst->dly_idx = (inst->dly_idx + 1u) % dlen;

        float dry_g = lerpf(1.0f, 0.90f, s_space);
        float wet_g = lerpf(0.08f, 0.38f, s_space);
        float master_g = (s_level <= 0.01f) ? 0.0f : clampf(powf(s_level, 0.72f) * 1.20f, 0.0f, 1.20f);

        float wl = (inst->echo_lp_l + dfl) * 0.5f;
        float wr = (inst->echo_lp_r + dfr) * 0.5f;

        float raw_l = soft_clip(inst->lp_l * dry_g + wl * wet_g, 0.90f);
        float raw_r = soft_clip(inst->lp_r * dry_g + wr * wet_g, 0.90f);

        float dc_r = expf(-MC_TWO_PI * 20.0f * inv_sr);
        float dc_l = raw_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = raw_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = raw_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = raw_r;
        inst->dc_y_r = dc_r_val;

        out_l[i] = soft_clip(dc_l * master_g, 0.72f);
        out_r[i] = soft_clip(dc_r_val * master_g, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_mc_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mc_create,
    mc_destroy,
    mc_reset,
    mc_set_sample_rate,
    mc_get_io_spec,
    mc_get_param_count,
    mc_get_param_info,
    mc_set_param,
    mc_get_param,
    mc_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mc_api;
}
