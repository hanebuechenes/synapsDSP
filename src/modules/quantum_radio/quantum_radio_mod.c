#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define QR_TWO_PI 6.28318530717958647692f
#define QR_DEFAULT_SEED 1337ULL
#define QR_NUM_NOTES 8u
#define QR_MAX_ECHO_SEC 0.22f

typedef enum qr_param_idx {
    PARAM_TUNING = 0,
    PARAM_FADING,
    PARAM_CW_RTTY,
    PARAM_SSB_VOX,
    PARAM_STATIC_AMT,
    PARAM_NUM_STN,
    PARAM_BAND_BW,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} qr_param_idx_t;

typedef struct qr_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint32_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float fade_phase_a;
    float fade_phase_b;

    float cw_phase;
    float cw_env;
    float cw_timer;
    int cw_bursts_left;

    float rtty_phase;
    float rtty_timer;
    int rtty_bit;

    float ssb_phase;
    float ssb_form_lp;
    float ssb_env;

    float num_phase;
    float num_env;
    float num_timer;
    uint32_t num_step_idx;

    float ping_env;

    float lp_l;
    float lp_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} qr_inst_t;

static const float g_number_notes_hz[QR_NUM_NOTES] = {
    392.00f, 440.00f, 349.23f, 293.66f,
    392.00f, 523.25f, 440.00f, 196.00f
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "tuning",     "Tuning",     "",   "RF",     0.0f, 1.0f, 0.36f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "fading",     "Fading",     "",   "RF",     0.0f, 1.0f, 0.54f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "cw_rtty",    "CW / RTTY",  "",   "Modes",  0.0f, 1.0f, 0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "ssb_vox",    "SSB Vox",    "",   "Modes",  0.0f, 1.0f, 0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "static_amt", "Static Amt", "",   "Noise",  0.0f, 1.0f, 0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "num_stn",    "Num Stn",    "",   "Modes",  0.0f, 1.0f, 0.44f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "band_bw",    "Band BW",    "",   "Filter", 0.0f, 1.0f, 0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",      "Space",      "",   "Space",  0.0f, 1.0f, 0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f, 1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",      "Level",      "",   "Output", 0.0f, 1.0f, 0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, QR_TWO_PI);
    if (x < 0.0f) x += QR_TWO_PI;
    return x;
}

static float level_soft_limit(float x, float ceiling) {
    if (!isfinite(x)) return 0.0f;
    float lim = (ceiling > 0.05f) ? ceiling : 0.05f;
    float ax = fabsf(x);
    float knee = lim * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span)));
}

static float qr_rand01(qr_inst_t* inst) {
    inst->rng_state = 1664525u * inst->rng_state + 1013904223u;
    return (float)inst->rng_state / 4294967296.0f;
}

static float qr_rand_signed(qr_inst_t* inst) {
    return qr_rand01(inst) * 2.0f - 1.0f;
}

static void qr_trigger_ping(qr_inst_t* inst, float strength) {
    float s = clampf(strength, 0.10f, 1.0f);
    if (s > inst->ping_env) inst->ping_env = s;
    inst->cw_bursts_left = 3 + (int)floorf(qr_rand01(inst) * 5.0f);
    inst->cw_timer = 0.01f;
    float n_target = 0.70f * s;
    if (n_target > inst->num_env) inst->num_env = n_target;
    float s_target = 0.65f * s;
    if (s_target > inst->ssb_env) inst->ssb_env = s_target;
}

static synaps_dsp_status_t qr_realloc_echo(qr_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)QR_MAX_ECHO_SEC) + 64u;
    if (len < 8192u) len = 8192u;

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

static void qr_reset_state(qr_inst_t* inst, uint64_t seed) {
    uint64_t s = (seed != 0ULL) ? seed : QR_DEFAULT_SEED;
    inst->seed = s;
    uint32_t mix = (uint32_t)((s ^ (s >> 32)) * 2654435761u);
    inst->rng_state = (mix != 0u) ? (mix ^ 0x51a79c3du) : 0x51a79c3du;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->fade_phase_a = 0.3f;
    inst->fade_phase_b = 2.1f;

    inst->cw_phase = 0.0f;
    inst->cw_env = 0.0f;
    inst->cw_timer = 0.05f;
    inst->cw_bursts_left = 3;

    inst->rtty_phase = 0.0f;
    inst->rtty_timer = 0.02f;
    inst->rtty_bit = 0;

    inst->ssb_phase = 0.0f;
    inst->ssb_form_lp = 0.0f;
    inst->ssb_env = 0.25f;

    inst->num_phase = 0.0f;
    inst->num_env = 0.35f;
    inst->num_timer = 0.12f;
    inst->num_step_idx = 0u;
    inst->ping_env = 0.20f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }
}

static synaps_dsp_status_t qr_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    qr_inst_t* inst = (qr_inst_t*)calloc(1, sizeof(qr_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (qr_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    qr_reset_state(inst, QR_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void qr_destroy(synaps_dsp_instance_t* instance) {
    qr_inst_t* inst = (qr_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t qr_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    qr_reset_state((qr_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t qr_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    qr_inst_t* inst = (qr_inst_t*)instance;
    if (qr_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    qr_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void qr_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const qr_inst_t* inst = (const qr_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t qr_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t qr_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t qr_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    qr_inst_t* inst = (qr_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float qr_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const qr_inst_t* inst = (const qr_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t qr_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                qr_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                qr_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                qr_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    qr_inst_t* inst = (qr_inst_t*)instance;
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
    float max_tap = (float)(echo_len - 16u);
    float smooth_coeff = clampf(QR_TWO_PI * 30.0f * inv_sr, 0.001f, 0.25f);
    float cw_dec = expf(-1.0f / fmaxf(0.035f * (float)sr, 1.0f));
    float num_dec = expf(-1.0f / fmaxf(0.220f * (float)sr, 1.0f));

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv2 > 0.85f || cv1 > 0.90f) && inst->ping_env < 0.20f) {
            qr_trigger_ping(inst, 0.80f);
        }

        float tune_norm   = clampf(inst->smooth[PARAM_TUNING]     + cv0 * 0.20f, 0.0f, 1.0f);
        float fade_norm   = clampf(inst->smooth[PARAM_FADING]     + cv1 * 0.15f, 0.0f, 1.0f);
        float cw_norm     = clampf(inst->smooth[PARAM_CW_RTTY]    + cv1 * 0.12f, 0.0f, 1.0f);
        float ssb_norm    = clampf(inst->smooth[PARAM_SSB_VOX]    + cv2 * 0.12f, 0.0f, 1.0f);
        float static_norm = clampf(inst->smooth[PARAM_STATIC_AMT] + cv2 * 0.12f, 0.0f, 1.0f);
        float num_norm    = clampf(inst->smooth[PARAM_NUM_STN]    + cv3 * 0.15f, 0.0f, 1.0f);
        float bw_norm     = clampf(inst->smooth[PARAM_BAND_BW]    + cv0 * 0.15f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]      + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float virtual_freq_mhz = 3.5f + tune_norm * 15.0f;
        float station_peak = powf(0.5f + 0.5f * cosf(tune_norm * 37.69911f), 4.0f);

        inst->fade_phase_a = wrap_two_pi(inst->fade_phase_a + QR_TWO_PI * (0.08f + fade_norm * 0.65f) * inv_sr);
        inst->fade_phase_b = wrap_two_pi(inst->fade_phase_b + QR_TWO_PI * (0.19f + fade_norm * 1.15f) * inv_sr);

        float qsb_fade = clampf(
            1.0f - fade_norm * (0.45f - 0.25f * sinf(inst->fade_phase_a) - 0.20f * cosf(inst->fade_phase_b)),
            0.15f, 1.15f
        );

        inst->cw_timer -= inv_sr;
        if (inst->cw_timer <= 0.0f) {
            if (inst->cw_bursts_left > 0) {
                inst->cw_env = 0.85f;
                inst->cw_timer = 0.045f + qr_rand01(inst) * 0.13f;
                inst->cw_bursts_left--;
            } else {
                inst->cw_env *= 0.25f;
                inst->cw_timer = 0.22f + qr_rand01(inst) * (0.75f * (1.0f - cw_norm * 0.60f));
                if (qr_rand01(inst) < (0.25f + cw_norm * 0.65f)) {
                    inst->cw_bursts_left = 2 + (int)floorf(qr_rand01(inst) * 5.0f);
                }
            }
        }

        inst->rtty_timer -= inv_sr;
        if (inst->rtty_timer <= 0.0f) {
            inst->rtty_timer = 0.022f + (1.0f - tune_norm) * 0.012f;
            inst->rtty_bit = (qr_rand01(inst) < 0.5f) ? 1 : 0;
        }

        float ssb_target = (0.5f + 0.5f * sinf(inst->fade_phase_b * 2.3f + tune_norm * 12.0f));
        inst->ssb_env += (ssb_target - inst->ssb_env) * clampf(8.0f * inv_sr, 0.0f, 0.40f);
        inst->ssb_env = clampf(inst->ssb_env * (0.45f + 0.55f * station_peak), 0.0f, 1.0f);

        inst->num_timer -= inv_sr;
        if (inst->num_timer <= 0.0f) {
            inst->num_timer = 0.28f + (1.0f - cw_norm) * 0.14f;
            inst->num_step_idx = (inst->num_step_idx + 1u) % QR_NUM_NOTES;
            inst->num_env = 0.85f * (0.45f + 0.55f * station_peak);
        }

        inst->ping_env *= clampf(1.0f - 2.2f * inv_sr, 0.70f, 0.9995f);
        if (fabsf(inst->ping_env) < 1e-12f) inst->ping_env = 0.0f;

        float cw_hz = 560.0f + fmodf(virtual_freq_mhz * 97.0f, 420.0f);
        float rtty_hz = (inst->rtty_bit != 0) ? 1120.0f : 950.0f;
        float num_hz = g_number_notes_hz[inst->num_step_idx] * (0.94f + 0.12f * station_peak);

        float white = qr_rand_signed(inst);
        float crackle = (qr_rand01(inst) < (0.0012f + static_norm * 0.008f)) ? (qr_rand_signed(inst) * 0.90f) : 0.0f;
        float sig_static = (white * 0.25f + crackle) * (0.12f + 0.88f * static_norm);

        inst->cw_phase = wrap_two_pi(inst->cw_phase + QR_TWO_PI * cw_hz * inv_sr);
        inst->cw_env *= cw_dec;
        if (fabsf(inst->cw_env) < 1e-12f) inst->cw_env = 0.0f;

        inst->rtty_phase = wrap_two_pi(inst->rtty_phase + QR_TWO_PI * rtty_hz * inv_sr);
        float sig_cw_rtty = (sinf(inst->cw_phase) * inst->cw_env * 0.45f + sinf(inst->rtty_phase) * 0.16f) * cw_norm;

        float vox_hz = 115.0f + 45.0f * sinf(inst->fade_phase_a * 3.0f);
        inst->ssb_phase = wrap_two_pi(inst->ssb_phase + QR_TWO_PI * vox_hz * inv_sr);
        float vox_pulse = (inst->ssb_phase < 0.35f) ? (white * 0.85f) : (white * 0.12f);
        float formant_hz = 480.0f + 620.0f * (0.5f + 0.5f * sinf(inst->fade_phase_b * 1.7f));
        float f_alpha = clampf((QR_TWO_PI * formant_hz) / ((float)sr + QR_TWO_PI * formant_hz), 0.005f, 0.60f);
        inst->ssb_form_lp += f_alpha * (vox_pulse - inst->ssb_form_lp);
        float sig_ssb = (vox_pulse - inst->ssb_form_lp * 0.65f) * inst->ssb_env * ssb_norm * 0.75f;

        inst->num_phase = wrap_two_pi(inst->num_phase + QR_TWO_PI * num_hz * inv_sr);
        inst->num_env *= num_dec;
        if (fabsf(inst->num_env) < 1e-12f) inst->num_env = 0.0f;
        float gong_harm = sinf(inst->num_phase * 2.0f) * 0.25f + sinf(inst->num_phase * 2.76f) * 0.12f;
        float sig_num = (sinf(inst->num_phase) * 0.75f + gong_harm) * inst->num_env * num_norm * 0.32f;

        float ping_boost = 1.0f + inst->ping_env * 0.65f;
        float mono = (sig_static + (sig_cw_rtty + sig_ssb + sig_num) * qsb_fade * ping_boost) * 0.85f;

        float pan = clampf(0.50f + 0.42f * sinf(inst->fade_phase_a) * stereo_norm, 0.05f, 0.95f);
        float in_l = mono * (1.0f - pan) * 1.35f;
        float in_r = mono * pan * 1.35f;

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.045f + 0.055f * space_norm), 32.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.070f + 0.065f * space_norm), 32.0f, max_tap);
        float echo_fb = clampf(0.12f + 0.30f * space_norm, 0.0f, 0.45f);
        float echo_wet = clampf(0.08f + 0.34f * space_norm, 0.0f, 0.45f);
        float dry = 1.0f - 0.25f * echo_wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = level_soft_limit(in_l * 0.45f + d_r * echo_fb, 0.65f);
        inst->echo_r[inst->echo_idx] = level_soft_limit(in_r * 0.45f + d_l * echo_fb, 0.65f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float bw_hz = clampf(350.0f + bw_norm * 3800.0f, 220.0f, 6500.0f);
        float lp_alpha = clampf((QR_TWO_PI * bw_hz) / ((float)sr + QR_TWO_PI * bw_hz), 0.005f, 0.85f);
        inst->lp_l += lp_alpha * ((in_l * dry + d_l * echo_wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((in_r * dry + d_r * echo_wet) - inst->lp_r);

        float dc_r = expf(-QR_TWO_PI * 20.0f * inv_sr);
        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = level_soft_limit(dc_l * out_gain, 0.72f);
        out_r[i] = level_soft_limit(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_qr_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    qr_create,
    qr_destroy,
    qr_reset,
    qr_set_sample_rate,
    qr_get_io_spec,
    qr_get_param_count,
    qr_get_param_info,
    qr_set_param,
    qr_get_param,
    qr_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_qr_api;
}
