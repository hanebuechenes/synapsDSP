#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define WATER_DEFAULT_SEED 1337ULL
#define WATER_TWO_PI 6.28318530717958647692f

typedef enum water_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} water_param_idx_t;

typedef struct water_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Stroemungs-Bett & Wirbel-Resonanz */
    float eddy_lfo_phase;
    float current_lfo_phase;
    float sub_phase;
    float stream_lp1;
    float stream_lp2;

    /* Stufe 2: Blasen- & Tropfen-Impulse */
    float ripple_accum;
    float ripple_env;
    float ripple_f0;
    float ripple_f1;
    float ripple_phase;
    float ripple_pan;
    uint32_t ripple_cooldown;

    /* Stufe 3: Oberflaechen-Knistern & Stereo-Raum */
    float surface_lp;
    float surface_hp;
    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float space_lfo_phase;
} water_inst_t;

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

static float det_unit_float(const water_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const water_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void water_reset_state(water_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : WATER_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->eddy_lfo_phase = det_unit_float(inst, 1ULL);
    inst->current_lfo_phase = det_unit_float(inst, 2ULL);
    inst->sub_phase = det_unit_float(inst, 3ULL);
    inst->stream_lp1 = 0.0f;
    inst->stream_lp2 = 0.0f;

    inst->ripple_accum = 0.75f;
    inst->ripple_env = 0.0f;
    inst->ripple_f0 = 360.0f;
    inst->ripple_f1 = 1280.0f;
    inst->ripple_phase = det_unit_float(inst, 4ULL);
    inst->ripple_pan = 0.0f;
    inst->ripple_cooldown = 0u;

    inst->surface_lp = 0.0f;
    inst->surface_hp = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 5ULL);
}

static synaps_dsp_status_t water_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_inst_t* inst = (water_inst_t*)calloc(1, sizeof(water_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    water_reset_state(inst, WATER_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void water_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t water_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    water_reset_state((water_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_inst_t* inst = (water_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void water_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const water_inst_t* inst = (const water_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t water_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t water_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_inst_t* inst = (water_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float water_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const water_inst_t* inst = (const water_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t water_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                water_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                water_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                water_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_inst_t* inst = (water_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float surf_lp_a = 1.0f - expf(-WATER_TWO_PI * 8800.0f * inv_sr);
    float surf_hp_a = 1.0f - expf(-WATER_TWO_PI * 2200.0f * inv_sr);
    float dc_r = expf(-WATER_TWO_PI * 20.0f * inv_sr);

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

        /* Stufe 1: Stroemungs-Bett & Wirbel-Resonanz */
        inst->eddy_lfo_phase = wrap01f(inst->eddy_lfo_phase + (0.11f + 1.5f * rate_n) * inv_sr);
        inst->current_lfo_phase = wrap01f(inst->current_lfo_phase + (0.06f + 0.85f * rate_n) * inv_sr);

        float eddy = sinf(inst->eddy_lfo_phase * WATER_TWO_PI);
        float current = 0.5f + 0.5f * sinf(inst->current_lfo_phase * WATER_TWO_PI);

        float sub_hz = clampf(hz * (0.65f + 0.14f * timb_n * eddy), 22.0f, 280.0f);
        inst->sub_phase = wrap01f(inst->sub_phase + sub_hz * inv_sr);
        float sub_sig = sinf(inst->sub_phase * WATER_TWO_PI) * (0.12f + 0.20f * timb_n) * (0.50f + 0.50f * current);

        float st_cut = clampf(hz * (4.5f + 15.0f * timb_n) * (0.60f + 0.60f * current), 120.0f, 5200.0f);
        float st_a = 1.0f - expf(-WATER_TWO_PI * st_cut * inv_sr);
        float n_stream = det_bipolar_float(inst, 231ULL);
        inst->stream_lp1 += (n_stream - inst->stream_lp1) * st_a;
        inst->stream_lp2 += (inst->stream_lp1 - inst->stream_lp2) * st_a;

        float stream_core = tanhf((inst->stream_lp2 * (1.25f + 1.55f * timb_n) * (0.55f + 0.45f * current) + sub_sig)
                                  * (1.05f + 1.25f * timb_n)) * 0.58f;

        /* Stufe 2: Blasen- & Tropfen-Impulse */
        if (inst->ripple_cooldown > 0u) {
            inst->ripple_cooldown -= 1u;
        }
        float rip_rate = 1.8f + 15.0f * rate_n;
        inst->ripple_accum += rip_rate * inv_sr;
        float u_trig = det_unit_float(inst, 232ULL);
        if (inst->ripple_accum >= (0.85f + 0.30f * u_trig) && inst->ripple_cooldown == 0u) {
            float u_f = det_unit_float(inst, 233ULL);
            float u_s = det_unit_float(inst, 234ULL);
            float u_a = det_unit_float(inst, 235ULL);
            float u_p = det_bipolar_float(inst, 236ULL);

            inst->ripple_accum = 0.0f;
            inst->ripple_f0 = clampf(hz * (3.5f + 13.0f * u_f), 130.0f, 2000.0f);
            inst->ripple_f1 = clampf(inst->ripple_f0 * (1.15f + 1.55f * u_s) * (0.85f + 0.50f * timb_n), 210.0f, 4200.0f);
            inst->ripple_env = 0.22f + 0.78f * u_a;
            inst->ripple_pan = u_p * (0.45f + 0.55f * space_n);
            inst->ripple_cooldown = (uint32_t)(sr * (0.015 + 0.11 * (1.0 - 0.70 * rate_n)));
        }

        float r_decay = 16.0f + 28.0f * (1.0f - 0.40f * timb_n);
        inst->ripple_env *= expf(-r_decay * inv_sr);
        if (inst->ripple_env < 1e-6f) inst->ripple_env = 0.0f;

        float sweep = clampf(1.0f - inst->ripple_env, 0.0f, 1.0f);
        float rip_hz = inst->ripple_f0 + (inst->ripple_f1 - inst->ripple_f0) * sweep;
        inst->ripple_phase = wrap01f(inst->ripple_phase + rip_hz * inv_sr);
        float ripple_tone = sinf(inst->ripple_phase * WATER_TWO_PI) * inst->ripple_env * (0.18f + 0.32f * timb_n);

        /* Stufe 3: Oberflaechen-Knistern & Stereo-Raum */
        float n_surf = det_bipolar_float(inst, 237ULL);
        inst->surface_lp += (n_surf - inst->surface_lp) * surf_lp_a;
        inst->surface_hp += (inst->surface_lp - inst->surface_hp) * surf_hp_a;
        float surface_sig = (inst->surface_lp - inst->surface_hp)
                          * (0.045f + 0.17f * timb_n)
                          * (0.45f + 0.55f * current);

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.10f + 1.25f * rate_n) * inv_sr);
        float pan = clampf(inst->ripple_pan + 0.20f * space_n * sinf(inst->space_lfo_phase * WATER_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = stream_core * (0.86f + 0.14f * eddy) + ripple_tone * w_l + surface_sig * 0.85f;
        float sig_r = stream_core * (0.86f - 0.14f * eddy) + ripple_tone * w_r + surface_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float raw_l = tanhf((mid + side) * gain);
        float raw_r = tanhf((mid - side) * gain);
        float dc_l = raw_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        float dc_r_out = raw_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_l = raw_l;
        inst->dc_x_r = raw_r;
        inst->dc_y_l = dc_l;
        inst->dc_y_r = dc_r_out;
        out_l[i] = dc_l;
        out_r[i] = dc_r_out;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    water_create,
    water_destroy,
    water_reset,
    water_set_sample_rate,
    water_get_io_spec,
    water_get_param_count,
    water_get_param_info,
    water_set_param,
    water_get_param,
    water_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
