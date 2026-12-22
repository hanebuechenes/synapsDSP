#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define PLANET_DEFAULT_SEED 1337ULL
#define PLANET_TWO_PI 6.28318530717958647692f

typedef enum planet_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_PRESET,
    PARAM_COUNT
} planet_param_idx_t;

typedef struct planet_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Orbit-LFOs & harmonische Traeger */
    float orbit_lfo1;
    float orbit_lfo2;
    float p_root;
    float p_fifth;
    float p_oct;
    float p_upper;

    /* Stufe 2: Konjunktions-Impulse */
    float conj_accum;
    float conj_env;
    float conj_ratio;
    float conj_phase;
    float conj_pan;
    uint32_t conj_cooldown;

    /* Stufe 3: Kosmischer Schleier & Stereo-Raum */
    float veil_lp;
    float veil_hp;
    float space_lfo;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_x_l;
    float dc2_x_r;
    float dc2_y_l;
    float dc2_y_r;
} planet_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "Core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "Motion",  0.0f,   1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "Timbre",  0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "Space",   0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "Output",  0.0f,   1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "preset",  "Planet",  "",   "Body",    0.0f,  11.0f,  4.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ax = fabsf(x);
    float knee = lim * 0.65f;
    if (ax <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span * 1.10f)));
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap01f(float p) {
    if (p >= 1.0f || p < 0.0f) {
        p -= floorf(p);
        if (p >= 1.0f) p = 0.0f;
        if (p < 0.0f) p += 1.0f;
    }
    return p;
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float det_unit_float(const planet_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const planet_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

typedef struct planet_body_spec {
    const char* name;
    float base_scale;
    float r_fifth;
    float r_oct;
    float r_upper;
    float sub_w;
    float drift_hz;
    float whistler_w;
    float az_spread;
} planet_body_spec_t;

static const planet_body_spec_t g_planet_bodies[12] = {
    /* Reale Körper (0..7) - normierte Rotations-/Magnetosphären-Ratios */
    { "Mercury",      1.35f, 1.414f, 2.000f, 3.31f, 0.14f, 0.19f, 0.06f, 0.25f },
    { "Venus",        0.88f, 1.333f, 1.890f, 2.82f, 0.22f, 0.07f, 0.12f, 0.45f },
    { "Earth",        1.00f, 1.498f, 2.000f, 3.00f, 0.24f, 0.12f, 0.10f, 0.55f },
    { "Mars",         1.12f, 1.587f, 2.120f, 3.64f, 0.18f, 0.16f, 0.08f, 0.40f },
    { "Jupiter",      0.50f, 1.500f, 2.000f, 4.00f, 0.22f, 0.31f, 0.12f, 0.72f },
    { "Saturn",       0.64f, 1.480f, 2.000f, 3.50f, 0.30f, 0.24f, 0.22f, 0.92f },
    { "Uranus",       0.78f, 1.414f, 1.960f, 3.18f, 0.20f, 0.14f, 0.18f, 0.98f },
    { "Neptune",      0.72f, 1.618f, 2.000f, 3.24f, 0.28f, 0.11f, 0.24f, 0.80f },
    /* Fiktive / Spekulative Körper (8..11) */
    { "Arrakis",      1.22f, 1.667f, 2.250f, 4.33f, 0.12f, 0.22f, 0.14f, 0.65f },
    { "Caladan",      0.52f, 1.333f, 2.000f, 2.66f, 0.38f, 0.09f, 0.20f, 0.78f },
    { "SolInvictus",  1.50f, 1.500f, 2.000f, 5.00f, 0.16f, 0.42f, 0.30f, 0.70f },
    { "Krypton9",     0.94f, 1.782f, 2.414f, 4.67f, 0.26f, 0.37f, 0.28f, 0.95f }
};

static void planet_reset_state(planet_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : PLANET_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->orbit_lfo1 = det_unit_float(inst, 1ULL);
    inst->orbit_lfo2 = det_unit_float(inst, 2ULL);
    inst->p_root = det_unit_float(inst, 3ULL);
    inst->p_fifth = det_unit_float(inst, 4ULL);
    inst->p_oct = det_unit_float(inst, 5ULL);
    inst->p_upper = det_unit_float(inst, 6ULL);

    inst->conj_accum = 0.75f;
    inst->conj_env = 0.0f;
    inst->conj_ratio = 2.0f;
    inst->conj_phase = det_unit_float(inst, 7ULL);
    inst->conj_pan = 0.0f;
    inst->conj_cooldown = 0u;

    inst->veil_lp = 0.0f;
    inst->veil_hp = 0.0f;
    inst->space_lfo = det_unit_float(inst, 8ULL);

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->dc2_x_l = 0.0f;
    inst->dc2_x_r = 0.0f;
    inst->dc2_y_l = 0.0f;
    inst->dc2_y_r = 0.0f;
}

static synaps_dsp_status_t planet_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    planet_inst_t* inst = (planet_inst_t*)calloc(1, sizeof(planet_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    planet_reset_state(inst, PLANET_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void planet_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t planet_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    planet_reset_state((planet_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t planet_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    planet_inst_t* inst = (planet_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void planet_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const planet_inst_t* inst = (const planet_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t planet_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t planet_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t planet_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    planet_inst_t* inst = (planet_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float planet_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const planet_inst_t* inst = (const planet_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t planet_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                planet_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                planet_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                planet_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    planet_inst_t* inst = (planet_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float veil_lp_a = 1.0f - expf(-PLANET_TWO_PI * 3200.0f * inv_sr);
    float veil_hp_a = 1.0f - expf(-PLANET_TWO_PI * 420.0f * inv_sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    const float dc_r = expf(-PLANET_TWO_PI * 20.0f * inv_sr);
    for (uint32_t i = 0u; i < ctx->num_frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch), 28.0f, 480.0f);
        float rate_n = clampf(inst->smooth[PARAM_RATE] + 0.30f * mod_rate, 0.0f, 1.0f);
        float timb_n = clampf(inst->smooth[PARAM_TIMBRE] + 0.30f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.30f * mod_space, 0.0f, 1.0f);

        /* Stufe 1: Orbit-LFOs & harmonische Traeger */
        inst->orbit_lfo1 = wrap01f(inst->orbit_lfo1 + (0.04f + 0.90f * rate_n) * inv_sr);
        inst->orbit_lfo2 = wrap01f(inst->orbit_lfo2 + (0.065f + 1.35f * rate_n) * inv_sr);

        float lfo1 = sinf(inst->orbit_lfo1 * PLANET_TWO_PI);
        float lfo2 = sinf(inst->orbit_lfo2 * PLANET_TWO_PI);

        uint32_t body_idx = (uint32_t)clampf(inst->smooth[PARAM_PRESET] + 0.5f, 0.0f, 11.0f);
        const planet_body_spec_t* body = &g_planet_bodies[body_idx];
        float hz_b = clampf(hz * body->base_scale, 24.0f, 600.0f);
        float whistler = sinf((float)inst->sample_counter * (PLANET_TWO_PI * body->drift_hz * inv_sr));
        float f_root = clampf(hz_b * (1.0f + 0.015f * timb_n * lfo1), 24.0f, 600.0f);
        float f_fifth = clampf(hz_b * body->r_fifth * (1.0f + 0.020f * timb_n * lfo2), 36.0f, 900.0f);
        float f_oct = clampf(hz_b * body->r_oct * (1.0f - 0.018f * timb_n * lfo1), 48.0f, 1200.0f);
        float f_upper = clampf(hz_b * (body->r_upper + 1.4f * timb_n) * (1.0f + 0.025f * timb_n * lfo2), 72.0f, 2400.0f);

        inst->p_root = wrap01f(inst->p_root + f_root * inv_sr);
        inst->p_fifth = wrap01f(inst->p_fifth + f_fifth * inv_sr);
        inst->p_oct = wrap01f(inst->p_oct + f_oct * inv_sr);
        inst->p_upper = wrap01f(inst->p_upper + f_upper * inv_sr);

        float s_root = sinf(inst->p_root * PLANET_TWO_PI);
        float s_fifth = sinf(inst->p_fifth * PLANET_TWO_PI + 0.4f * timb_n * s_root);
        float s_oct = sinf(inst->p_oct * PLANET_TWO_PI + 0.6f * timb_n * s_fifth);
        float s_upper = sinf(inst->p_upper * PLANET_TWO_PI);

        float s_sub = sinf(inst->p_root * PLANET_TWO_PI * 0.5f - 0.25f * timb_n * s_root);
        float chord_mix = s_sub * (0.55f * body->sub_w + 0.10f * whistler * body->whistler_w)
                        + s_root * 0.40f
                        + s_fifth * (0.16f + 0.22f * timb_n)
                        + s_oct * (0.14f + 0.20f * timb_n)
                        + s_upper * (0.04f + 0.20f * timb_n);
        float fold_drive = 1.0f + 1.25f * timb_n;
        float folded = sinf(chord_mix * fold_drive * 1.5707963f) * 0.30f + tanhf(chord_mix * fold_drive) * 0.70f;
        float planet_core = folded * 0.54f;

        /* Stufe 2: Deterministische Konjunktions-Impulse */
        if (inst->conj_cooldown > 0u) {
            inst->conj_cooldown -= 1u;
        }
        float conj_rate = 0.4f + 4.5f * rate_n;
        inst->conj_accum += conj_rate * inv_sr;
        float u_trig = det_unit_float(inst, 161ULL);
        if (inst->conj_accum >= (0.85f + 0.30f * u_trig) && inst->conj_cooldown == 0u) {
            float u_r = det_unit_float(inst, 162ULL);
            float u_a = det_unit_float(inst, 163ULL);
            float u_p = det_bipolar_float(inst, 164ULL);

            inst->conj_accum = 0.0f;
            inst->conj_ratio = (u_r < 0.35f) ? 1.5f : ((u_r < 0.70f) ? 2.0f : 3.0f);
            inst->conj_env = 0.25f + 0.75f * u_a;
            inst->conj_pan = u_p * (0.45f + 0.55f * space_n);
            inst->conj_cooldown = (uint32_t)(sr * (0.08 + 0.28 * (1.0 - 0.65 * rate_n)));
        }

        float c_decay = 6.5f + 12.0f * (1.0f - 0.45f * timb_n);
        inst->conj_env *= expf(-c_decay * inv_sr);
        if (inst->conj_env < 1e-6f) inst->conj_env = 0.0f;

        float f_conj = clampf(hz * inst->conj_ratio * (1.0f + 0.02f * lfo1), 40.0f, 2200.0f);
        inst->conj_phase = wrap01f(inst->conj_phase + f_conj * inv_sr);
        float conj_tone = sinf(inst->conj_phase * PLANET_TWO_PI) * inst->conj_env * (0.14f + 0.26f * timb_n);

        /* Stufe 3: Kosmischer Schleier & Stereo-Raum */
        float n_raw = det_bipolar_float(inst, 165ULL);
        inst->veil_lp += (n_raw - inst->veil_lp) * veil_lp_a;
        inst->veil_hp += (inst->veil_lp - inst->veil_hp) * veil_hp_a;
        float cosmic_veil = (inst->veil_lp - inst->veil_hp) * (0.03f + 0.10f * timb_n) * (0.65f + 0.35f * lfo2);

        inst->space_lfo = wrap01f(inst->space_lfo + (0.03f + 0.70f * rate_n) * inv_sr);
        float pan = clampf(inst->conj_pan + 0.25f * space_n * sinf(inst->space_lfo * PLANET_TWO_PI), -0.85f, 0.85f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = planet_core * (0.86f + 0.14f * lfo1) + conj_tone * w_l + cosmic_veil * 0.85f;
        float sig_r = planet_core * (0.86f - 0.14f * lfo1) + conj_tone * w_r + cosmic_veil * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.40f + 1.10f * space_n * body->az_spread);

        float raw_l = mid + side;
        float raw_r = mid - side;

        float lvl = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float out_gain = (lvl <= 0.01f) ? 0.0f : (powf(lvl, 0.80f) * 0.50f);
        float dc_l = raw_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = raw_l; inst->dc_y_l = dc_l;
        float dc_r_val = raw_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = raw_r; inst->dc_y_r = dc_r_val;
        float sc_l = soft_clip(dc_l * out_gain, 0.72f);
        float sc_r = soft_clip(dc_r_val * out_gain, 0.72f);
        const float dc2_r = expf(-PLANET_TWO_PI * 42.0f * inv_sr);
          float p2_l = sc_l - inst->dc2_x_l + dc2_r * inst->dc2_y_l;
        inst->dc2_x_l = sc_l; inst->dc2_y_l = p2_l;
        float p2_r = sc_r - inst->dc2_x_r + dc2_r * inst->dc2_y_r;
        inst->dc2_x_r = sc_r; inst->dc2_y_r = p2_r;
        out_l[i] = p2_l;
        out_r[i] = p2_r;
        inst->sample_counter += 1ULL;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    planet_create,
    planet_destroy,
    planet_reset,
    planet_set_sample_rate,
    planet_get_io_spec,
    planet_get_param_count,
    planet_get_param_info,
    planet_set_param,
    planet_get_param,
    planet_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
