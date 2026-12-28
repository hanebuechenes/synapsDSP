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

#define SUB_TWO_PI (6.28318530717958647692f)
#define SUB_HALF_PI (1.57079632679489661923f)
#define SUB_HEAD_RADIUS_M (0.0875f)
#define SUB_SOUND_SPEED_MPS (343.0f)
#define SUB_MAX_BUF_SEC (0.75f)

typedef enum sub_param_idx {
    PARAM_SUB_HZ = 0,
    PARAM_FIFTH = 1,
    PARAM_DRIP_RT = 2,
    PARAM_CAVE_LP = 3,
    PARAM_CAVE_SITE = 4,
    PARAM_SPACE = 5,
    PARAM_STEREO_W = 6,
    PARAM_LEVEL = 7,
    PARAM_COUNT = 8
} sub_param_idx_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float sub_phase;
    float sub_oct_phase;
    float fifth_phase;
    float fifth_det_phase;
    float drip_phase;
    float drip_env;
    float drip_freq;
    float drip_pan;
    float slow_drift_phase;
    float mode_phase;

    float svf_lp_l;
    float svf_bp_l;
    float svf_lp_r;
    float svf_bp_r;

    float out_lp_l;
    float out_lp_r;

    float* buf_l;
    float* buf_r;
    uint32_t buf_cap;
    uint32_t buf_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;

    uint8_t last_gate_high;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_sub_params[PARAM_COUNT] = {
    { 0u, "sub_hz",    "Sub Hz",     "Hz", "core", 26.0f,  120.0f,  46.0f,  0.1f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "fifth",     "Fifth",      "",   "core", 0.0f,   1.0f,    0.38f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "drip_rt",   "Drip Rate",  "",   "mod",  0.0f,   1.0f,    0.45f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "cave_lp",   "Cave LP",    "Hz", "dsp",  120.0f, 1800.0f, 520.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "cave_site", "Cave Site",  "",   "dsp",  0.0f,   3.0f,    1.0f,   1.0f,  0u, SYNAPS_DSP_PARAM_INTEGER },
    { 5u, "space",     "Space",      "",   "fx",   0.0f,   1.0f,    0.68f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 6u, "stereo_w",  "Stereo W",   "",   "fx",   0.0f,   1.0f,    0.72f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 7u, "level",     "Level",      "",   "out",  0.0f,   1.0f,    0.76f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, SUB_TWO_PI);
    if (x < 0.0f) x += SUB_TWO_PI;
    return x;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    return sign * (knee + span * (over / (over + span)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rand01_inst(synaps_dsp_instance_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rand_signed_inst(synaps_dsp_instance_t* inst) {
    return rand01_inst(inst) * 2.0f - 1.0f;
}

static inline float tap_read_linear(const float* buf, uint32_t cap, uint32_t write_idx, float delay_samples) {
    if (!buf || cap < 4u) return 0.0f;
    float max_d = (float)(cap - 3u);
    float d = clampf(delay_samples, 1.0f, max_d);
    uint32_t d_int = (uint32_t)d;
    float frac = d - (float)d_int;

    uint32_t idx0 = (write_idx + cap - d_int) % cap;
    uint32_t idx1 = (idx0 + cap - 1u) % cap;
    float s0 = buf[idx0];
    float s1 = buf[idx1];
    return s0 + frac * (s1 - s0);
}

static void trigger_drip_inst(synaps_dsp_instance_t* inst) {
    inst->drip_env = 1.0f;
    inst->drip_freq = 240.0f + rand01_inst(inst) * 720.0f;
    inst->drip_pan = clampf(rand_signed_inst(inst) * 0.92f, -0.95f, 0.95f);
}

static synaps_dsp_status_t sub_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = (inst->seed ^ 0x55621e4b91a3ULL);
    if (inst->rng_state == 0ULL) inst->rng_state = 0x55621e4bULL;

    inst->sub_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);
    inst->sub_oct_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);
    inst->fifth_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);
    inst->fifth_det_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);
    inst->drip_phase = 0.0f;
    inst->drip_env = 0.0f;
    inst->drip_freq = 420.0f;
    inst->drip_pan = rand_signed_inst(inst) * 0.75f;
    inst->slow_drift_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);
    inst->mode_phase = wrap_two_pi(rand01_inst(inst) * SUB_TWO_PI);

    inst->svf_lp_l = 0.0f;
    inst->svf_bp_l = 0.0f;
    inst->svf_lp_r = 0.0f;
    inst->svf_bp_r = 0.0f;

    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->last_gate_high = 0u;
    inst->buf_idx = 0u;

    if (inst->buf_l && inst->buf_cap > 0u) {
        memset(inst->buf_l, 0, (size_t)inst->buf_cap * sizeof(float));
    }
    if (inst->buf_r && inst->buf_cap > 0u) {
        memset(inst->buf_r, 0, (size_t)inst->buf_cap * sizeof(float));
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    trigger_drip_inst(inst);
    inst->drip_env = 0.55f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sub_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)SUB_MAX_BUF_SEC) + 128u;
    if (cap < 16384u) cap = 16384u;
    inst->buf_cap = cap;
    inst->buf_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->buf_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->buf_l || !inst->buf_r) {
        free(inst->buf_l);
        free(inst->buf_r);
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_sub_params[i].default_val;
    }
    sub_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void sub_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->buf_l);
    free(instance->buf_r);
    free(instance);
}

static synaps_dsp_status_t sub_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return sub_reset_internal(instance, seed);
}

static synaps_dsp_status_t sub_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)SUB_MAX_BUF_SEC) + 128u;
    if (cap < 16384u) cap = 16384u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl);
        free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->buf_l);
    free(instance->buf_r);
    instance->buf_l = nl;
    instance->buf_r = nr;
    instance->buf_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return sub_reset_internal(instance, instance->seed);
}

static void sub_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t sub_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sub_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_sub_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sub_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_sub_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float sub_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t sub_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : instance->sample_rate;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    uint32_t cap = instance->buf_cap;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    float smooth_a = clampf(1.0f - expf(-inv_sr / 0.015f), 0.0005f, 0.25f);
    float drip_decay = expf(-1.0f / (0.048f * (float)sr));
    float dc_pole = expf(-SUB_TWO_PI * 40.0f * inv_sr);

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if (ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) {
            trigger_drip_inst(instance);
        } else if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float freq = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (freq > 120.0f) freq *= 0.5f;
                while (freq < 26.0f) freq *= 2.0f;
                instance->params[PARAM_SUB_HZ] = clampf(freq, 26.0f, 120.0f);
            }
            trigger_drip_inst(instance);
        }
    }

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_a;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        uint8_t gate_high = (fabsf(m2) > 0.82f) ? 1u : 0u;
        if (gate_high && !instance->last_gate_high) {
            trigger_drip_inst(instance);
        }
        instance->last_gate_high = gate_high;

        float sub_hz = clampf(instance->smooth[PARAM_SUB_HZ] * powf(2.0f, m0 * 0.45f), 26.0f, 120.0f);
        float fifth_n = clampf(instance->smooth[PARAM_FIFTH] + 0.25f * m1, 0.0f, 1.0f);
        float drip_n = clampf(instance->smooth[PARAM_DRIP_RT] + 0.25f * m2, 0.0f, 1.0f);
        float cave_lp_hz = clampf(instance->smooth[PARAM_CAVE_LP] * powf(2.0f, m1 * 0.50f), 120.0f, 1800.0f);
        int site = (int)lroundf(clampf(instance->smooth[PARAM_CAVE_SITE], 0.0f, 3.0f));
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.20f * m3, 0.0f, 1.0f);
        float stereo_n = clampf(instance->smooth[PARAM_STEREO_W] + 0.20f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_n <= 0.005f) level_n = 0.0f;

        /* Standort-Charakteristik: 0=Spalt, 1=Kaverne, 2=Schacht, 3=Gewölbe */
        float site_fb_scale = 1.0f;
        float site_echo_scale = 1.0f;
        float site_formant_hz = 420.0f;
        float site_formant_gain = 0.14f;
        switch (site) {
            case 0: /* Spalt: engere Reflexionen, gerichteter Druck */
                site_fb_scale = 0.82f;
                site_echo_scale = 0.68f;
                site_formant_hz = 290.0f;
                site_formant_gain = 0.18f;
                break;
            case 1: /* Kaverne: ausgewogene Tiefe */
                site_fb_scale = 1.00f;
                site_echo_scale = 1.00f;
                site_formant_hz = 410.0f;
                site_formant_gain = 0.14f;
                break;
            case 2: /* Schacht: längere Längsreflexionen */
                site_fb_scale = 1.12f;
                site_echo_scale = 1.24f;
                site_formant_hz = 340.0f;
                site_formant_gain = 0.16f;
                break;
            default: /* Gewölbe: weite, diffuse Rückwürfe */
                site_fb_scale = 1.18f;
                site_echo_scale = 1.38f;
                site_formant_hz = 520.0f;
                site_formant_gain = 0.12f;
                break;
        }

        if (rand01_inst(instance) < (0.14f + drip_n * 2.6f) * inv_sr) {
            trigger_drip_inst(instance);
        }

        instance->slow_drift_phase = wrap_two_pi(instance->slow_drift_phase + SUB_TWO_PI * (0.025f + 0.12f * drip_n) * inv_sr);
        instance->mode_phase = wrap_two_pi(instance->mode_phase + SUB_TWO_PI * (0.07f + 0.22f * fifth_n) * inv_sr);

        float drift_l = 1.0f + 0.007f * sinf(instance->slow_drift_phase);
        float drift_r = 1.0f + 0.007f * cosf(instance->slow_drift_phase * 0.83f + 0.6f);

        float sub_hz_l = clampf(sub_hz * drift_l, 20.0f, 160.0f);
        float sub_hz_r = clampf(sub_hz * drift_r * (1.0f + 0.004f * fifth_n), 20.0f, 160.0f);
        (void)sub_hz_r;
        float sub_oct_hz = clampf(sub_hz * 0.5f * drift_l, 13.0f, 80.0f);
        float fifth_hz_l = clampf(sub_hz * 1.4983f * drift_l, 30.0f, 240.0f);
        float fifth_hz_r = clampf(sub_hz * 1.4983f * drift_r * 1.0035f, 30.0f, 240.0f);

        instance->sub_phase = wrap_two_pi(instance->sub_phase + SUB_TWO_PI * sub_hz_l * inv_sr);
        instance->sub_oct_phase = wrap_two_pi(instance->sub_oct_phase + SUB_TWO_PI * sub_oct_hz * inv_sr);
        instance->fifth_phase = wrap_two_pi(instance->fifth_phase + SUB_TWO_PI * fifth_hz_l * inv_sr);
        instance->fifth_det_phase = wrap_two_pi(instance->fifth_det_phase + SUB_TWO_PI * fifth_hz_r * inv_sr);

        /* Mehrere Lagen: Sub-Fundament + Sub-Oktave + Quinte mit leichter Detune-Schwebung */
        float fund_l = soft_clip(sinf(instance->sub_phase) * (1.25f + 0.35f * fifth_n), 1.0f);
        float fund_r = soft_clip(sinf(instance->sub_phase + 0.12f * stereo_n) * (1.25f + 0.35f * fifth_n), 1.0f);
        float oct_sub = soft_clip(sinf(instance->sub_oct_phase) * 1.35f, 1.0f) * 0.26f;
        float q_l = sinf(instance->fifth_phase) * (0.14f * fifth_n);
        float q_r = sinf(instance->fifth_det_phase) * (0.14f * fifth_n);

        /* Tropfen-Impuls mit Frequenz-Sweep und ITD/ILD-Ortung */
        instance->drip_env *= drip_decay;
        if (fabsf(instance->drip_env) < 1e-12f) instance->drip_env = 0.0f;
        float drip_f = clampf(instance->drip_freq * (0.75f + 0.65f * instance->drip_env), 55.0f, 3600.0f);
        instance->drip_phase = wrap_two_pi(instance->drip_phase + SUB_TWO_PI * drip_f * inv_sr);
        float drip_sig = sinf(instance->drip_phase) * instance->drip_env * 0.20f * drip_n;

        float az = clampf(instance->drip_pan * (0.20f + 0.80f * stereo_n), -1.0f, 1.0f);
        float theta = az * SUB_HALF_PI;
        float itd_sec = (SUB_HEAD_RADIUS_M / SUB_SOUND_SPEED_MPS) * (theta + sinf(theta));
        float itd_samples = itd_sec * (float)sr;

        float pan_pos = 0.5f * (1.0f + az);
        float ild_l = cosf(pan_pos * SUB_HALF_PI);
        float ild_r = sinf(pan_pos * SUB_HALF_PI);

        float drip_delayed_l = (itd_samples > 0.0f)
            ? tap_read_linear(instance->buf_l, cap, instance->buf_idx, itd_samples) * 0.25f
            : 0.0f;
        float drip_delayed_r = (itd_samples < 0.0f)
            ? tap_read_linear(instance->buf_r, cap, instance->buf_idx, -itd_samples) * 0.25f
            : 0.0f;

        float src_l = fund_l * 0.36f + oct_sub + q_l + drip_sig * ild_l * 1.35f + drip_delayed_l;
        float src_r = fund_r * 0.36f + oct_sub + q_r + drip_sig * ild_r * 1.35f + drip_delayed_r;

        /* Mehr-Tap-Echo / Diffus-Netzwerk für Raumtiefe */
        float t1_l = (float)sr * (0.048f + 0.095f * space_n) * site_echo_scale;
        float t1_r = (float)sr * (0.079f + 0.125f * space_n) * site_echo_scale;
        float t2_l = (float)sr * (0.145f + 0.180f * space_n) * site_echo_scale;
        float t2_r = (float)sr * (0.190f + 0.220f * space_n) * site_echo_scale;

        float e1_l = tap_read_linear(instance->buf_l, cap, instance->buf_idx, t1_l);
        float e1_r = tap_read_linear(instance->buf_r, cap, instance->buf_idx, t1_r);
        float e2_l = tap_read_linear(instance->buf_l, cap, instance->buf_idx, t2_l);
        float e2_r = tap_read_linear(instance->buf_r, cap, instance->buf_idx, t2_r);

        float fb = clampf((0.18f + 0.34f * space_n) * site_fb_scale, 0.0f, 0.56f);
        float wet = clampf((0.16f + 0.40f * space_n) * (0.85f + 0.15f * site_echo_scale), 0.0f, 0.58f);
        float dry = 1.0f - 0.25f * wet;

        instance->buf_l[instance->buf_idx] = soft_clip(src_l * 0.44f + (e1_r * 0.70f + e2_l * 0.30f) * fb, 0.68f);
        instance->buf_r[instance->buf_idx] = soft_clip(src_r * 0.44f + (e1_l * 0.70f + e2_r * 0.30f) * fb, 0.68f);
        instance->buf_idx = (instance->buf_idx + 1u) % cap;

        float diff_l = 0.65f * e1_l + 0.35f * e2_r;
        float diff_r = 0.65f * e1_r + 0.35f * e2_l;

        float mix_l = src_l * dry + diff_l * wet;
        float mix_r = src_r * dry + diff_r * wet;

        /* Sanfte Hohlraum-Resonanz (SVF Bandpass/Lowpass) + Kavernen-Lowpass */
        float res_hz = clampf(site_formant_hz * (0.85f + 0.30f * sinf(instance->mode_phase)), 120.0f, 1800.0f);
        float f_res = clampf(SUB_TWO_PI * res_hz * inv_sr, 0.002f, 0.35f);
        float q_damp = 0.24f;

        instance->svf_bp_l += f_res * (mix_l - instance->svf_lp_l - q_damp * instance->svf_bp_l);
        instance->svf_lp_l += f_res * instance->svf_bp_l;
        instance->svf_bp_r += f_res * (mix_r - instance->svf_lp_r - q_damp * instance->svf_bp_r);
        instance->svf_lp_r += f_res * instance->svf_bp_r;

        float shaped_l = mix_l + instance->svf_bp_l * site_formant_gain;
        float shaped_r = mix_r + instance->svf_bp_r * site_formant_gain;

        /* Richtungsabhängige Höhenabschattung (ILD-Filter) */
        float lp_l_hz = clampf(cave_lp_hz * (1.0f - 0.22f * stereo_n * clampf(-az, 0.0f, 1.0f)), 110.0f, 2200.0f);
        float lp_r_hz = clampf(cave_lp_hz * (1.0f - 0.22f * stereo_n * clampf(az, 0.0f, 1.0f)), 110.0f, 2200.0f);
        float a_l = clampf(SUB_TWO_PI * lp_l_hz * inv_sr, 0.005f, 0.70f);
        float a_r = clampf(SUB_TWO_PI * lp_r_hz * inv_sr, 0.005f, 0.70f);

        instance->out_lp_l += a_l * (shaped_l - instance->out_lp_l);
        instance->out_lp_r += a_r * (shaped_r - instance->out_lp_r);

        float dc_l = instance->out_lp_l - instance->dc_x_l + dc_pole * instance->dc_y_l;
        if (fabsf(dc_l) < 1e-20f) dc_l = 0.0f;
        instance->dc_x_l = instance->out_lp_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = instance->out_lp_r - instance->dc_x_r + dc_pole * instance->dc_y_r;
        if (fabsf(dc_r_val) < 1e-20f) dc_r_val = 0.0f;
        instance->dc_x_r = instance->out_lp_r;
        instance->dc_y_r = dc_r_val;

        static float dc2_xl = 0.0f, dc2_yl = 0.0f, dc2_xr = 0.0f, dc2_yr = 0.0f;
        const float dc2_pole = 0.9992f;
        float dc2_l = dc_l - dc2_xl + dc2_pole * dc2_yl;
        if (fabsf(dc2_l) < 1e-20f) dc2_l = 0.0f;
        dc2_xl = dc_l;
        dc2_yl = dc2_l;

        float dc2_r = dc_r_val - dc2_xr + dc2_pole * dc2_yr;
        if (fabsf(dc2_r) < 1e-20f) dc2_r = 0.0f;
        dc2_xr = dc_r_val;
        dc2_yr = dc2_r;

        float gain = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.75f) * 1.50f);
        out_l[i] = clampf(soft_clip(dc2_l * gain, 0.90f), -0.98f, 0.98f);
        out_r[i] = clampf(soft_clip(dc2_r * gain, 0.90f), -0.98f, 0.98f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_sub_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sub_create,
    sub_destroy,
    sub_reset,
    sub_set_sample_rate,
    sub_get_io_spec,
    sub_get_param_count,
    sub_get_param_info,
    sub_set_param,
    sub_get_param,
    sub_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_sub_api;
}
