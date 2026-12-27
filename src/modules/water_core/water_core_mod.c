#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WATER_CORE_DEFAULT_SEED 1337ULL
#define WATER_CORE_TWO_PI 6.28318530717958647692f

typedef enum water_core_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} water_core_param_idx_t;

typedef struct water_core_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;
    float wc_dc_xl, wc_dc_xr, wc_dc_yl, wc_dc_yr;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Stroemungsturbulenz & Filter */
    float flow_lfo_phase;
    float swirl_lfo_phase;
    float flow_lp1;
    float flow_lp2;
    float flow_bp;

    /* Stufe 2: Blasen-Resonanzen & Plopps */
    float bub_accum;
    float bub_env;
    float bub_freq_start;
    float bub_freq_end;
    float bub_phase;
    uint32_t bub_cooldown;

    /* Stufe 3: Gischt & Stereo-Strömungsfeld */
    float spray_lp;
    float spray_hp;
    float stereo_lfo_phase;
} water_core_inst_t;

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

static float det_unit_float(const water_core_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const water_core_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void water_core_reset_state(water_core_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : WATER_CORE_DEFAULT_SEED;
    inst->sample_counter = 0ULL;
    inst->wc_dc_xl = inst->wc_dc_xr = inst->wc_dc_yl = inst->wc_dc_yr = 0.0f;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->flow_lfo_phase = det_unit_float(inst, 1ULL);
    inst->swirl_lfo_phase = det_unit_float(inst, 2ULL);
    inst->flow_lp1 = 0.0f;
    inst->flow_lp2 = 0.0f;
    inst->flow_bp = 0.0f;

    inst->bub_accum = 0.70f;
    inst->bub_env = 0.0f;
    inst->bub_freq_start = 420.0f;
    inst->bub_freq_end = 900.0f;
    inst->bub_phase = det_unit_float(inst, 3ULL);
    inst->bub_cooldown = 0u;

    inst->spray_lp = 0.0f;
    inst->spray_hp = 0.0f;
    inst->stereo_lfo_phase = det_unit_float(inst, 4ULL);
}

static synaps_dsp_status_t water_core_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_core_inst_t* inst = (water_core_inst_t*)calloc(1, sizeof(water_core_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    water_core_reset_state(inst, WATER_CORE_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void water_core_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t water_core_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    water_core_reset_state((water_core_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_core_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_core_inst_t* inst = (water_core_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void water_core_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const water_core_inst_t* inst = (const water_core_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t water_core_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t water_core_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_core_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_core_inst_t* inst = (water_core_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float water_core_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const water_core_inst_t* inst = (const water_core_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t water_core_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                water_core_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                water_core_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                water_core_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_core_inst_t* inst = (water_core_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float spray_lp_a = 1.0f - expf(-WATER_CORE_TWO_PI * 4000.0f * inv_sr);
    float spray_hp_a = 1.0f - expf(-WATER_CORE_TWO_PI * 1400.0f * inv_sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    const float wc_dc_r = expf(-6.2831853f * 20.0f / (float)((ctx->sample_rate > 1.0) ? ctx->sample_rate : 48000.0));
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

        /* Stufe 1: Stroemungs-LFOs & gefilterte Turbulenz */
        inst->flow_lfo_phase = wrap01f(inst->flow_lfo_phase + (0.12f + 1.8f * rate_n) * inv_sr);
        inst->swirl_lfo_phase = wrap01f(inst->swirl_lfo_phase + (0.35f + 4.2f * rate_n) * inv_sr);

        float flow_lfo = sinf(inst->flow_lfo_phase * WATER_CORE_TWO_PI);
        float swirl_lfo = sinf(inst->swirl_lfo_phase * WATER_CORE_TWO_PI);

        float n_base = det_bipolar_float(inst, 91ULL);
        float lp_cut = clampf(hz * (3.5f + 8.0f * timb_n) * (1.0f + 0.35f * flow_lfo), 90.0f, 4500.0f);
        float lp_a = 1.0f - expf(-WATER_CORE_TWO_PI * lp_cut * inv_sr);

        inst->flow_lp1 += (n_base - inst->flow_lp1) * lp_a;
        inst->flow_lp2 += (inst->flow_lp1 - inst->flow_lp2) * lp_a;

        float bp_cut = clampf(hz * (6.0f + 14.0f * timb_n) * (1.0f + 0.40f * swirl_lfo), 180.0f, 6000.0f);
        float bp_a = 1.0f - expf(-WATER_CORE_TWO_PI * bp_cut * inv_sr);
        inst->flow_bp += (n_base - inst->flow_bp) * bp_a;

        float current_sig = inst->flow_lp2 * (0.95f + 0.25f * flow_lfo)
                          + (n_base - inst->flow_bp) * (0.20f + 0.55f * timb_n);

        /* Stufe 2: Blasen-Resonanzen (aufsteigende Blasenfrequenz) */
        if (inst->bub_cooldown > 0u) {
            inst->bub_cooldown -= 1u;
        }
        float bub_rate = 1.2f + 12.0f * rate_n;
        inst->bub_accum += bub_rate * inv_sr;
        float u_trig = det_unit_float(inst, 92ULL);
        if (inst->bub_accum >= (0.85f + 0.30f * u_trig) && inst->bub_cooldown == 0u) {
            float u_f = det_unit_float(inst, 93ULL);
            float u_a = det_unit_float(inst, 95ULL);
            inst->bub_accum = 0.0f;
            inst->bub_freq_start = clampf(hz * (3.0f + 9.0f * u_f), 140.0f, 1600.0f);
            float next_env = 0.30f + 0.70f * u_a;
            inst->bub_env = (inst->bub_env > next_env) ? inst->bub_env : (0.55f * inst->bub_env + 0.45f * next_env);
            inst->bub_cooldown = (uint32_t)(sr * (0.02 + 0.09 * (1.0 - 0.75 * rate_n)));
        }

        float bub_decay = 28.0f + 42.0f * (1.0f - 0.5f * timb_n);
        inst->bub_env *= expf(-bub_decay * inv_sr);
        if (inst->bub_env < 1e-6f) inst->bub_env = 0.0f;

        float env_inv = clampf(1.0f - inst->bub_env, 0.0f, 1.0f);
        float bub_hz = inst->bub_freq_start + (inst->bub_freq_end - inst->bub_freq_start) * env_inv;
        inst->bub_phase = wrap01f(inst->bub_phase + bub_hz * inv_sr);
        float bub_sig = sinf(inst->bub_phase * WATER_CORE_TWO_PI) * inst->bub_env * (0.20f + 0.50f * timb_n);

        /* Stufe 3: Gischt & Stereo-Strömungsfeld */
        float n_spray = det_bipolar_float(inst, 96ULL);
        inst->spray_lp += (n_spray - inst->spray_lp) * spray_lp_a;
        inst->spray_hp += (inst->spray_lp - inst->spray_hp) * spray_hp_a;
        float spray_sig = (inst->spray_lp - inst->spray_hp)
                        * (0.08f + 0.32f * timb_n)
                        * (0.40f + 0.60f * fabsf(swirl_lfo));

        inst->stereo_lfo_phase = wrap01f(inst->stereo_lfo_phase + (0.10f + 1.5f * rate_n) * inv_sr);
        float pan = sinf(inst->stereo_lfo_phase * WATER_CORE_TWO_PI);

        float sig_l = current_sig * (0.85f + 0.12f * flow_lfo)
                    + bub_sig * (0.75f + 0.25f * pan)
                    + spray_sig * (0.38f + 0.12f * pan);
        float sig_r = current_sig * (0.85f - 0.12f * flow_lfo)
                    + bub_sig * (0.75f - 0.25f * pan)
                    + spray_sig * (0.38f - 0.12f * pan);

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        /* wc_hydro_spatial_v2 */
        float wc_t = (float)inst->sample_counter * (6.2831853f * 0.11f / 48000.0f);
        float wc_az = sinf(wc_t);
        float wc_qd = cosf(wc_t * 0.5f);
        float wc_xl = (mid + side * (1.0f + 0.12f * wc_az)) * gain + side * (0.13f * wc_qd);
        float wc_xr = (mid - side * (1.0f - 0.12f * wc_az)) * gain - side * (0.13f * wc_qd);
        float wc_dl = wc_xl - inst->wc_dc_xl + wc_dc_r * inst->wc_dc_yl;
        float wc_dr = wc_xr - inst->wc_dc_xr + wc_dc_r * inst->wc_dc_yr;
        inst->wc_dc_xl = wc_xl; inst->wc_dc_yl = wc_dl;
        inst->wc_dc_xr = wc_xr; inst->wc_dc_yr = wc_dr;
        out_l[i] = tanhf(wc_dl * 0.92f);
        out_r[i] = tanhf(wc_dr * 0.92f);

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    water_core_create,
    water_core_destroy,
    water_core_reset,
    water_core_set_sample_rate,
    water_core_get_io_spec,
    water_core_get_param_count,
    water_core_get_param_info,
    water_core_set_param,
    water_core_get_param,
    water_core_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
