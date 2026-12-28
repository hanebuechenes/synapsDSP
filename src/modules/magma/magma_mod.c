#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef MAG_PI
#define MAG_PI 3.14159265358979323846f
#endif

#ifndef MAG_TWO_PI
#define MAG_TWO_PI 6.28318530717958647692f
#endif

#define MAG_MAX_BUF_SEC 2.4f
#define MAG_FRACTAL_STAGES 4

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

    /* Langzeit-LFOs & Zeitwarp-Phasen */
    double warp_accum;
    float lfo_abyss;
    float lfo_drift_a;
    float lfo_drift_b;
    float lfo_az;
    float lfo_el;

    /* Fraktales Gitter & Schmelzzustaende */
    float lattice[MAG_FRACTAL_STAGES];
    float melt_l;
    float melt_r;
    float sub_phase_l;
    float sub_phase_r;

    /* Blasen- / Kavitations-Resonator */
    float pop_env;
    float pop_phase;
    float pop_f0;
    float pop_az;
    float pop_el;

    /* Filter & Raum-Verzoegerungen */
    float pink_l;
    float pink_r;
    float heat_lp_l;
    float heat_lp_r;
    float tilt_lp_l;
    float tilt_lp_r;

    float* buf_l;
    float* buf_r;
    uint32_t buf_cap;
    uint32_t buf_idx;

    float* ap_buf_l;
    float* ap_buf_r;
    uint32_t ap_cap;
    uint32_t ap_idx;

    float fb_dc_xl;
    float fb_dc_yl;
    float fb_dc_xr;
    float fb_dc_yr;
    float fb_lp_l;
    float fb_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_xl;
    float dc2_yl;
    float dc2_xr;
    float dc2_yr;

    float erupt_env;
    uint8_t last_gate_high;
    float sm_tap_l;
    float sm_tap_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_mag_params[PARAM_COUNT] = {
    { 0u,  "lava_spd",   "Lava Speed",  "",   "core", 0.0f,   1.0f,    0.42f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 1u,  "crackle",    "Crackle",     "",   "dsp",  0.0f,   1.0f,    0.55f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "plasma",     "Fractal Melt","",   "dsp",  0.0f,   1.0f,    0.40f,  0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "heat_lp",    "Heat LP",     "Hz", "dsp",  160.0f, 3200.0f, 950.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "plasma_hz",  "Bubble Hz",   "Hz", "mod",  240.0f, 3600.0f, 880.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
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
    float l = (lim > 1e-5f) ? lim : 1.0f;
    return tanhf(x / l) * l;
}

static inline uint64_t rng_next_u64(synaps_dsp_instance_t* inst) {
    uint64_t x = inst->rng_state ? inst->rng_state : 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    inst->rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline float rand01_inst(synaps_dsp_instance_t* inst) {
    return (float)((rng_next_u64(inst) >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rand_signed_inst(synaps_dsp_instance_t* inst) {
    return rand01_inst(inst) * 2.0f - 1.0f;
}

static inline float rand_range_inst(synaps_dsp_instance_t* inst, float lo, float hi) {
    return lo + (hi - lo) * rand01_inst(inst);
}

static synaps_dsp_status_t mag_realloc_buf(synaps_dsp_instance_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * MAG_MAX_BUF_SEC) + 128u;
    if (cap < 8192u) cap = 8192u;
    float* bl = (float*)calloc(cap, sizeof(float));
    float* br = (float*)calloc(cap, sizeof(float));
    uint32_t ap_cap = (uint32_t)(sr * 0.09f) + 64u;
    if (ap_cap < 1024u) ap_cap = 1024u;
    float* apl = (float*)calloc(ap_cap, sizeof(float));
    float* apr = (float*)calloc(ap_cap, sizeof(float));
    if (!bl || !br || !apl || !apr) {
        free(bl); free(br); free(apl); free(apr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(inst->buf_l); free(inst->buf_r);
    free(inst->ap_buf_l); free(inst->ap_buf_r);
    inst->buf_l = bl; inst->buf_r = br; inst->buf_cap = cap; inst->buf_idx = 0u;
    inst->ap_buf_l = apl; inst->ap_buf_r = apr; inst->ap_cap = ap_cap; inst->ap_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void mag_trigger_erupt(synaps_dsp_instance_t* inst, float strength) {
    float s = clampf(strength, 0.1f, 1.5f);
    inst->erupt_env = clampf(inst->erupt_env * 0.5f + s * 0.75f, 0.15f, 1.2f);
    inst->pop_env = clampf(inst->pop_env * 0.3f + s * 0.85f, 0.2f, 1.0f);
    inst->pop_f0 = rand_range_inst(inst, 95.0f, 380.0f);
    inst->pop_az = rand_signed_inst(inst) * 0.9f;
    inst->pop_el = rand_signed_inst(inst) * 0.8f;
}

static synaps_dsp_status_t mag_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    if (seed != 0u) {
        instance->seed = seed;
        instance->rng_state = 0xD1B54A32D192ED03ULL ^ seed;
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        instance->smooth[i] = instance->params[i];
    }
    instance->warp_accum = 0.0;
    instance->lfo_abyss = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);
    instance->lfo_drift_a = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);
    instance->lfo_drift_b = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);
    instance->lfo_az = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);
    instance->lfo_el = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);

    for (int k = 0; k < MAG_FRACTAL_STAGES; ++k) {
        instance->lattice[k] = rand_signed_inst(instance) * 0.25f;
    }
    instance->melt_l = instance->melt_r = 0.0f;
    instance->sub_phase_l = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);
    instance->sub_phase_r = wrap_two_pi(rand01_inst(instance) * MAG_TWO_PI);

    instance->pop_env = 0.0f;
    instance->pop_phase = 0.0f;
    instance->pop_f0 = 160.0f;
    instance->pop_az = 0.0f;
    instance->pop_el = 0.0f;

    instance->pink_l = instance->pink_r = 0.0f;
    instance->heat_lp_l = instance->heat_lp_r = 0.0f;
    instance->tilt_lp_l = instance->tilt_lp_r = 0.0f;
    instance->fb_lp_l = instance->fb_lp_r = 0.0f;

    instance->fb_dc_xl = instance->fb_dc_yl = instance->fb_dc_xr = instance->fb_dc_yr = 0.0f;
    instance->dc_x_l = instance->dc_x_r = instance->dc_y_l = instance->dc_y_r = 0.0f;
    instance->dc2_xl = instance->dc2_yl = instance->dc2_xr = instance->dc2_yr = 0.0f;
    instance->erupt_env = 0.1f;
    instance->last_gate_high = 0u;

    if (instance->buf_l && instance->buf_cap > 0u) {
        memset(instance->buf_l, 0, (size_t)instance->buf_cap * sizeof(float));
    }
    if (instance->buf_r && instance->buf_cap > 0u) {
        memset(instance->buf_r, 0, (size_t)instance->buf_cap * sizeof(float));
    }
    instance->buf_idx = 0u;
    instance->sm_tap_l = 0.0f;
    instance->sm_tap_r = 0.0f;
    if (instance->ap_buf_l && instance->ap_cap > 0u) {
        memset(instance->ap_buf_l, 0, (size_t)instance->ap_cap * sizeof(float));
    }
    if (instance->ap_buf_r && instance->ap_cap > 0u) {
        memset(instance->ap_buf_r, 0, (size_t)instance->ap_cap * sizeof(float));
    }
    instance->ap_idx = 0u;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mag_create(double sample_rate,
                                      uint32_t max_block_frames,
                                      synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0)) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames ? max_block_frames : 256u;
    inst->seed = 1337u;
    inst->rng_state = 0xD1B54A32D192ED03ULL ^ inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_mag_params[i].default_val;
        inst->smooth[i] = g_mag_params[i].default_val;
    }

    if (mag_realloc_buf(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    mag_reset(inst, inst->seed);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void mag_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->buf_l);
    free(instance->buf_r);
    free(instance->ap_buf_l);
    free(instance->ap_buf_r);
    free(instance);
}

static synaps_dsp_status_t mag_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0)) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->sample_rate = sample_rate;
    if (max_block_frames > 0u) instance->max_block_frames = max_block_frames;
    return mag_realloc_buf(instance, sample_rate);
}

static void mag_get_io_spec(const synaps_dsp_instance_t* instance,
                              synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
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
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->params[index] = clampf(value, g_mag_params[index].min_val, g_mag_params[index].max_val);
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

    if (ctx->events && ctx->num_events > 0u) {
        for (uint32_t e = 0u; e < ctx->num_events; ++e) {
            const synaps_dsp_event_t* ev = &ctx->events[e];
            if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
                float vel = (ev->data2 > 0) ? (float)ev->data2 / 127.0f : clampf(ev->value, 0.1f, 1.0f);
                mag_trigger_erupt(instance, 0.4f + 0.8f * vel);
            } else if (ev->type == SYNAPS_DSP_EVENT_CC && ev->data1 >= 0 && (uint32_t)ev->data1 < PARAM_COUNT) {
                mag_set_param(instance, (uint32_t)ev->data1, ev->value);
            }
        }
    }

    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : instance->sample_rate;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_a = clampf(MAG_TWO_PI * 18.0f * inv_sr, 0.0005f, 0.2f);
    float dc_pole = expf(-MAG_TWO_PI * 20.0f * inv_sr);
    float fb_dc_pole = expf(-MAG_TWO_PI * 38.0f * inv_sr);

    uint32_t cap = instance->buf_cap;
    float max_tap = (cap > 64u) ? (float)(cap - 32u) : 32.0f;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_a;
        }

        float cv0 = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float lava_spd = clampf(instance->smooth[PARAM_LAVA_SPD] + 0.12f * cv1, 0.0f, 1.0f);
        float crackle_n = clampf(instance->smooth[PARAM_CRACKLE] + 0.12f * cv2, 0.0f, 1.0f);
        float melt_n = clampf(instance->smooth[PARAM_PLASMA] + 0.15f * cv2, 0.0f, 1.0f);
        float heat_hz = clampf(instance->smooth[PARAM_HEAT_LP] * powf(2.0f, cv0 * 0.35f), 140.0f, 3200.0f);
        float bubble_hz = clampf(instance->smooth[PARAM_PLASMA_HZ] * powf(2.0f, cv2 * 0.25f), 160.0f, 2200.0f);
        float erupt_dec = clampf(instance->smooth[PARAM_ERUPT_DEC], 0.0f, 1.0f);
        int zone = (int)lroundf(clampf(instance->smooth[PARAM_MAGMA_ZONE], 0.0f, 3.0f));
        float echo_fb_n = clampf(instance->smooth[PARAM_ECHO_FB] + 0.12f * cv3, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.14f * cv3, 0.0f, 1.0f);
        float stereo_n = clampf(instance->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_n <= 0.004f) level_n = 0.0f;

        /* 1. Langzeit-Drifting-LFOs (Goldener-Schnitt-Verhaeltnis fuer Nicht-Periodizitaet) */
        const float phi = 0.61803398875f;
        instance->lfo_abyss = wrap_two_pi(instance->lfo_abyss + MAG_TWO_PI * (0.008f + 0.035f * lava_spd) * inv_sr);
        instance->lfo_drift_a = wrap_two_pi(instance->lfo_drift_a + MAG_TWO_PI * (0.023f + 0.09f * lava_spd) * phi * inv_sr);
        instance->lfo_drift_b = wrap_two_pi(instance->lfo_drift_b + MAG_TWO_PI * (0.057f + 0.17f * lava_spd) * (1.0f - phi) * inv_sr);
        instance->lfo_az = wrap_two_pi(instance->lfo_az + MAG_TWO_PI * (0.014f + 0.06f * lava_spd) * inv_sr);
        instance->lfo_el = wrap_two_pi(instance->lfo_el + MAG_TWO_PI * (0.019f + 0.08f * lava_spd) * inv_sr);

        float lfo_deep = 0.5f + 0.5f * sinf(instance->lfo_abyss);
        float drift_x = sinf(instance->lfo_drift_a);
        float drift_y = cosf(instance->lfo_drift_b);

        /* 2. Zeitwarp-Akkumulator: dehnt und staucht die innere Schmelzzeit */
        float warp_rate = clampf(0.35f + 1.45f * lava_spd + 0.45f * drift_x * (0.3f + 0.7f * melt_n), 0.12f, 2.6f);
        instance->warp_accum += (double)warp_rate;

        /* Zonen-Kopplung */
        float z_base_hz = 34.0f, z_heat_mul = 0.85f, z_fb_mul = 0.90f, z_space_mul = 0.90f, z_pop_mul = 0.80f;
        if (zone == 0) {
            z_base_hz = 26.0f; z_heat_mul = 0.55f; z_fb_mul = 0.85f; z_space_mul = 0.80f; z_pop_mul = 0.45f;
        } else if (zone == 1) {
            z_base_hz = 34.0f; z_heat_mul = 0.78f; z_fb_mul = 0.95f; z_space_mul = 0.95f; z_pop_mul = 0.85f;
        } else if (zone == 2) {
            z_base_hz = 44.0f; z_heat_mul = 1.12f; z_fb_mul = 0.85f; z_space_mul = 0.92f; z_pop_mul = 1.25f;
        } else {
            z_base_hz = 30.0f; z_heat_mul = 0.92f; z_fb_mul = 1.15f; z_space_mul = 1.28f; z_pop_mul = 1.05f;
        }

        /* 3. Fraktales 4-Stufen-Gitter (gekoppelte tanh-Faltung ohne Pfeifen) */
        float drive = 1.15f + 2.4f * melt_n + 0.8f * lfo_deep;
        float fb_cell = instance->lattice[MAG_FRACTAL_STAGES - 1];
        for (int k = 0; k < MAG_FRACTAL_STAGES; ++k) {
            float scale = 0.62f + 0.14f * (float)k;
            float in_k = (k == 0) ? (drift_x * 0.45f + fb_cell * 0.35f) : (instance->lattice[k - 1] * 0.75f + fb_cell * 0.20f);
            float folded = tanhf((in_k + 0.12f * drift_y) * drive * scale);
            float alpha_k = clampf(MAG_TWO_PI * (1.8f + 9.0f * lava_spd * (float)(k + 1)) * inv_sr, 0.0002f, 0.08f);
            instance->lattice[k] += alpha_k * (folded - instance->lattice[k]);
            fb_cell = instance->lattice[k];
        }
        float fractal_l = instance->lattice[0] * 0.55f + instance->lattice[2] * 0.45f;
        float fractal_r = instance->lattice[1] * 0.55f + instance->lattice[3] * 0.45f;

        /* 4. Langsamer Sub-Druck (moduliert durch Fraktal-Gitter, kein statischer Ton) */
        float f_sub_l = clampf(z_base_hz * (0.75f + 0.35f * fractal_l) * (0.85f + 0.30f * warp_rate), 18.0f, 95.0f);
        float f_sub_r = clampf(z_base_hz * 1.03f * (0.75f + 0.35f * fractal_r) * (0.85f + 0.30f * warp_rate), 18.0f, 95.0f);
        instance->sub_phase_l = wrap_two_pi(instance->sub_phase_l + MAG_TWO_PI * f_sub_l * inv_sr);
        instance->sub_phase_r = wrap_two_pi(instance->sub_phase_r + MAG_TWO_PI * f_sub_r * inv_sr);
        float sub_env = 0.25f + 0.75f * lfo_deep;
        float sub_l = soft_clip(sinf(instance->sub_phase_l) * 0.42f * sub_env, 0.55f);
        float sub_r = soft_clip(sinf(instance->sub_phase_r) * 0.42f * sub_env, 0.55f);

        /* 5. Eruptionen & Kavitations-Blasen (pitch-fallend, kein Dauer-Sinus) */
        float erupt_rate = (0.05f + 0.35f * lava_spd) * (0.35f + 0.85f * lfo_deep);
        if (rand01_inst(instance) < erupt_rate * inv_sr) {
            mag_trigger_erupt(instance, 0.35f + 0.8f * rand01_inst(instance));
        }
        float e_tau = 0.35f + 2.4f * erupt_dec;
        instance->erupt_env *= expf(-inv_sr / e_tau);

#if 0
        float pop_prob = (0.15f + 1.4f * crackle_n) * z_pop_mul * (0.3f + 0.9f * lfo_deep);
        if (rand01_inst(instance) < pop_prob * inv_sr) {
            instance->pop_env = clampf(0.35f + 0.65f * rand01_inst(instance), 0.1f, 1.0f);
            instance->pop_f0 = clampf(bubble_hz * rand_range_inst(instance, 0.12f, 0.45f), 75.0f, 950.0f);
            instance->pop_az = rand_signed_inst(instance) * 0.9f;
            instance->pop_el = rand_signed_inst(instance) * 0.8f;
        }
        instance->pop_env *= expf(-inv_sr / (0.014f + 0.045f * crackle_n));
        float f_pop = clampf(instance->pop_f0 * (0.35f + 0.85f * instance->pop_env), 55.0f, 1200.0f);
        instance->pop_phase = wrap_two_pi(instance->pop_phase + MAG_TWO_PI * f_pop * inv_sr);
        float pop_wave = sinf(instance->pop_phase) * instance->pop_env * instance->pop_env * crackle_n * 0.12f;
#endif

        /* 6. Warmes Basalt-/Schmelz-Rauschen (gedaempft, nicht zischend) */
        float w_l = rand_signed_inst(instance);
        float w_r = rand_signed_inst(instance);
        instance->pink_l = 0.99765f * instance->pink_l + w_l * 0.0990460f;
        instance->pink_r = 0.99765f * instance->pink_r + w_r * 0.0963004f;

        float cut_l = clampf(heat_hz * z_heat_mul * (0.55f + 0.65f * fractal_l + 0.35f * instance->erupt_env), 110.0f, 2600.0f);
        float cut_r = clampf(heat_hz * z_heat_mul * (0.55f + 0.65f * fractal_r + 0.35f * instance->erupt_env), 110.0f, 2600.0f);
        float a_l = clampf(MAG_TWO_PI * cut_l * inv_sr, 0.0015f, 0.42f);
        float a_r = clampf(MAG_TWO_PI * cut_r * inv_sr, 0.0015f, 0.42f);
        instance->heat_lp_l += a_l * (instance->pink_l - instance->heat_lp_l);
        instance->heat_lp_r += a_r * (instance->pink_r - instance->heat_lp_r);

        float melt_a = clampf(MAG_TWO_PI * (90.0f + 280.0f * melt_n) * inv_sr, 0.001f, 0.16f);
        instance->melt_l += melt_a * (fractal_l * 0.5f + instance->heat_lp_l * 0.35f - instance->melt_l);
        instance->melt_r += melt_a * (fractal_r * 0.5f + instance->heat_lp_r * 0.35f - instance->melt_r);

        float core_l = sub_l * 0.48f + instance->melt_l * 0.65f + instance->heat_lp_l * 0.28f + 0.0f;
        float core_r = sub_r * 0.48f + instance->melt_r * 0.65f + instance->heat_lp_r * 0.28f + 0.0f;

        /* 7. 3D-Raum-Morphing: Azimut (Constant-Power), Elevation (Tilt), Tiefe (Echo) */
        float az = clampf(0.5f + (0.42f * sinf(instance->lfo_az) + 0.15f * fractal_l) * stereo_n, 0.05f, 0.95f);
        float pan_l = cosf(az * 1.5707963f);
        float pan_r = sinf(az * 1.5707963f);

        float el = clampf((0.22f * sinf(instance->lfo_el) + 0.12f * instance->pop_el) * stereo_n, -0.25f, 0.25f);
        float tilt_a = clampf(MAG_TWO_PI * (420.0f + 1400.0f * (0.5f + el)) * inv_sr, 0.005f, 0.5f);
        instance->tilt_lp_l += tilt_a * (core_l - instance->tilt_lp_l);
        instance->tilt_lp_r += tilt_a * (core_r - instance->tilt_lp_r);

        float dry_l = (core_l * (0.75f + 0.25f * el) + instance->tilt_lp_l * 0.25f) * pan_l;
        float dry_r = (core_r * (0.75f - 0.25f * el) + instance->tilt_lp_r * 0.25f) * pan_r;

        /* Raum-Echo mit HP/LP im Feedback */
        float eff_space = clampf(space_n * z_space_mul, 0.0f, 1.0f);
        float tgt_tap_l = clampf((float)sr * (0.075f + 0.32f * eff_space), 32.0f, max_tap - 2.0f);
        float tgt_tap_r = clampf((float)sr * (0.118f + 0.40f * eff_space), 32.0f, max_tap - 2.0f);
        if (instance->sm_tap_l <= 0.0f) instance->sm_tap_l = tgt_tap_l;
        if (instance->sm_tap_r <= 0.0f) instance->sm_tap_r = tgt_tap_r;
        float tap_a = clampf(MAG_TWO_PI * 0.35f * inv_sr, 1e-6f, 0.01f);
        instance->sm_tap_l += tap_a * (tgt_tap_l - instance->sm_tap_l);
        instance->sm_tap_r += tap_a * (tgt_tap_r - instance->sm_tap_r);
        float pos_l = (float)cap - instance->sm_tap_l;
        float pos_r = (float)cap - instance->sm_tap_r;
        uint32_t i0_l = (instance->buf_idx + (uint32_t)pos_l) % cap;
        uint32_t i1_l = (i0_l + 1u) % cap;
        float f_l = pos_l - floorf(pos_l);
        uint32_t i0_r = (instance->buf_idx + (uint32_t)pos_r) % cap;
        uint32_t i1_r = (i0_r + 1u) % cap;
        float f_r = pos_r - floorf(pos_r);
        float fb = clampf((0.12f + 0.22f * eff_space + 0.44f * echo_fb_n) * z_fb_mul, 0.0f, 0.74f);
        float wet = clampf(0.16f + 0.44f * eff_space, 0.0f, 0.62f);

        float d_l = instance->buf_l[i0_l] + f_l * (instance->buf_l[i1_l] - instance->buf_l[i0_l]);
        float d_r = instance->buf_r[i0_r] + f_r * (instance->buf_r[i1_r] - instance->buf_r[i0_r]);

        float fdc_l = d_r - instance->fb_dc_xl + fb_dc_pole * instance->fb_dc_yl;
        instance->fb_dc_xl = d_r; instance->fb_dc_yl = fdc_l;
        float fdc_r = d_l - instance->fb_dc_xr + fb_dc_pole * instance->fb_dc_yr;
        instance->fb_dc_xr = d_l; instance->fb_dc_yr = fdc_r;

        float fb_a = clampf(MAG_TWO_PI * (320.0f + 900.0f * (1.0f - eff_space * 0.6f)) * inv_sr, 0.004f, 0.4f);
        instance->fb_lp_l += fb_a * (fdc_l - instance->fb_lp_l);
        instance->fb_lp_r += fb_a * (fdc_r - instance->fb_lp_r);

        float ap_d_l = 0.0f, ap_d_r = 0.0f;
        if (instance->ap_buf_l && instance->ap_buf_r && instance->ap_cap > 32u) {
            uint32_t ap_tap_l = (uint32_t)clampf((float)sr * (0.013f + 0.018f * eff_space), 16.0f, (float)(instance->ap_cap - 8u));
            uint32_t ap_tap_r = (uint32_t)clampf((float)sr * (0.019f + 0.023f * eff_space), 16.0f, (float)(instance->ap_cap - 8u));
            float ap_g = 0.25f + 0.10f * eff_space;
            float dl_in = instance->fb_lp_l;
            float dr_in = instance->fb_lp_r;
            float dl_del = instance->ap_buf_l[(instance->ap_idx + instance->ap_cap - ap_tap_l) % instance->ap_cap];
            float dr_del = instance->ap_buf_r[(instance->ap_idx + instance->ap_cap - ap_tap_r) % instance->ap_cap];
            ap_d_l = -ap_g * dl_in + dl_del;
            ap_d_r = -ap_g * dr_in + dr_del;
            instance->ap_buf_l[instance->ap_idx] = soft_clip(dl_in + ap_g * dl_del, 0.72f);
            instance->ap_buf_r[instance->ap_idx] = soft_clip(dr_in + ap_g * dr_del, 0.72f);
            instance->ap_idx = (instance->ap_idx + 1u) % instance->ap_cap;
        }
        instance->buf_l[instance->buf_idx] = soft_clip(dry_l * 0.56f + (instance->fb_lp_l * 0.65f + ap_d_l * 0.45f) * fb, 0.75f);
        instance->buf_r[instance->buf_idx] = soft_clip(dry_r * 0.56f + (instance->fb_lp_r * 0.65f + ap_d_r * 0.45f) * fb, 0.75f);
        instance->buf_idx = (instance->buf_idx + 1u) % cap;

        float mix_l = dry_l * (1.0f - 0.35f * wet) + d_l * wet;
        float mix_r = dry_r * (1.0f - 0.35f * wet) + d_r * wet;

        /* Mid/Side Stereo-Breite */
        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.4f + 1.25f * stereo_n);
        float mw_l = mid + side;
        float mw_r = mid - side;

        /* Kaskadierter DC-Blocker + Level */
        float dc_l = mw_l - instance->dc_x_l + dc_pole * instance->dc_y_l;
        instance->dc_x_l = mw_l; instance->dc_y_l = dc_l;
        float dc_r = mw_r - instance->dc_x_r + dc_pole * instance->dc_y_r;
        instance->dc_x_r = mw_r; instance->dc_y_r = dc_r;

        float cl = dc_l - instance->dc2_xl + dc_pole * instance->dc2_yl;
        instance->dc2_xl = dc_l; instance->dc2_yl = cl;
        float cr = dc_r - instance->dc2_xr + dc_pole * instance->dc2_yr;
        instance->dc2_xr = dc_r; instance->dc2_yr = cr;

        float gain = (level_n <= 0.004f) ? 0.0f : powf(level_n, 0.65f) * 1.25f;
        out_l[i] = soft_clip(cl * gain, 0.82f);
        out_r[i] = soft_clip(cr * gain, 0.82f);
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
