#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SD_TWO_PI       6.28318530717958647692f
#define SD_DEFAULT_SEED 1337ULL
#define SD_OSC_COUNT    6u
#define SD_MAX_DEL_SEC  0.60f

typedef enum sd_param_idx {
    PARAM_DRONE = 0,
    PARAM_DETUNE,
    PARAM_SUB,
    PARAM_SPACE,
    PARAM_SWEEP,
    PARAM_ROOT,
    PARAM_STEREO,
    PARAM_LEVEL,
    PARAM_COUNT
} sd_param_idx_t;

typedef struct sd_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];
    float pitch_offset_st;

    float osc_phase[SD_OSC_COUNT];
    float osc_pace_target[SD_OSC_COUNT];
    float osc_pace_cur[SD_OSC_COUNT];
    float osc_azimuth[SD_OSC_COUNT];
    float osc_depth[SD_OSC_COUNT];

    int chord_step;
    float sub_phase;
    float sub_oct_phase;
    float lfo_a;
    float lfo_b;
    float lfo_c;
    float orbit_ph;
    float walk_accum;

    float space_drift_l;
    float space_drift_r;
    float target_drift_l;
    float target_drift_r;

    float lp1;
    float lp2;
    float sub_lp;
    float bass_lp_l;
    float bass_lp_r;
    float harm_lp_l;
    float harm_lp_r;
    float damp_l;
    float damp_r;

    float swell_env;
    float gate_env;
    int last_trig_high;
    uint32_t trig_cooldown;

    float* del_l;
    float* del_r;
    uint32_t del_len;
    uint32_t del_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_xl; float dc2_yl; float dc2_xr; float dc2_yr;
} sd_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "drone",  "Drone",        "",      "Field",  0.0f,   1.0f,   0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "detune", "Detune",       "",      "Field",  0.0f,   1.0f,   0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "sub",    "Sub",          "",      "Core",   0.0f,   1.0f,   0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",  "Space",        "",      "Space",  0.0f,   1.0f,   0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "sweep",  "Sweep",        "",      "Motion", 0.0f,   1.0f,   0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "root",   "Root",         "st",    "Pitch",  -24.0f, 24.0f,  0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "stereo", "Stereo",       "",      "Space",  0.0f,   1.0f,   0.70f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "level",  "Level",        "",      "Output", 0.0f,   1.0f,   0.74f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static const float g_chord_offsets[4] = { 0.0f, 7.0f, -5.0f, 12.0f };
static const float g_ratio_base[SD_OSC_COUNT] = { 1.0f, 1.0f, 1.5f, 2.0f, 0.5f, 1.0045f };
static const float g_spread_cents[SD_OSC_COUNT] = { -8.5f, 6.5f, -4.5f, 5.5f, 0.0f, 12.5f };

static inline float flush_denormal(float x) {
    if (!isfinite(x) || fabsf(x) < 1.0e-30f) return 0.0f;
    return x;
}

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, SD_TWO_PI);
    if (x < 0.0f) x += SD_TWO_PI;
    return x;
}

static inline float wrap_unit(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, 1.0f);
    if (x < 0.0f) x += 1.0f;
    return x;
}

static inline float soft_limit(float x, float ceiling) {
    if (!isfinite(x)) return 0.0f;
    float lim = (ceiling > 0.05f) ? ceiling : 0.05f;
    float ax = fabsf(x);
    float knee = lim * 0.75f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = lim - knee;
    return sign * (knee + span * (over / (over + span)));
}

static inline float delay_read_linear(const float* buf, uint32_t len, uint32_t write_idx, float delay_samples) {
    if (!buf || len == 0u) return 0.0f;
    float max_d = (len > 4u) ? (float)(len - 2u) : 1.0f;
    float d = clampf(delay_samples, 1.0f, max_d);
    uint32_t d0 = (uint32_t)d;
    float frac = d - (float)d0;
    uint32_t i0 = (write_idx + len - d0) % len;
    uint32_t i1 = (i0 + len - 1u) % len;
    float s0 = flush_denormal(buf[i0]);
    float s1 = flush_denormal(buf[i1]);
    return s0 + (s1 - s0) * frac;
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(sd_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(sd_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline void sd_trigger_pulse(sd_inst_t* inst) {
    inst->swell_env = 1.0f;
    inst->gate_env = 1.0f;
    inst->chord_step = (inst->chord_step + 1) % 4;
    for (uint32_t o = 0u; o < SD_OSC_COUNT; ++o) {
        inst->osc_pace_target[o] = clampf(1.0f + rng_signed(inst) * 0.045f, 0.92f, 1.08f);
    }
    inst->target_drift_l = clampf(rng_signed(inst) * 0.25f, -0.45f, 0.45f);
    inst->target_drift_r = clampf(rng_signed(inst) * 0.25f, -0.45f, 0.45f);
}

static synaps_dsp_status_t sd_realloc_buffers(sd_inst_t* inst, double sr) {
    uint32_t dlen = (uint32_t)(sr * (double)SD_MAX_DEL_SEC) + 64u;
    if (dlen < 24000u) dlen = 24000u;

    float* dl = (float*)calloc((size_t)dlen, sizeof(float));
    float* dr = (float*)calloc((size_t)dlen, sizeof(float));
    if (!dl || !dr) {
        free(dl);
        free(dr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->del_l);
    free(inst->del_r);
    inst->del_l = dl;
    inst->del_r = dr;
    inst->del_len = dlen;
    inst->del_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void sd_reset_state(sd_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : SD_DEFAULT_SEED;
    inst->rng_state = inst->seed;
    inst->pitch_offset_st = 0.0f;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t o = 0u; o < SD_OSC_COUNT; ++o) {
        inst->osc_phase[o] = wrap_unit((float)o / (float)SD_OSC_COUNT + 0.07f * rng01(inst));
        inst->osc_pace_target[o] = clampf(1.0f + rng_signed(inst) * 0.04f, 0.92f, 1.08f);
        inst->osc_pace_cur[o] = inst->osc_pace_target[o];
        inst->osc_azimuth[o] = (((float)o / (float)(SD_OSC_COUNT - 1u)) * 2.0f - 1.0f) * 0.78f;
        inst->osc_depth[o] = 0.5f + 0.5f * sinf((float)o * 1.15f);
    }

    inst->chord_step = 0;
    inst->sub_phase = wrap_two_pi(rng01(inst) * SD_TWO_PI);
    inst->sub_oct_phase = wrap_two_pi(rng01(inst) * SD_TWO_PI);
    inst->lfo_a = wrap_two_pi(rng01(inst) * SD_TWO_PI);
    inst->lfo_b = 1.4f;
    inst->lfo_c = 2.8f;
    inst->orbit_ph = 0.2f;
    inst->walk_accum = 0.0f;

    inst->space_drift_l = 0.0f;
    inst->space_drift_r = 0.0f;
    inst->target_drift_l = rng_signed(inst) * 0.20f;
    inst->target_drift_r = rng_signed(inst) * 0.20f;

    inst->lp1 = 0.0f;
    inst->lp2 = 0.0f;
    inst->sub_lp = 0.0f;
    inst->bass_lp_l = 0.0f;
    inst->bass_lp_r = 0.0f;
    inst->harm_lp_l = 0.0f;
    inst->harm_lp_r = 0.0f;
    inst->damp_l = 0.0f;
    inst->damp_r = 0.0f;

    inst->swell_env = 0.45f;
    inst->gate_env = 0.0f;
    inst->last_trig_high = 0;
    inst->trig_cooldown = 0u;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->dc2_xl = 0.0f; inst->dc2_yl = 0.0f; inst->dc2_xr = 0.0f; inst->dc2_yr = 0.0f;

    if (inst->del_l && inst->del_len > 0u) {
        memset(inst->del_l, 0, (size_t)inst->del_len * sizeof(float));
    }
    if (inst->del_r && inst->del_len > 0u) {
        memset(inst->del_r, 0, (size_t)inst->del_len * sizeof(float));
    }
    inst->del_idx = 0u;
}

static synaps_dsp_status_t sd_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sd_inst_t* inst = (sd_inst_t*)calloc(1, sizeof(sd_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (sd_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    sd_reset_state(inst, SD_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sd_destroy(synaps_dsp_instance_t* instance) {
    sd_inst_t* inst = (sd_inst_t*)instance;
    if (!inst) return;
    free(inst->del_l);
    free(inst->del_r);
    free(inst);
}

static synaps_dsp_status_t sd_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sd_reset_state((sd_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sd_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sd_inst_t* inst = (sd_inst_t*)instance;
    if (sd_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    sd_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void sd_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sd_inst_t* inst = (const sd_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sd_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sd_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sd_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    sd_inst_t* inst = (sd_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float sd_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const sd_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t sd_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sd_inst_t* inst = (sd_inst_t*)instance;
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                if (_ev->data1 > 0 && _ev->data1 < 128) {
                    inst->pitch_offset_st = clampf((float)(_ev->data1 - 60), -24.0f, 24.0f);
                }
                sd_trigger_pulse(inst);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                inst->pitch_offset_st = clampf(_ev->value * 12.0f, -24.0f, 24.0f);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0 && (uint32_t)_ev->data1 < PARAM_COUNT) {
                sd_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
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

    uint32_t del_len = inst->del_len;
    uint32_t min_delay = 32u;
    uint32_t max_delay = (del_len > 40u) ? (del_len - 8u) : 32u;

    float smooth_coeff = clampf(SD_TWO_PI * 16.0f * inv_sr, 0.0005f, 0.14f);
    float dc_r = expf(-SD_TWO_PI * 12.0f * inv_sr);
    float dc2_r = expf(-SD_TWO_PI * 22.0f * inv_sr);
    float damp_alpha = clampf((SD_TWO_PI * 4200.0f) / (sr + SD_TWO_PI * 4200.0f), 0.01f, 0.90f);
    uint32_t cooldown_samples = (uint32_t)(sr * 0.25);
    float swell_decay = 1.0f - (inv_sr / 2.2f);
    float gate_decay = powf(0.997f, 48000.0f * inv_sr);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if (inst->trig_cooldown > 0u) inst->trig_cooldown--;
        int trig_high = (fabsf(cv2) > 0.96f && inst->trig_cooldown == 0u) ? 1 : 0;
        if (trig_high && !inst->last_trig_high) {
            sd_trigger_pulse(inst);
            inst->trig_cooldown = cooldown_samples;
        }
        inst->last_trig_high = trig_high;

        float drone_norm  = clampf(inst->smooth[PARAM_DRONE] + cv2 * 0.20f, 0.0f, 1.0f);
        float detune_norm = clampf(inst->smooth[PARAM_DETUNE] + cv1 * 0.18f, 0.0f, 1.0f);
        float sub_norm    = clampf(inst->smooth[PARAM_SUB] + cv0 * 0.15f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE] + cv3 * 0.20f, 0.0f, 1.0f);
        float sweep_norm  = clampf(inst->smooth[PARAM_SWEEP] + cv1 * 0.15f, 0.0f, 1.0f);
        float root_semis  = roundf(clampf(inst->smooth[PARAM_ROOT] + inst->pitch_offset_st + cv0 * 6.0f, -24.0f, 24.0f));
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->gate_env *= gate_decay;
        inst->swell_env *= swell_decay;
        if (inst->swell_env < 0.20f) inst->swell_env = 0.20f;

        inst->walk_accum += inv_sr * (0.14f + sweep_norm * 0.35f);
        if (inst->walk_accum >= 1.0f) {
            inst->walk_accum -= 1.0f;
            inst->target_drift_l = clampf(inst->target_drift_l + rng_signed(inst) * 0.12f, -0.45f, 0.45f);
            inst->target_drift_r = clampf(inst->target_drift_r + rng_signed(inst) * 0.12f, -0.45f, 0.45f);
            uint32_t pick = (uint32_t)(rng01(inst) * (float)SD_OSC_COUNT) % SD_OSC_COUNT;
            (void)pick;
            inst->osc_pace_target[pick] = clampf(1.0f + rng_signed(inst) * (0.03f + detune_norm * 0.05f), 0.92f, 1.08f);
        }

        float walk_smooth = clampf(inv_sr * 0.25f, 0.0005f, 0.08f);
        inst->space_drift_l += (inst->target_drift_l - inst->space_drift_l) * walk_smooth;
        inst->space_drift_r += (inst->target_drift_r - inst->space_drift_r) * walk_smooth;

        float pace_smooth = clampf(inv_sr * 0.20f, 0.0005f, 0.06f);
        for (uint32_t o = 0u; o < SD_OSC_COUNT; ++o) {
            inst->osc_pace_cur[o] += (inst->osc_pace_target[o] - inst->osc_pace_cur[o]) * pace_smooth;
        }

        float step_a = SD_TWO_PI * (0.018f + sweep_norm * 0.075f) * inv_sr;
        float step_b = SD_TWO_PI * (0.041f + sweep_norm * 0.160f) * inv_sr;
        float step_c = SD_TWO_PI * (0.085f + sweep_norm * 0.320f) * inv_sr;
        float step_orb = SD_TWO_PI * (0.012f + stereo_norm * 0.045f) * inv_sr;

        inst->lfo_a = wrap_two_pi(inst->lfo_a + step_a);
        inst->lfo_b = wrap_two_pi(inst->lfo_b + step_b);
        inst->lfo_c = wrap_two_pi(inst->lfo_c + step_c);
        inst->orbit_ph = wrap_two_pi(inst->orbit_ph + step_orb);

        float mod_a = sinf(inst->lfo_a);
        float mod_b = sinf(inst->lfo_b);
        float mod_c = sinf(inst->lfo_c);
        float orb_sin = sinf(inst->orbit_ph);
        float orb_cos = cosf(inst->orbit_ph);

        int cidx = ((inst->chord_step % 4) + 4) % 4;
        float base_midi = clampf(40.0f + root_semis + g_chord_offsets[cidx], 21.0f, 78.0f);
        float root_hz = clampf(440.0f * powf(2.0f, (base_midi - 69.0f) / 12.0f), 30.0f, 784.0f);

        float osc_sum_l = 0.0f;
        float osc_sum_r = 0.0f;
        float slow_detune = 1.0f + mod_b * 0.0018f * detune_norm;

        for (uint32_t o = 0u; o < SD_OSC_COUNT; ++o) {
            float cents = clampf(g_spread_cents[o] * (0.15f + detune_norm * 0.85f), -35.0f, 35.0f);
            float hz = clampf(root_hz * g_ratio_base[o] * powf(2.0f, cents / 1200.0f), 24.0f, 2600.0f);
            float gentle_pace = 1.0f + 0.025f * sinf(inst->lfo_a * (0.6f + (float)o * 0.19f) + (float)o * 0.9f);
            float inc = hz * inv_sr * inst->osc_pace_cur[o] * slow_detune * gentle_pace;
            float p = wrap_unit(inst->osc_phase[o] + inc);
            inst->osc_phase[o] = p;

            float sine = sinf(SD_TWO_PI * p);
            float shifted = p - 0.25f - floorf(p - 0.25f + 0.5f);
            float tri = 1.0f - 4.0f * fabsf(shifted);
            float saw = 2.0f * p - 1.0f;
            float depth_scale = 0.82f + 0.18f * inst->osc_depth[o];
            float voice = ((sine * 0.58f + tri * 0.24f + saw * 0.18f) / (float)SD_OSC_COUNT) * depth_scale;

            float depth_pan = 0.82f + 0.18f * sinf(inst->orbit_ph * 0.5f + (float)o * 1.05f);
            float base_pan = clampf(0.5f + inst->osc_azimuth[o] * 0.42f * stereo_norm, 0.05f, 0.95f);
            float pan = clampf(base_pan + (mod_a * 0.14f + orb_sin * 0.16f) * stereo_norm, 0.05f, 0.95f);
            osc_sum_l += voice * (1.0f - pan) * depth_pan;
            osc_sum_r += voice * pan * depth_pan;
        }

        float sub_hz = clampf(root_hz * 0.5f, 24.0f, 180.0f);
        float sub_oct_hz = clampf(root_hz * 0.25f, 22.0f, 110.0f);
        inst->sub_phase = wrap_two_pi(inst->sub_phase + SD_TWO_PI * sub_hz * inv_sr);
        inst->sub_oct_phase = wrap_two_pi(inst->sub_oct_phase + SD_TWO_PI * sub_oct_hz * inv_sr);

        float sub_power = 0.45f + sub_norm * 0.95f;
        float sub_raw = (sinf(inst->sub_phase) * 0.72f + sinf(inst->sub_oct_phase) * 0.55f) * sub_power;
        float sub_alpha = clampf(1.0f - powf(0.995f, 48000.0f * inv_sr), 0.0005f, 0.10f);
        inst->sub_lp += sub_alpha * (sub_raw - inst->sub_lp);

        float bass_alpha = clampf((SD_TWO_PI * 165.0f) / (sr + SD_TWO_PI * 165.0f), 0.001f, 0.15f);
        inst->bass_lp_l += bass_alpha * ((osc_sum_l * 0.55f + inst->sub_lp * 0.85f) - inst->bass_lp_l);
        inst->bass_lp_r += bass_alpha * ((osc_sum_r * 0.55f + inst->sub_lp * 0.85f) - inst->bass_lp_r);

        float harm_hz_l = clampf(root_hz * 2.0f, 70.0f, 2400.0f);
        float harm_hz_r = clampf(root_hz * 3.0f, 95.0f, 3200.0f);
        float harm_a_l = clampf((SD_TWO_PI * harm_hz_l) / (sr + SD_TWO_PI * harm_hz_l), 0.001f, 0.25f);
        float harm_a_r = clampf((SD_TWO_PI * harm_hz_r) / (sr + SD_TWO_PI * harm_hz_r), 0.001f, 0.25f);
        inst->harm_lp_l += harm_a_l * (osc_sum_l - inst->harm_lp_l);
        inst->harm_lp_r += harm_a_r * (osc_sum_r - inst->harm_lp_r);

        float harm_amt = 0.28f + sweep_norm * 0.32f;
        float harm_res_l = sinf(SD_TWO_PI * 0.25f + inst->harm_lp_l * 2.4f) * inst->harm_lp_l * harm_amt;
        float harm_res_r = sinf(SD_TWO_PI * 0.25f + inst->harm_lp_r * 2.4f) * inst->harm_lp_r * harm_amt;

        float cut_hz = clampf(
            180.0f + drone_norm * 1300.0f + (mod_a * 0.5f + 0.5f) * sweep_norm * 540.0f
            + inst->swell_env * 320.0f + inst->gate_env * 360.0f,
            80.0f, 3400.0f
        );
        float lp_alpha = clampf((SD_TWO_PI * cut_hz) / (sr + SD_TWO_PI * cut_hz), 0.0005f, 0.85f);

        float core_l = osc_sum_l + harm_res_l;
        float core_r = osc_sum_r + harm_res_r;
        inst->lp1 += lp_alpha * (core_l - inst->lp1);
        inst->lp2 += lp_alpha * (core_r - inst->lp2);

        float del_sec_l = clampf(
            0.055f + (0.5f + 0.45f * mod_c) * 0.14f + inst->space_drift_l * 0.07f + orb_sin * 0.02f * stereo_norm,
            0.03f, 0.45f
        );
        float del_sec_r = clampf(
            0.078f + (0.5f + 0.45f * cosf(inst->lfo_c * 0.75f + 0.9f)) * 0.16f + inst->space_drift_r * 0.07f + orb_cos * 0.02f * stereo_norm,
            0.03f, 0.45f
        );

        uint32_t d_samp_l = (uint32_t)clampf(del_sec_l * (float)sr, (float)min_delay, (float)max_delay);
        uint32_t d_samp_r = (uint32_t)clampf(del_sec_r * (float)sr, (float)min_delay, (float)max_delay);

        float d_val_l = delay_read_linear(inst->del_l, del_len, inst->del_idx, (float)d_samp_l);
        float d_val_r = delay_read_linear(inst->del_r, del_len, inst->del_idx, (float)d_samp_r);
        inst->damp_l += damp_alpha * (d_val_l - inst->damp_l);
        inst->damp_r += damp_alpha * (d_val_r - inst->damp_r);

        float fb = clampf(0.14f + space_norm * 0.30f, 0.0f, 0.44f);
        float wet = clampf(0.14f + space_norm * 0.36f, 0.0f, 0.52f);

        float fb_l = flush_denormal(inst->damp_r) * fb * 0.80f;
        float fb_r = flush_denormal(inst->damp_l) * fb * 0.80f;
        inst->del_l[inst->del_idx] = soft_limit(flush_denormal(inst->lp1) * 0.75f + fb_l + harm_res_r * 0.12f * space_norm, 0.90f);
        inst->del_r[inst->del_idx] = soft_limit(flush_denormal(inst->lp2) * 0.75f + fb_r + harm_res_l * 0.12f * space_norm, 0.90f);
        inst->del_idx = (inst->del_idx + 1u) % del_len;

        float env_scale = 0.72f + 0.28f * inst->swell_env;
        float mix_l = (
            inst->lp1 * (1.0f - wet * 0.35f) +
            d_val_l * wet +
            inst->bass_lp_l * (0.55f + sub_norm * 0.65f) +
            harm_res_l * 0.25f
        ) * env_scale;
        float mix_r = (
            inst->lp2 * (1.0f - wet * 0.35f) +
            d_val_r * wet +
            inst->bass_lp_r * (0.55f + sub_norm * 0.65f) +
            harm_res_r * 0.25f
        ) * env_scale;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.80f) * 1.45f);
        float pre_l = soft_limit(mix_l * out_gain, 0.88f);
        float pre_r = soft_limit(mix_r * out_gain, 0.88f);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        dc_l = flush_denormal(dc_l);
        inst->dc_x_l = pre_l; inst->dc_y_l = dc_l;
        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        dc_r_val = flush_denormal(dc_r_val);
        inst->dc_x_r = pre_r; inst->dc_y_r = dc_r_val;
        out_l[i] = soft_limit(dc_l, 0.88f);
        out_r[i] = soft_limit(dc_r_val, 0.88f);
        /* pHz) */
        {
            float _sl = soft_limit(out_l[i], 0.88f);
            float _sr = soft_limit(out_r[i], 0.88f);
            // dc2_r already computed per block at 22 Hz
            out_l[i] = _sl - inst->dc2_xl + dc2_r * inst->dc2_yl; inst->dc2_xl = _sl; inst->dc2_yl = out_l[i];
            out_r[i] = _sr - inst->dc2_xr + dc2_r * inst->dc2_yr; inst->dc2_xr = _sr; inst->dc2_yr = out_r[i];
        }
        out_l[i] = clampf(out_l[i], -0.98f, 0.98f);
        out_r[i] = clampf(out_r[i], -0.98f, 0.98f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_sd_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sd_create,
    sd_destroy,
    sd_reset,
    sd_set_sample_rate,
    sd_get_io_spec,
    sd_get_param_count,
    sd_get_param_info,
    sd_set_param,
    sd_get_param,
    sd_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_sd_api;
}
