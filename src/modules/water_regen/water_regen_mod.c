#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WATER_REGEN_DEFAULT_SEED 1337ULL
#define WATER_REGEN_TWO_PI 6.28318530717958647692f

typedef enum water_regen_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} water_regen_param_idx_t;

typedef struct water_regen_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;
    float wr_dc_xl, wr_dc_xr, wr_dc_yl, wr_dc_yr;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Regen-Schleier & Böen-LFO */
    float gust_lfo_phase;
    float veil_lp1;
    float veil_lp2;
    float veil_bp;

    /* Stufe 2: Einzelne Regentropfen & Prassel-Impulse */
    float pitter_accum;
    float pitter_env;
    float pitter_f0;
    float pitter_f1;
    float pitter_phase;
    float pitter_pan;
    uint32_t pitter_cooldown;

    /* Stufe 3: Feines Prasseln & Stereo-Raum */
    float patter_lp;
    float patter_hp;
    float space_lfo_phase;
} water_regen_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "Core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "Motion",  0.0f,   1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "Timbre",  0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "Space",   0.0f,   1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "Output",  0.0f,   1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static float det_unit_float(const water_regen_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const water_regen_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void water_regen_reset_state(water_regen_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : WATER_REGEN_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->gust_lfo_phase = det_unit_float(inst, 1ULL);
    inst->veil_lp1 = 0.0f;
    inst->veil_lp2 = 0.0f;
    inst->veil_bp = 0.0f;

    inst->pitter_accum = 0.80f;
    inst->pitter_env = 0.0f;
    inst->pitter_f0 = 600.0f;
    inst->pitter_f1 = 1800.0f;
    inst->pitter_phase = det_unit_float(inst, 2ULL);
    inst->pitter_pan = 0.0f;
    inst->pitter_cooldown = 0u;

    inst->patter_lp = 0.0f;
    inst->patter_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 3ULL);
}

static synaps_dsp_status_t water_regen_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_regen_inst_t* inst = (water_regen_inst_t*)calloc(1, sizeof(water_regen_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    water_regen_reset_state(inst, WATER_REGEN_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void water_regen_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t water_regen_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    water_regen_reset_state((water_regen_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_regen_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_regen_inst_t* inst = (water_regen_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void water_regen_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const water_regen_inst_t* inst = (const water_regen_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t water_regen_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t water_regen_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_regen_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_regen_inst_t* inst = (water_regen_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float water_regen_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const water_regen_inst_t* inst = (const water_regen_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t water_regen_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                water_regen_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                water_regen_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                water_regen_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_regen_inst_t* inst = (water_regen_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float patter_lp_a = 1.0f - expf(-WATER_REGEN_TWO_PI * 5000.0f * inv_sr);
    float patter_hp_a = 1.0f - expf(-WATER_REGEN_TWO_PI * 2600.0f * inv_sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    const float wr_dc_r = expf(-6.2831853f * 20.0f / (float)((ctx->sample_rate > 1.0) ? ctx->sample_rate : 48000.0));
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

        /* Stufe 1: Regen-Schleier & Böen-LFO */
        inst->gust_lfo_phase = wrap01f(inst->gust_lfo_phase + (0.14f + 2.2f * rate_n) * inv_sr);
        float gust = sinf(inst->gust_lfo_phase * WATER_REGEN_TWO_PI);

        float n_veil = det_bipolar_float(inst, 121ULL);
        float lp_cut = clampf(hz * (6.0f + 14.0f * timb_n) * (1.0f + 0.25f * gust), 160.0f, 6400.0f);
        float lp_a = 1.0f - expf(-WATER_REGEN_TWO_PI * lp_cut * inv_sr);
        inst->veil_lp1 += (n_veil - inst->veil_lp1) * lp_a;
        inst->veil_lp2 += (inst->veil_lp1 - inst->veil_lp2) * lp_a;

        float bp_cut = clampf(hz * (12.0f + 22.0f * timb_n) * (1.0f + 0.20f * gust), 350.0f, 8200.0f);
        float bp_a = 1.0f - expf(-WATER_REGEN_TWO_PI * bp_cut * inv_sr);
        inst->veil_bp += (n_veil - inst->veil_bp) * bp_a;

        float rain_veil = inst->veil_lp2 * (0.65f + 0.20f * gust)
                        + (n_veil - inst->veil_bp) * (0.35f + 0.55f * timb_n);

        /* Stufe 2: Einzelne Regentropfen & Prassel-Impulse */
        if (inst->pitter_cooldown > 0u) {
            inst->pitter_cooldown -= 1u;
        }
        float pitter_rate = 4.0f + 28.0f * rate_n;
        inst->pitter_accum += pitter_rate * inv_sr;
        float u_trig = det_unit_float(inst, 122ULL);
        if (inst->pitter_accum >= (0.85f + 0.30f * u_trig) && inst->pitter_cooldown == 0u) {
            float u_f = det_unit_float(inst, 123ULL);
            float u_s = det_unit_float(inst, 124ULL);
            float u_a = det_unit_float(inst, 125ULL);
            float u_p = det_bipolar_float(inst, 126ULL);

            inst->pitter_accum = 0.0f;
            inst->pitter_f0 = clampf(hz * (6.0f + 18.0f * u_f), 320.0f, 3200.0f);
            inst->pitter_f1 = clampf(inst->pitter_f0 * (1.25f + 1.45f * u_s) * (0.85f + 0.60f * timb_n), 500.0f, 6400.0f);
            inst->pitter_env = 0.22f + 0.78f * u_a;
            inst->pitter_pan = u_p * (0.45f + 0.55f * space_n);
            inst->pitter_cooldown = (uint32_t)(sr * (0.008 + 0.045 * (1.0 - 0.75 * rate_n)));
        }

        float p_decay = 55.0f + 75.0f * (1.0f - 0.35f * timb_n);
        inst->pitter_env *= expf(-p_decay * inv_sr);
        if (inst->pitter_env < 1e-6f) inst->pitter_env = 0.0f;

        float sweep = clampf(1.0f - inst->pitter_env, 0.0f, 1.0f);
        float pitter_hz = inst->pitter_f0 + (inst->pitter_f1 - inst->pitter_f0) * sweep;
        inst->pitter_phase = wrap01f(inst->pitter_phase + pitter_hz * inv_sr);
        float pitter_sig = sinf(inst->pitter_phase * WATER_REGEN_TWO_PI) * inst->pitter_env * (0.16f + 0.42f * timb_n);

        /* Stufe 3: Feines Prasseln & Stereo-Raum */
        float n_patter = det_bipolar_float(inst, 127ULL);
        inst->patter_lp += (n_patter - inst->patter_lp) * patter_lp_a;
        inst->patter_hp += (inst->patter_lp - inst->patter_hp) * patter_hp_a;
        float patter_sig = (inst->patter_lp - inst->patter_hp)
                         * (0.05f + 0.18f * timb_n)
                         * (0.50f + 0.50f * fabsf(gust));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.12f + 1.4f * rate_n) * inv_sr);
        float lfo_pan = 0.18f * sinf(inst->space_lfo_phase * WATER_REGEN_TWO_PI);
        float pan = clampf(inst->pitter_pan + lfo_pan * space_n, -0.90f, 0.90f);

        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = rain_veil * (0.85f + 0.12f * gust) + pitter_sig * w_l + patter_sig * 0.38f;
        float sig_r = rain_veil * (0.85f - 0.12f * gust) + pitter_sig * w_r + patter_sig * 0.52f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        /* wr_hydro_spatial_v2 */
        float wr_t = (float)inst->sample_counter * (6.2831853f * 0.23f / 48000.0f);
        float wr_az = sinf(wr_t);
        float wr_qd = cosf(wr_t * 0.5f);
        float wr_xl = (mid + side * (1.0f + 0.12f * wr_az)) * gain + side * (0.09f * wr_qd);
        float wr_xr = (mid - side * (1.0f - 0.12f * wr_az)) * gain - side * (0.09f * wr_qd);
        float wr_dl = wr_xl - inst->wr_dc_xl + wr_dc_r * inst->wr_dc_yl;
        float wr_dr = wr_xr - inst->wr_dc_xr + wr_dc_r * inst->wr_dc_yr;
        inst->wr_dc_xl = wr_xl; inst->wr_dc_yl = wr_dl;
        inst->wr_dc_xr = wr_xr; inst->wr_dc_yr = wr_dr;
        out_l[i] = tanhf(wr_dl * 0.94f);
        out_r[i] = tanhf(wr_dr * 0.94f);

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    water_regen_create,
    water_regen_destroy,
    water_regen_reset,
    water_regen_set_sample_rate,
    water_regen_get_io_spec,
    water_regen_get_param_count,
    water_regen_get_param_info,
    water_regen_set_param,
    water_regen_get_param,
    water_regen_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
