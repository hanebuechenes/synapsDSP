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

#define MAG_TWO_PI (6.28318530717958647692f)
#define MAG_HALF_PI (1.57079632679489661923f)
#define MAG_HEAD_RADIUS_M (0.0875f)
#define MAG_SOUND_SPEED_MPS (343.0f)
#define MAG_MAX_BUF_SEC (1.6f)

typedef enum mag_param_idx {
    PARAM_LAVA_SPD = 0,
    PARAM_CRACKLE = 1,
    PARAM_PLASMA = 2,
    PARAM_HEAT_LP = 3,
    PARAM_PLASMA_HZ = 4,
    PARAM_ERUPT_DEC = 5,
    PARAM_MAGMA_ZONE = 6,
    PARAM_ECHO_FB = 7,
    PARAM_SPACE = 8,
    PARAM_STEREO_W = 9,
    PARAM_LEVEL = 10,
    PARAM_COUNT = 11
} mag_param_idx_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float lava_phase;
    float lava_sub_phase;
    float mantle_phase;
    float plasma_phase;
    float arc_phase;
    float slow_phase;

    float crackle_env;
    float erupt_env;
    float spark_az;
    float plasma_el;

    float svf_lp_l;
    float svf_bp_l;
    float svf_lp_r;
    float svf_bp_r;

    float lp_l;
    float lp_r;

    float* buf_l;
    float* buf_r;
    uint32_t buf_cap;
    uint32_t buf_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float fb_dc_xl; float fb_dc_yl; float fb_dc_xr; float fb_dc_yr;
    float dc2_xl; float dc2_yl; float dc2_xr; float dc2_yr;

    uint8_t last_gate_high;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_mag_params[PARAM_COUNT] = {
    { 0u,  "lava_spd",   "Lava Speed",  "",   "core", 0.0f,   1.0f,    0.42f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 1u,  "crackle",    "Crackle",     "",   "dsp",  0.0f,   1.0f,    0.55f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "plasma",     "Plasma",      "",   "dsp",  0.0f,   1.0f,    0.40f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "heat_lp",    "Heat LP",     "Hz", "dsp",  160.0f, 3200.0f, 950.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "plasma_hz",  "Plasma Hz",   "Hz", "mod",  240.0f, 3600.0f, 880.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "erupt_dec",  "Erupt Decay", "",   "mod",  0.0f,   1.0f,    0.45f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "magma_zone", "Magma Zone",  "",   "dsp",  0.0f,   3.0f,    1.0f,   1.0f,  0u, SYNAPS_DSP_PARAM_INTEGER },
    { 7u,  "echo_fb",    "Echo FB",     "",   "fx",   0.0f,   1.0f,    0.36f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "space",      "Space",       "",   "fx",   0.0f,   1.0f,    0.52f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "stereo_w",   "Stereo W",    "",   "fx",   0.0f,   1.0f,    0.75f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",      "Level",       "",   "out",  0.0f,   1.0f,    0.74f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MAG_TWO_PI);
    if (x < 0.0f) x += MAG_TWO_PI;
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

static inline float rand_range_inst(synaps_dsp_instance_t* inst, float lo, float hi) {
    return lo + rand01_inst(inst) * (hi - lo);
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

static void trigger_eruption_inst(synaps_dsp_instance_t* inst, float strength) {
    float s = clampf(strength * rand_range_inst(inst, 0.70f, 1.25f), 0.30f, 1.35f);
    float prev_e = inst->erupt_env * 0.35f;
    float prev_c = inst->crackle_env * 0.35f;
    inst->erupt_env = clampf((prev_e > s) ? prev_e : s, 0.25f, 1.0f);
    inst->crackle_env = clampf((prev_c > s) ? prev_c : s, 0.25f, 1.0f);
    inst->spark_az = rand_range_inst(inst, -0.95f, 0.95f);
    inst->plasma_el = rand_range_inst(inst, -0.85f, 0.85f);
}

static synaps_dsp_status_t mag_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = (inst->seed ^ 0xA5A55A5A1337ULL);
    if (inst->rng_state == 0ULL) inst->rng_state = 1337ULL;

    inst->lava_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));
    inst->lava_sub_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));
    inst->mantle_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));
    inst->plasma_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));
    inst->arc_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));
    inst->slow_phase = wrap_two_pi(rand_range_inst(inst, 0.0f, MAG_TWO_PI));

    inst->crackle_env = 0.0f;
    inst->erupt_env = 0.0f;
    inst->spark_az = rand_signed_inst(inst) * 0.85f;
    inst->plasma_el = rand_signed_inst(inst) * 0.75f;

    inst->svf_lp_l = 0.0f;
    inst->svf_bp_l = 0.0f;
    inst->svf_lp_r = 0.0f;
    inst->svf_bp_r = 0.0f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->fb_dc_xl = inst->fb_dc_yl = inst->fb_dc_xr = inst->fb_dc_yr = 0.0f;
    inst->dc2_xl = inst->dc2_yl = inst->dc2_xr = inst->dc2_yr = 0.0f;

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
    trigger_eruption_inst(inst, 0.75f);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mag_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)MAG_MAX_BUF_SEC) + 128u;
    if (cap < 24576u) cap = 24576u;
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
        inst->params[i] = g_mag_params[i].default_val;
    }
    mag_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void mag_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->buf_l);
    free(instance->buf_r);
    free(instance);
}

static synaps_dsp_status_t mag_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return mag_reset_internal(instance, seed);
}

static synaps_dsp_status_t mag_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)MAG_MAX_BUF_SEC) + 128u;
    if (cap < 24576u) cap = 24576u;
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
    return mag_reset_internal(instance, instance->seed);
}

static void mag_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t mag_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mag_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_mag_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mag_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_mag_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float mag_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t mag_process(synaps_dsp_instance_t* instance,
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
    float dc_pole = expf(-MAG_TWO_PI * 40.0f * inv_sr);

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if (ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) {
            trigger_eruption_inst(instance, rand_range_inst(instance, 0.80f, 1.20f));
        } else if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float freq = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (freq > 107.0f) freq *= 0.5f;
                while (freq < 42.0f) freq *= 2.0f;
                instance->params[PARAM_LAVA_SPD] = clampf((freq - 42.0f) / 65.0f, 0.0f, 1.0f);
            }
            trigger_eruption_inst(instance, 0.75f + 0.35f * clampf((float)ev->data2 / 127.0f, 0.0f, 1.0f));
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

        uint8_t gate_high = (fabsf(m1) > 0.82f) ? 1u : 0u;
        if (gate_high && !instance->last_gate_high) {
            trigger_eruption_inst(instance, rand_range_inst(instance, 0.75f, 1.20f));
        }
        instance->last_gate_high = gate_high;

        float lava_n = clampf(instance->smooth[PARAM_LAVA_SPD] + 0.14f * m0, 0.0f, 1.0f);
        float crack_n = clampf(instance->smooth[PARAM_CRACKLE] + 0.14f * m1, 0.0f, 1.0f);
        float plasma_n = clampf(instance->smooth[PARAM_PLASMA] + 0.14f * m2, 0.0f, 1.0f);
        float heat_hz = clampf(instance->smooth[PARAM_HEAT_LP] * powf(2.0f, m0 * 0.30f), 160.0f, 3200.0f);
        float plasma_hz = clampf(instance->smooth[PARAM_PLASMA_HZ] * powf(2.0f, m2 * 0.30f), 240.0f, 3600.0f);
        float erupt_dec_n = clampf(instance->smooth[PARAM_ERUPT_DEC] + 0.14f * m2, 0.0f, 1.0f);
        int zone = (int)lroundf(clampf(instance->smooth[PARAM_MAGMA_ZONE], 0.0f, 3.0f));
        float echo_fb_n = clampf(instance->smooth[PARAM_ECHO_FB] + 0.14f * m3, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.16f * m3, 0.0f, 1.0f);
        float stereo_n = clampf(instance->smooth[PARAM_STEREO_W] + 0.16f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_n <= 0.005f) level_n = 0.0f;

        /* Zone: 0=Schlund, 1=Kammer, 2=Riss, 3=Krater */
        float zone_fb_mul = 1.0f;
        float zone_space_mul = 1.0f;
        float zone_formant_hz = 640.0f;
        float zone_arc_mul = 1.0f;
        switch (zone) {
            case 0: /* Schlund: schwerer Tiefdruck, enges Echo */
                zone_fb_mul = 0.85f;
                zone_space_mul = 0.72f;
                zone_formant_hz = 360.0f;
                zone_arc_mul = 0.80f;
                break;
            case 1: /* Kammer: zähe Konvektion, ausgewogene Bögen */
                zone_fb_mul = 1.00f;
                zone_space_mul = 1.00f;
                zone_formant_hz = 620.0f;
                zone_arc_mul = 1.00f;
                break;
            case 2: /* Riss: gerichtete Entladungen & Funken */
                zone_fb_mul = 0.95f;
                zone_space_mul = 0.92f;
                zone_formant_hz = 1080.0f;
                zone_arc_mul = 1.25f;
                break;
            default: /* Krater: weite Bögen, lange Raumfahnen */
                zone_fb_mul = 1.15f;
                zone_space_mul = 1.30f;
                zone_formant_hz = 780.0f;
                zone_arc_mul = 1.15f;
                break;
        }

        /* Langsame Konvektions- & Bogenbewegung */
        instance->slow_phase = wrap_two_pi(instance->slow_phase + MAG_TWO_PI * (0.012f + 0.055f * lava_n + rand_signed_inst(instance) * 0.004f) * inv_sr);
        float slow_drift = sinf(instance->slow_phase);
        float slow_arc = 0.5f + 0.5f * sinf(instance->slow_phase * 0.5f + 0.7f);

        if (rand01_inst(instance) < (1.5f + crack_n * 28.0f) * inv_sr) {
            instance->crackle_env = clampf(0.45f + 0.55f * rand01_inst(instance), 0.15f, 1.0f);
            if (rand01_inst(instance) < 0.35f) {
                instance->spark_az = rand_range_inst(instance, -0.95f, 0.95f);
            }
        }

        float erupt_tau = 0.14f + 0.65f * erupt_dec_n;
        float erupt_decay = expf(-inv_sr / erupt_tau);
        float crack_decay = expf(-inv_sr / 0.006f);
        instance->erupt_env *= erupt_decay;
        instance->crackle_env *= crack_decay;

        float eff_erupt = clampf(instance->erupt_env * (0.45f + 0.55f * slow_arc) * zone_arc_mul, 0.0f, 1.25f);

        /* Mehrere gekoppelte Stimmen: zähe Lava, Sub-Schicht, Mantel-Drift & Plasma-Bogen */
        float lava_hz = 40.0f + lava_n * 62.0f + slow_drift * 5.5f;
        float sub_hz = clampf(lava_hz * 0.5f * (1.0f + 0.006f * slow_drift), 18.0f, 85.0f);
        float mantle_hz = clampf(lava_hz * 1.4983f * (1.0f - 0.005f * slow_drift), 55.0f, 220.0f);
        float plasma_f = clampf(plasma_hz * (0.75f + 0.50f * slow_arc) + eff_erupt * 1450.0f + rand_signed_inst(instance) * 35.0f, 80.0f, 6500.0f);
        float arc_f = clampf(plasma_f * 0.6667f + 25.0f * slow_drift, 60.0f, 4800.0f);

        instance->lava_phase = wrap_two_pi(instance->lava_phase + MAG_TWO_PI * lava_hz * (0.85f + 0.28f * eff_erupt) * inv_sr);
        instance->lava_sub_phase = wrap_two_pi(instance->lava_sub_phase + MAG_TWO_PI * sub_hz * inv_sr);
        instance->mantle_phase = wrap_two_pi(instance->mantle_phase + MAG_TWO_PI * mantle_hz * inv_sr);
        instance->plasma_phase = wrap_two_pi(instance->plasma_phase + MAG_TWO_PI * plasma_f * inv_sr);
        instance->arc_phase = wrap_two_pi(instance->arc_phase + MAG_TWO_PI * arc_f * inv_sr);

        float raw_lava = sinf(instance->lava_phase) * (1.4f + lava_n * 2.1f);
        float lava_core = soft_clip(raw_lava, 0.65f) * 0.28f;
        float lava_sub = soft_clip(sinf(instance->lava_sub_phase) * 1.3f, 0.85f) * 0.16f;
        float mantle_voice = sinf(instance->mantle_phase) * (0.09f + 0.07f * lava_n);
        float lava_sum = lava_core + lava_sub + mantle_voice;

        float spark = rand_signed_inst(instance) * instance->crackle_env * 0.24f * crack_n * rand_range_inst(instance, 0.75f, 1.2f);
        float arc_gate = (rand01_inst(instance) < (0.03f + plasma_n * 0.09f)) ? 1.0f : 0.30f;
        float plasma_voice = (0.65f * sinf(instance->plasma_phase) + 0.35f * sinf(instance->arc_phase))
                           * arc_gate * eff_erupt * 0.22f * plasma_n;

        /* Räumliche Ortung (ITD & ILD) */
        float az = clampf(instance->spark_az * (0.25f + 0.75f * stereo_n), -1.0f, 1.0f);
        float theta = az * MAG_HALF_PI;
        float itd_sec = (MAG_HEAD_RADIUS_M / MAG_SOUND_SPEED_MPS) * (theta + sinf(theta));
        float itd_samples = itd_sec * (float)sr;

        float pan_pos = 0.5f * (1.0f + az);
        float ild_l = cosf(pan_pos * MAG_HALF_PI);
        float ild_r = sinf(pan_pos * MAG_HALF_PI);
        float elev = 1.0f + instance->plasma_el * 0.12f * stereo_n;

        float d_itd_l = (itd_samples > 0.0f)
            ? tap_read_linear(instance->buf_l, cap, instance->buf_idx, itd_samples) * 0.16f
            : 0.0f;
        float d_itd_r = (itd_samples < 0.0f)
            ? tap_read_linear(instance->buf_r, cap, instance->buf_idx, -itd_samples) * 0.16f
            : 0.0f;

        float s_l = (lava_sum + spark * ild_l * 1.4f + plasma_voice * (0.5f + 0.45f * stereo_n) + d_itd_l) * elev;
        float s_r = (lava_sum + spark * ild_r * 1.4f + plasma_voice * (0.5f - 0.45f * stereo_n) + d_itd_r) * (2.0f - elev);

        /* Multi-Tap-Echo / Diffusnetzwerk */
        float eff_space = clampf(space_n * zone_space_mul, 0.0f, 1.0f);
        float tap_l = (float)sr * (0.045f + 0.18f * eff_space);
        float tap_r = (float)sr * (0.075f + 0.24f * eff_space);
        float tap_wide_l = (float)sr * (0.160f + 0.26f * eff_space);
        float tap_wide_r = (float)sr * (0.210f + 0.28f * eff_space);

        float d_l = tap_read_linear(instance->buf_l, cap, instance->buf_idx, tap_l);
        float d_r = tap_read_linear(instance->buf_r, cap, instance->buf_idx, tap_r);
        float dw_l = tap_read_linear(instance->buf_l, cap, instance->buf_idx, tap_wide_l);
        float dw_r = tap_read_linear(instance->buf_r, cap, instance->buf_idx, tap_wide_r);

        float fb = clampf((0.10f + 0.18f * eff_space + 0.30f * echo_fb_n) * zone_fb_mul, 0.0f, 0.60f);
        float wet = clampf(0.12f + 0.40f * eff_space, 0.0f, 0.56f);
        float dry = 1.0f - 0.25f * wet;

        {
            float fb_in_l = s_l * 0.46f + (d_r * 0.72f + dw_l * 0.28f) * fb;
            float fb_in_r = s_r * 0.46f + (d_l * 0.72f + dw_r * 0.28f) * fb;
            float fdl = fb_in_l - instance->fb_dc_xl + dc_pole * instance->fb_dc_yl;
            float fdr = fb_in_r - instance->fb_dc_xr + dc_pole * instance->fb_dc_yr;
            instance->fb_dc_xl = fb_in_l; instance->fb_dc_yl = fdl;
            instance->fb_dc_xr = fb_in_r; instance->fb_dc_yr = fdr;
            instance->buf_l[instance->buf_idx] = soft_clip(fdl, 0.66f);
            instance->buf_r[instance->buf_idx] = soft_clip(fdr, 0.66f);
        }
        instance->buf_idx = (instance->buf_idx + 1u) % cap;

        float room_l = 0.65f * d_l + 0.35f * dw_r;
        float room_r = 0.65f * d_r + 0.35f * dw_l;
        float mix_l = s_l * dry + room_l * wet;
        float mix_r = s_r * dry + room_r * wet;

        /* Sanfte Zonen-Resonanz (SVF) + thermischer Tiefpass */
        float f_svf = clampf(MAG_TWO_PI * zone_formant_hz * inv_sr, 0.003f, 0.40f);
        float q_svf = 0.26f;
        instance->svf_bp_l += f_svf * (mix_l - instance->svf_lp_l - q_svf * instance->svf_bp_l);
        instance->svf_lp_l += f_svf * instance->svf_bp_l;
        instance->svf_bp_r += f_svf * (mix_r - instance->svf_lp_r - q_svf * instance->svf_bp_r);
        instance->svf_lp_r += f_svf * instance->svf_bp_r;

        float res_mix_l = mix_l + instance->svf_bp_l * 0.14f;
        float res_mix_r = mix_r + instance->svf_bp_r * 0.14f;

        float lp_alpha = clampf(MAG_TWO_PI * (heat_hz * (0.70f + 0.55f * eff_erupt)) * inv_sr, 0.02f, 0.80f);
        instance->lp_l += lp_alpha * (res_mix_l - instance->lp_l);
        instance->lp_r += lp_alpha * (res_mix_r - instance->lp_r);

        float gain = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.65f);
        float pre_l = soft_clip(instance->lp_l * gain, 0.90f);
        float pre_r = soft_clip(instance->lp_r * gain, 0.90f);

        float dc_l = pre_l - instance->dc_x_l + dc_pole * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_pole * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        {
            float cl = dc_l - instance->dc2_xl + dc_pole * instance->dc2_yl;
            float cr = dc_r_val - instance->dc2_xr + dc_pole * instance->dc2_yr;
            instance->dc2_xl = dc_l; instance->dc2_yl = cl;
            instance->dc2_xr = dc_r_val; instance->dc2_yr = cr;
            out_l[i] = soft_clip(cl, 0.95f);
            out_r[i] = soft_clip(cr, 0.95f);
        }
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_mag_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mag_create,
    mag_destroy,
    mag_reset,
    mag_set_sample_rate,
    mag_get_io_spec,
    mag_get_param_count,
    mag_get_param_info,
    mag_set_param,
    mag_get_param,
    mag_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mag_api;
}
