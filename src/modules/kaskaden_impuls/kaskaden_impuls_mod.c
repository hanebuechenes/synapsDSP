#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KI_TWO_PI 6.28318530717958647692f
#define KI_HALF_PI 1.57079632679489661923f
#define KI_DEFAULT_SEED 1337ULL
#define KI_MAX_ECHO_SEC 1.50f

typedef enum ki_param_idx {
    PARAM_FEED_CHAOS = 0,
    PARAM_POP_PITCH,
    PARAM_NOISE_BURST,
    PARAM_DECAY_RT,
    PARAM_PITCH_SPREAD,
    PARAM_BURST_LP,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} ki_param_idx_t;

typedef struct ki_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float avalanche;
    float pop_l;
    float pop_r;
    float tone_ph_l;
    float tone_ph_r;
    float pop_pitch_l;
    float pop_pitch_r;
    float pop_az;
    float pop_el;

    float lp_l;
    float lp_r;
    float burst_lp_l;
    float burst_lp_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;
} ki_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "feed_chaos",   "Feed Chaos",   "",   "Pulse",  0.0f,   1.0f,     0.56f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "pop_pitch",    "Pop Pitch",    "Hz", "Pulse",  180.0f, 2800.0f,  820.0f,  5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "noise_burst",  "Noise Burst",  "",   "Pulse",  0.0f,   1.0f,     0.48f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "decay_rt",     "Decay RT",     "",   "Pulse",  0.0f,   1.0f,     0.54f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "pitch_spread", "Pitch Spread", "",   "Pulse",  0.0f,   1.0f,     0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "burst_lp",     "Burst LP",     "Hz", "Filter", 200.0f, 3200.0f,  1250.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",      "Echo FB",      "",   "Space",  0.0f,   1.0f,     0.42f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",        "Space",        "",   "Space",  0.0f,   1.0f,     0.68f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",     "Stereo W",     "",   "Space",  0.0f,   1.0f,     0.86f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",        "Level",        "",   "Output", 0.0f,   1.0f,     0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, KI_TWO_PI);
    if (x < 0.0f) x += KI_TWO_PI;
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

static float rng01(ki_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(ki_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(ki_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void ki_trigger_avalanche(ki_inst_t* inst, float strength) {
    float base = clampf(inst->smooth[PARAM_POP_PITCH], 180.0f, 2800.0f);
    inst->avalanche = clampf(fmaxf(inst->avalanche * 0.4f, strength * rng_range(inst, 0.75f, 1.2f)), 0.25f, 1.0f);
    inst->pop_l = clampf(0.65f + 0.35f * rng01(inst), 0.2f, 1.0f);
    inst->pop_r = clampf(0.55f + 0.45f * rng01(inst), 0.2f, 1.0f);
    inst->pop_pitch_l = clampf(base * rng_range(inst, 0.75f, 1.35f), 90.0f, 4200.0f);
    inst->pop_pitch_r = clampf(base * rng_range(inst, 0.85f, 1.55f), 90.0f, 4500.0f);
    inst->pop_az = rng_range(inst, -0.95f, 0.95f);
    inst->pop_el = rng_range(inst, -0.85f, 0.85f);
}

static synaps_dsp_status_t ki_realloc_echo(ki_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)KI_MAX_ECHO_SEC) + 128u;
    if (len < 24576u) len = 24576u;

    float* el = (float*)calloc((size_t)len, sizeof(float));
    float* er = (float*)calloc((size_t)len, sizeof(float));
    if (!el || !er) {
        free(el);
        free(er);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->echo_l);
    free(inst->echo_r);
    inst->echo_l = el;
    inst->echo_r = er;
    inst->echo_len = len;
    inst->echo_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void ki_reset_state(ki_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : KI_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->avalanche = 0.0f;
    inst->pop_l = 0.0f;
    inst->pop_r = 0.0f;
    inst->tone_ph_l = wrap_two_pi(rng_range(inst, 0.0f, KI_TWO_PI));
    inst->tone_ph_r = wrap_two_pi(rng_range(inst, 0.0f, KI_TWO_PI));
    inst->pop_pitch_l = 820.0f;
    inst->pop_pitch_r = 960.0f;
    inst->pop_az = rng_signed(inst) * 0.85f;
    inst->pop_el = rng_signed(inst) * 0.75f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->burst_lp_l = 0.0f;
    inst->burst_lp_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }

    ki_trigger_avalanche(inst, 0.85f);
}

static synaps_dsp_status_t ki_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    ki_inst_t* inst = (ki_inst_t*)calloc(1, sizeof(ki_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (ki_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    ki_reset_state(inst, KI_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ki_destroy(synaps_dsp_instance_t* instance) {
    ki_inst_t* inst = (ki_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t ki_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ki_reset_state((ki_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ki_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ki_inst_t* inst = (ki_inst_t*)instance;
    if (ki_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ki_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ki_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ki_inst_t* inst = (const ki_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ki_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ki_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ki_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ki_inst_t* inst = (ki_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ki_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const ki_inst_t* inst = (const ki_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t ki_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                ki_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                ki_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                ki_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ki_inst_t* inst = (ki_inst_t*)instance;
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

    uint32_t echo_len = inst->echo_len;
    float max_tap = (float)(echo_len - 32u);
    float smooth_coeff = clampf(KI_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->avalanche < 0.25f) {
            ki_trigger_avalanche(inst, rng_range(inst, 0.80f, 1.15f));
        }

        float feed_norm   = clampf(inst->smooth[PARAM_FEED_CHAOS]   + cv1 * 0.15f, 0.0f, 1.0f);
        float pop_hz      = clampf(inst->smooth[PARAM_POP_PITCH]    * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 180.0f, 2800.0f);
        float burst_norm  = clampf(inst->smooth[PARAM_NOISE_BURST]  + cv2 * 0.15f, 0.0f, 1.0f);
        float decay_norm  = clampf(inst->smooth[PARAM_DECAY_RT]     + cv3 * 0.10f, 0.0f, 1.0f);
        float spread_norm = clampf(inst->smooth[PARAM_PITCH_SPREAD] + cv2 * 0.12f, 0.0f, 1.0f);
        float burst_lp_hz = clampf(inst->smooth[PARAM_BURST_LP]     + cv0 * 220.0f, 200.0f, 3200.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]      + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]        + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]        + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float ava_decay = expf(-inv_sr / (0.14f + 0.70f * decay_norm));
        float pop_decay = expf(-inv_sr / (0.014f + 0.025f * decay_norm));

        inst->avalanche *= ava_decay;
        inst->pop_l *= pop_decay;
        inst->pop_r *= pop_decay;
        if (fabsf(inst->avalanche) < 1e-12f) inst->avalanche = 0.0f;
        if (fabsf(inst->pop_l) < 1e-12f) inst->pop_l = 0.0f;
        if (fabsf(inst->pop_r) < 1e-12f) inst->pop_r = 0.0f;

        float spawn_prob = (0.00035f + 0.0045f * feed_norm) * (0.25f + 0.75f * inst->avalanche);
        if (rng01(inst) < spawn_prob) {
            inst->pop_l = clampf(0.55f + 0.45f * rng01(inst), 0.2f, 1.0f);
            inst->pop_pitch_l = clampf(pop_hz * rng_range(inst, 0.75f, 1.4f), 90.0f, 4200.0f);
            inst->avalanche = clampf(inst->avalanche + (0.10f + 0.18f * feed_norm) * rng_range(inst, 0.6f, 1.2f), 0.0f, 1.0f);
            if (rng01(inst) < 0.45f) {
                inst->pop_az = rng_range(inst, -0.95f, 0.95f);
                inst->pop_el = rng_range(inst, -0.85f, 0.85f);
            }
        }
        if (rng01(inst) < spawn_prob * 0.88f) {
            inst->pop_r = clampf(0.55f + 0.45f * rng01(inst), 0.2f, 1.0f);
            inst->pop_pitch_r = clampf(pop_hz * rng_range(inst, 0.85f, 1.55f), 90.0f, 4500.0f);
        }

        float spread_span = 0.15f + 0.75f * spread_norm;
        float f_l = clampf(inst->pop_pitch_l * (1.0f - spread_span * 0.45f + 0.35f * inst->avalanche), 75.0f, 4400.0f);
        float f_r = clampf(inst->pop_pitch_r * (1.0f + spread_span * 0.55f + 0.38f * inst->avalanche), 75.0f, 4600.0f);
        inst->tone_ph_l = wrap_two_pi(inst->tone_ph_l + KI_TWO_PI * f_l * inv_sr);
        inst->tone_ph_r = wrap_two_pi(inst->tone_ph_r + KI_TWO_PI * f_r * inv_sr);

        float burst_alpha = clampf(KI_TWO_PI * clampf(burst_lp_hz * (0.65f + 0.7f * burst_norm), 160.0f, 3600.0f) * inv_sr, 0.01f, 0.75f);
        float n_raw = rng_signed(inst) * inst->avalanche * (0.10f + 0.22f * burst_norm);
        inst->burst_lp_l += burst_alpha * (n_raw - inst->burst_lp_l);
        inst->burst_lp_r += burst_alpha * (n_raw * 0.92f - inst->burst_lp_r);

        float p_l = sinf(inst->tone_ph_l) * inst->pop_l * 0.58f + inst->burst_lp_l * 1.45f;
        float p_r = sinf(inst->tone_ph_r) * inst->pop_r * 0.58f + inst->burst_lp_r * 1.45f;

        float az = clampf(inst->pop_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float pan = clampf(0.5f + 0.45f * az, 0.03f, 0.97f);
        float elev = 1.0f + inst->pop_el * 0.14f * stereo_norm;
        int itd = (int)llroundf(az * (float)sr * 0.0008f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.16f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.16f;

        float raw_l = (p_l + d_itd_l) * (0.55f + 0.45f * cosf(pan * KI_HALF_PI) * elev);
        float raw_r = (p_r + d_itd_r) * (0.55f + 0.45f * sinf(pan * KI_HALF_PI) * (2.0f - elev));

        float spread = 0.25f + 0.45f * stereo_norm;
        float s_l = raw_l * (0.5f + spread * 0.5f) + raw_r * (0.5f - spread * 0.5f);
        float s_r = raw_r * (0.5f + spread * 0.5f) + raw_l * (0.5f - spread * 0.5f);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.055f + 0.16f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.095f + 0.22f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.12f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.16f + 0.42f * space_norm, 0.0f, 0.58f);
        float dry = 1.0f - 0.24f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.46f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.68f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.46f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.68f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float lp_alpha = clampf(KI_TWO_PI * (1800.0f + 2600.0f * (0.4f + 0.6f * burst_norm)) * inv_sr, 0.02f, 0.82f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-KI_TWO_PI * 20.0f * inv_sr);

        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.15f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.70f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.70f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ki_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ki_create,
    ki_destroy,
    ki_reset,
    ki_set_sample_rate,
    ki_get_io_spec,
    ki_get_param_count,
    ki_get_param_info,
    ki_set_param,
    ki_get_param,
    ki_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ki_api;
}
