#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define JG_TWO_PI 6.28318530717958647692f
#define JG_HALF_PI 1.57079632679489661923f
#define JG_DEFAULT_SEED 1337ULL
#define JG_MAX_ECHO_SEC 1.40f

typedef enum jg_param_idx {
    PARAM_RATE = 0,
    PARAM_CHIRP,
    PARAM_PITCH_HZ,
    PARAM_HUMIDITY,
    PARAM_SWEEP_AMT,
    PARAM_AMBIENT_LP,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} jg_param_idx_t;

typedef struct jg_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float pulse_timer;
    float next_interval;
    float chirp_phase;
    float chirp_env;
    float chirp_hz;
    float chirp_az;
    float chirp_el;
    float amb_phase;

    float lp_l;
    float lp_r;
    float hum_lp_l;
    float hum_lp_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} jg_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "rate",       "Rate",       "",   "Jungle", 0.0f,   1.0f,     0.50f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "chirp",      "Chirp",      "",   "Jungle", 0.0f,   1.0f,     0.55f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "pitch_hz",   "Pitch Hz",   "Hz", "Jungle", 250.0f, 2800.0f,  1100.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "humidity",   "Humidity",   "",   "Space",  0.0f,   1.0f,     0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "sweep_amt",  "Sweep Amt",  "",   "Jungle", 0.0f,   1.0f,     0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "ambient_lp", "Ambient LP", "Hz", "Filter", 160.0f, 2400.0f,  680.0f,  5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "echo_fb",    "Echo FB",    "",   "Space",  0.0f,   1.0f,     0.38f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "space",      "Space",      "",   "Space",  0.0f,   1.0f,     0.50f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,   1.0f,     0.80f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,     0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, JG_TWO_PI);
    if (x < 0.0f) x += JG_TWO_PI;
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

static float rng01(jg_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(jg_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(jg_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void jg_trigger_pulse(jg_inst_t* inst, float strength) {
    float base = clampf(inst->smooth[PARAM_PITCH_HZ], 250.0f, 2800.0f);
    inst->chirp_env = clampf(fmaxf(inst->chirp_env * 0.3f, strength * rng_range(inst, 0.65f, 1.15f)), 0.2f, 1.0f);
    inst->chirp_hz = clampf(base * rng_range(inst, 0.65f, 1.55f), 180.0f, 4600.0f);
    inst->chirp_az = rng_range(inst, -0.95f, 0.95f);
    inst->chirp_el = rng_range(inst, -0.8f, 0.8f);
    inst->chirp_phase = 0.0f;
}

static synaps_dsp_status_t jg_realloc_echo(jg_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)JG_MAX_ECHO_SEC) + 128u;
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

static void jg_reset_state(jg_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : JG_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pulse_timer = 0.0f;
    inst->next_interval = rng_range(inst, 0.25f, 0.95f);
    inst->chirp_phase = wrap_two_pi(rng_range(inst, 0.0f, JG_TWO_PI));
    inst->chirp_env = 0.0f;
    inst->chirp_hz = 1100.0f;
    inst->chirp_az = rng_signed(inst) * 0.8f;
    inst->chirp_el = rng_signed(inst) * 0.7f;
    inst->amb_phase = wrap_two_pi(rng_range(inst, 0.0f, JG_TWO_PI));

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->hum_lp_l = 0.0f;
    inst->hum_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }

    jg_trigger_pulse(inst, 0.75f);
}

static synaps_dsp_status_t jg_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    jg_inst_t* inst = (jg_inst_t*)calloc(1, sizeof(jg_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (jg_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    jg_reset_state(inst, JG_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void jg_destroy(synaps_dsp_instance_t* instance) {
    jg_inst_t* inst = (jg_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t jg_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    jg_reset_state((jg_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jg_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)instance;
    if (jg_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    jg_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void jg_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const jg_inst_t* inst = (const jg_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t jg_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t jg_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jg_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float jg_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const jg_inst_t* inst = (const jg_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t jg_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                jg_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                jg_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                jg_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)instance;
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
    float smooth_coeff = clampf(JG_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float decay = expf(-inv_sr / rng_range(inst, 0.04f, 0.095f));

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->chirp_env < 0.25f) {
            jg_trigger_pulse(inst, rng_range(inst, 0.80f, 1.15f));
        }

        float rate_norm   = clampf(inst->smooth[PARAM_RATE]       + cv1 * 0.15f, 0.0f, 1.0f);
        float chirp_norm  = clampf(inst->smooth[PARAM_CHIRP]      + cv2 * 0.15f, 0.0f, 1.0f);
        float hum_norm    = clampf(inst->smooth[PARAM_HUMIDITY]   + cv3 * 0.10f, 0.0f, 1.0f);
        float sweep_amt   = clampf(inst->smooth[PARAM_SWEEP_AMT]  + cv2 * 0.12f, 0.0f, 1.0f);
        float amb_lp_hz   = clampf(inst->smooth[PARAM_AMBIENT_LP] + cv0 * 200.0f, 160.0f, 2400.0f);
        float echo_fb_n   = clampf(inst->smooth[PARAM_ECHO_FB]    + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm  = clampf(inst->smooth[PARAM_SPACE]      + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]      + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float rate_scale = 0.3f + powf(rate_norm, 1.1f) * 2.8f;
        inst->pulse_timer += inv_sr * rate_scale;
        if (inst->pulse_timer >= inst->next_interval) {
            inst->pulse_timer = 0.0f;
            if (rng01(inst) < (0.35f + 0.65f * chirp_norm)) {
                jg_trigger_pulse(inst, rng_range(inst, 0.55f, 1.15f));
            }
            inst->next_interval = rng_range(inst, 0.20f, 1.15f) / (0.65f + rate_norm * 0.85f);
        }

        inst->amb_phase = wrap_two_pi(inst->amb_phase + JG_TWO_PI * (0.04f + 0.14f * hum_norm) * inv_sr);

        inst->chirp_env *= decay;
        if (fabsf(inst->chirp_env) < 1e-12f) inst->chirp_env = 0.0f;

        float inst_hz = clampf(inst->chirp_hz * (1.0f + (1.0f - inst->chirp_env) * (0.15f + 0.75f * sweep_amt) + rng_signed(inst) * 0.01f), 120.0f, 5200.0f);
        inst->chirp_phase = wrap_two_pi(inst->chirp_phase + JG_TWO_PI * inst_hz * inv_sr);

        float az = clampf(inst->chirp_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float pan = clampf(0.5f + 0.45f * az, 0.03f, 0.97f);
        float elev = 1.0f + inst->chirp_el * 0.14f * stereo_norm;
        float g_l = cosf(pan * JG_HALF_PI) * elev;
        float g_r = sinf(pan * JG_HALF_PI) * (2.0f - elev);
        int itd = (int)llroundf(az * (float)sr * 0.0008f);

        float tone = sinf(inst->chirp_phase) * inst->chirp_env * (0.16f + 0.32f * chirp_norm);
        float hum_alpha = clampf(JG_TWO_PI * clampf(amb_lp_hz * (0.6f + 0.8f * hum_norm), 120.0f, 3200.0f) * inv_sr, 0.005f, 0.50f);
        float mist_raw = rng_signed(inst) * (0.02f + 0.08f * hum_norm) * (0.6f + 0.4f * sinf(inst->amb_phase));
        inst->hum_lp_l += hum_alpha * (mist_raw - inst->hum_lp_l);
        inst->hum_lp_r += hum_alpha * (-mist_raw * 0.85f - inst->hum_lp_r);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->echo_l[(inst->echo_idx + echo_len - (off_l % echo_len)) % echo_len] * 0.18f;
        float d_itd_r = inst->echo_r[(inst->echo_idx + echo_len - (off_r % echo_len)) % echo_len] * 0.18f;

        float s_l = (tone + d_itd_l) * g_l + inst->hum_lp_l;
        float s_r = (tone + d_itd_r) * g_r + inst->hum_lp_r;

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.045f + 0.18f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.075f + 0.24f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.10f + 0.22f * space_norm + 0.30f * echo_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.12f + 0.42f * space_norm, 0.0f, 0.58f);
        float dry = 1.0f - 0.22f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_l[inst->echo_idx] = soft_clip(s_l * 0.46f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.68f);
        inst->echo_r[inst->echo_idx] = soft_clip(s_r * 0.46f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.68f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float lp_alpha = clampf(JG_TWO_PI * (1400.0f + 2600.0f * hum_norm) * inv_sr, 0.02f, 0.78f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-JG_TWO_PI * 20.0f * inv_sr);
        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_jg_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    jg_create,
    jg_destroy,
    jg_reset,
    jg_set_sample_rate,
    jg_get_io_spec,
    jg_get_param_count,
    jg_get_param_info,
    jg_set_param,
    jg_get_param,
    jg_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_jg_api;
}
