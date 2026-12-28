#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define ESTAT_DEFAULT_SEED 1337ULL
#define ESTAT_TWO_PI 6.28318530717958647692f

typedef enum estat_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_CORONA_RATE,
    PARAM_ARC_ENERGY,
    PARAM_LICHT_MODES,
    PARAM_COMB_FB,
    PARAM_CHARGE_DRIFT,
    PARAM_COUNT
} estat_param_idx_t;

typedef struct estat_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Statik-Feld-Oszillatoren & Kopplung */
    float stat_lfo_phase;
    float p1;
    float p2;
    float p3;
    float fb_state;

    /* Stufe 2: Entladungs-Impulse & Sweeps */
    float disch_accum;
    float disch_env;
    float disch_f0;
    float disch_f1;
    float disch_phase;
    float disch_pan;
    uint32_t disch_cooldown;

    /* Stufe 3: Hochfrequentes Knistern & Stereo-Raum */
    float es_lp;
    float es_hp;
    float space_lfo_phase;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;
    float estat_corona_env;
    float estat_charge_ph;
    float estat_comb_l;
    float estat_comb_r;
    uint32_t estat_rng;

} estat_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "Core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "Motion",  0.0f,   1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "Timbre",  0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "Space",   0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
        { 4u, "level",        "Level",        "",   "Output",     0.0f,  1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "corona_rate",  "Corona Rate",  "Hz", "Discharge",  0.2f, 45.0f,  8.50f, 0.10f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "arc_energy",   "Arc Energy",   "",   "Discharge",  0.0f,  1.0f,  0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "licht_modes",  "Lichtenberg",  "",   "Resonator",  1.0f,  8.0f,  4.00f, 1.00f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "comb_fb",      "Comb FB",      "",   "Resonator",  0.0f,  0.92f, 0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "charge_drift", "Charge Drift", "",   "Field",      0.0f,  1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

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

static float det_unit_float(const estat_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const estat_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void estat_reset_state(estat_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : ESTAT_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->stat_lfo_phase = det_unit_float(inst, 1ULL);
    inst->p1 = det_unit_float(inst, 2ULL);
    inst->p2 = det_unit_float(inst, 3ULL);
    inst->p3 = det_unit_float(inst, 4ULL);
    inst->fb_state = 0.0f;

    inst->disch_accum = 0.75f;
    inst->disch_env = 0.0f;
    inst->disch_f0 = 360.0f;
    inst->disch_f1 = 1620.0f;
    inst->disch_phase = det_unit_float(inst, 5ULL);
    inst->disch_pan = 0.0f;
    inst->disch_cooldown = 0u;

    inst->es_lp = 0.0f;
    inst->es_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 6ULL);
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->estat_corona_env = 0.0f;
    inst->estat_charge_ph = 0.0f;
    inst->estat_comb_l = 0.0f;
    inst->estat_comb_r = 0.0f;
    inst->estat_rng = (uint32_t)(inst->seed ? inst->seed : 1337u) ^ 0x9E3779B9u;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t estat_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    estat_inst_t* inst = (estat_inst_t*)calloc(1, sizeof(estat_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    estat_reset_state(inst, ESTAT_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void estat_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t estat_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    estat_reset_state((estat_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t estat_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    estat_inst_t* inst = (estat_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void estat_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const estat_inst_t* inst = (const estat_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t estat_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t estat_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t estat_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    estat_inst_t* inst = (estat_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float estat_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const estat_inst_t* inst = (const estat_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t estat_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                estat_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                estat_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                estat_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    estat_inst_t* inst = (estat_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float e_lp_a = 1.0f - expf(-ESTAT_TWO_PI * 10400.0f * inv_sr);
    float e_hp_a = 1.0f - expf(-ESTAT_TWO_PI * 2400.0f * inv_sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    for (uint32_t i = 0u; i < ctx->num_frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch), 28.0f, 420.0f);
        float rate_n = clampf(inst->smooth[PARAM_RATE] + 0.30f * mod_rate, 0.0f, 1.0f);
        float timb_n = clampf(inst->smooth[PARAM_TIMBRE] + 0.30f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.30f * mod_space, 0.0f, 1.0f);
        float gain = inst->smooth[PARAM_LEVEL] * 0.70f;

        /* Stufe 1: Statik-Feld-Oszillatoren & Kopplung */
        inst->stat_lfo_phase = wrap01f(inst->stat_lfo_phase + (0.18f + 2.30f * rate_n) * inv_sr);
        float s_lfo = sinf(inst->stat_lfo_phase * ESTAT_TWO_PI);
        float s_cos = cosf(inst->stat_lfo_phase * ESTAT_TWO_PI);

        float ratio2 = 1.618f + 0.08f * s_lfo;
        float ratio3 = 2.718f + 0.10f * s_cos;

        float f1 = clampf(hz * (1.0f + 0.04f * s_lfo), 24.0f, 1200.0f);
        float f2 = clampf(f1 * ratio2, 48.0f, 4200.0f);
        float f3 = clampf(f1 * ratio3, 72.0f, 5400.0f);

        float stat_coup = 0.012f * (0.4f + 0.6f * fabsf(s_cos));
        inst->p1 = wrap01f(inst->p1 + f1 * inv_sr + inst->fb_state * stat_coup);
        inst->p2 = wrap01f(inst->p2 + f2 * inv_sr + sinf(inst->p1 * ESTAT_TWO_PI) * stat_coup * 0.85f);
        inst->p3 = wrap01f(inst->p3 + f3 * inv_sr + cosf(inst->p2 * ESTAT_TWO_PI) * stat_coup * 0.65f);

        float e1 = sinf(inst->p1 * ESTAT_TWO_PI) * 0.40f;
        float e2 = sinf(inst->p2 * ESTAT_TWO_PI) * 0.04f;
        float e3 = sinf(inst->p3 * ESTAT_TWO_PI) * 0.03f;

        inst->fb_state = tanhf((e1 + e2 + e3) * 0.85f);
        float es_core = inst->fb_state * 0.14f;

        /* Stufe 2: Entladungs-Impulse & Sweeps */
        if (inst->disch_cooldown > 0u) {
            inst->disch_cooldown -= 1u;
        }
        float d_rate = 2.4f + 19.0f * rate_n;
        inst->disch_accum += d_rate * inv_sr;
        float u_trig = det_unit_float(inst, 411ULL);
        if (inst->disch_accum >= (0.85f + 0.30f * u_trig) && inst->disch_cooldown == 0u) {
            float u_f = det_unit_float(inst, 412ULL);
            float u_s = det_unit_float(inst, 413ULL);
            float u_a = det_unit_float(inst, 414ULL);
            float u_p = det_bipolar_float(inst, 415ULL);

            float mult = (u_f < 0.33f) ? 2.25f : ((u_f < 0.66f) ? ratio2 : ratio3);
            inst->disch_accum = 0.0f;
            inst->disch_f0 = clampf(hz * mult * (0.85f + 0.42f * u_s), 120.0f, 4400.0f);
            inst->disch_f1 = clampf(inst->disch_f0 * (0.70f + 0.85f * timb_n), 150.0f, 5800.0f);
            inst->disch_env = 0.25f + 0.75f * u_a;
            inst->disch_pan = u_p * (0.45f + 0.55f * space_n);
            inst->disch_cooldown = (uint32_t)(sr * (0.010 + 0.090 * (1.0 - 0.70 * rate_n)));
        }

        float d_decay = 20.0f + 34.0f * (1.0f - 0.35f * timb_n);
        inst->disch_env *= expf(-d_decay * inv_sr);
        if (inst->disch_env < 1e-6f) inst->disch_env = 0.0f;

        /* Sirenen-Sinus entfernt: stattdessen trockener Entladungs-Transienten-Burst */
        float burst_n = det_bipolar_float(inst, 419ULL);
        float disch_tone = burst_n * inst->disch_env * (0.08f + 0.55f * timb_n);

        /* Stufe 3: Hochfrequentes Knistern & Stereo-Raum */
        float n_es = det_bipolar_float(inst, 416ULL);
        inst->es_lp += (n_es - inst->es_lp) * e_lp_a;
        inst->es_hp += (inst->es_lp - inst->es_hp) * e_hp_a;
        float es_sig = (inst->es_lp - inst->es_hp)
                     * (0.03f + 0.32f * timb_n)
                     * (0.36f + 0.64f * inst->disch_env + 0.24f * fabsf(s_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.15f + 1.45f * rate_n) * inv_sr);
        float pan = clampf(inst->disch_pan + 0.22f * space_n * sinf(inst->space_lfo_phase * ESTAT_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = es_core * (0.86f + 0.14f * s_lfo) + disch_tone * w_l + es_sig * 0.85f;
        float sig_r = es_core * (0.86f - 0.14f * s_lfo) + disch_tone * w_r + es_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

                /* SYNAPS_ESTAT_V11_STAGE */
        inst->estat_rng = inst->estat_rng * 1664525u + 1013904223u;
        float u01 = (float)(inst->estat_rng >> 8) * (1.0f / 16777216.0f);

        float corona_hz = clampf(inst->smooth[PARAM_CORONA_RATE], 0.2f, 45.0f);
        float arc_e     = clampf(inst->smooth[PARAM_ARC_ENERGY], 0.0f, 1.0f);
        float l_modes   = clampf(inst->smooth[PARAM_LICHT_MODES], 1.0f, 8.0f);
        float comb_fb   = clampf(inst->smooth[PARAM_COMB_FB], 0.0f, 0.92f);
        float c_drift   = clampf(inst->smooth[PARAM_CHARGE_DRIFT], 0.0f, 1.0f);

        inst->estat_charge_ph += ESTAT_TWO_PI * (0.015f + 0.08f * c_drift * rate_n) * inv_sr;
        if (inst->estat_charge_ph > ESTAT_TWO_PI) inst->estat_charge_ph -= ESTAT_TWO_PI;
        float charge = 0.5f + 0.5f * sinf(inst->estat_charge_ph);

        float p_hit = clampf(corona_hz * (0.65f + 0.70f * charge) * inv_sr, 0.0f, 0.25f);
        if (u01 < p_hit) {
            inst->estat_corona_env = fmaxf(inst->estat_corona_env, 0.35f + 0.65f * arc_e * (0.4f + 0.6f * u01));
        }
        inst->estat_corona_env *= expf(-inv_sr / (0.008f + 0.045f * (1.0f - arc_e)));
        float spark = (u01 * 2.0f - 1.0f) * inst->estat_corona_env * (0.35f + 0.85f * arc_e);

        mid += spark * 0.55f;
        side += spark * 0.30f * (0.3f + 0.7f * space_n);

        float l_spread = 0.75f + 0.25f * (l_modes / 8.0f);
        float fb_eff = comb_fb * 0.35f * (0.25f + 0.75f * space_n) * l_spread;
        inst->estat_comb_l = tanhf((mid + side) * 0.65f + inst->estat_comb_l * fb_eff);
        inst->estat_comb_r = tanhf((mid - side) * 0.65f - inst->estat_comb_r * fb_eff);
        mid = 0.90f * mid + 0.10f * 0.5f * (inst->estat_comb_l + inst->estat_comb_r);
        side = 0.90f * side + 0.10f * 0.5f * (inst->estat_comb_l - inst->estat_comb_r);

        float raw_l = tanhf((mid + side) * gain);
        float raw_r = tanhf((mid - side) * gain);
        float dc_r = expf(-ESTAT_TWO_PI * 20.0f * inv_sr);

        float dc_l = raw_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = raw_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = raw_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = raw_r;
        inst->dc_y_r = dc_r_val;

        out_l[i] = dc_l;
        out_r[i] = dc_r_val;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    estat_create,
    estat_destroy,
    estat_reset,
    estat_set_sample_rate,
    estat_get_io_spec,
    estat_get_param_count,
    estat_get_param_info,
    estat_set_param,
    estat_get_param,
    estat_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
