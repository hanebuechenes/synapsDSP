#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define SEA_DEFAULT_SEED 1337ULL
#define SEA_TWO_PI 6.28318530717958647692f

typedef enum sea_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} sea_param_idx_t;

typedef struct sea_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;
    float dc_x_l, dc_y_l, dc_x_r, dc_y_r;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Brandungswellen & Tiefsee-Rauschen */
    float swell_lfo_phase;
    float tide_lfo_phase;
    float sub_phase;
    float surf_lp1;
    float surf_lp2;

    /* Stufe 2: Brecher-Impulse & Gischt-Stoesse */
    float breaker_accum;
    float breaker_env;
    float breaker_f0;
    float breaker_f1;
    float breaker_phase;
    float breaker_pan;
    uint32_t breaker_cooldown;

    /* Stufe 3: Kuesten-Gischt & Stereo-Raum */
    float foam_lp;
    float foam_hp;
    float space_lfo_phase;
} sea_inst_t;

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

static float det_unit_float(const sea_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const sea_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void sea_reset_state(sea_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : SEA_DEFAULT_SEED;
    inst->sample_counter = 0ULL;
    inst->dc_x_l = 0.0f; inst->dc_y_l = 0.0f; inst->dc_x_r = 0.0f; inst->dc_y_r = 0.0f;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->swell_lfo_phase = det_unit_float(inst, 1ULL);
    inst->tide_lfo_phase = det_unit_float(inst, 2ULL);
    inst->sub_phase = det_unit_float(inst, 3ULL);
    inst->surf_lp1 = 0.0f;
    inst->surf_lp2 = 0.0f;

    inst->breaker_accum = 0.75f;
    inst->breaker_env = 0.0f;
    inst->breaker_f0 = 180.0f;
    inst->breaker_f1 = 520.0f;
    inst->breaker_phase = det_unit_float(inst, 4ULL);
    inst->breaker_pan = 0.0f;
    inst->breaker_cooldown = 0u;

    inst->foam_lp = 0.0f;
    inst->foam_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 5ULL);
}

static synaps_dsp_status_t sea_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sea_inst_t* inst = (sea_inst_t*)calloc(1, sizeof(sea_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    sea_reset_state(inst, SEA_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sea_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t sea_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sea_reset_state((sea_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sea_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sea_inst_t* inst = (sea_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void sea_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sea_inst_t* inst = (const sea_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sea_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sea_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sea_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sea_inst_t* inst = (sea_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float sea_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const sea_inst_t* inst = (const sea_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t sea_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                sea_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                sea_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                sea_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sea_inst_t* inst = (sea_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float foam_lp_a = 1.0f - expf(-SEA_TWO_PI * 7800.0f * inv_sr);
    float foam_hp_a = 1.0f - expf(-SEA_TWO_PI * 2100.0f * inv_sr);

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

        /* Stufe 1: Brandungswellen & Tiefsee-Rauschen */
        inst->swell_lfo_phase = wrap01f(inst->swell_lfo_phase + (0.06f + 0.90f * rate_n) * inv_sr);
        inst->tide_lfo_phase = wrap01f(inst->tide_lfo_phase + (0.035f + 0.55f * rate_n) * inv_sr);

        float swell = 0.5f + 0.5f * sinf(inst->swell_lfo_phase * SEA_TWO_PI);
        float swell_env = swell * swell;
        float tide = sinf(inst->tide_lfo_phase * SEA_TWO_PI);

        float sub_hz = clampf(hz * (0.5f + 0.12f * timb_n * tide), 20.0f, 240.0f);
        inst->sub_phase = wrap01f(inst->sub_phase + sub_hz * inv_sr);
        float sub_sig = sinf(inst->sub_phase * SEA_TWO_PI) * (0.14f + 0.22f * timb_n) * (0.4f + 0.6f * swell_env);

        float surf_cut = clampf(hz * (3.0f + 14.0f * timb_n) * (0.45f + 0.85f * swell_env), 90.0f, 4800.0f);
        float surf_a = 1.0f - expf(-SEA_TWO_PI * surf_cut * inv_sr);
        float n_surf = det_bipolar_float(inst, 211ULL);
        inst->surf_lp1 += (n_surf - inst->surf_lp1) * surf_a;
        inst->surf_lp2 += (inst->surf_lp1 - inst->surf_lp2) * surf_a;

        float surf_core = tanhf((inst->surf_lp2 * (1.2f + 1.5f * timb_n) * (0.35f + 0.95f * swell_env) + sub_sig)
                                * (1.0f + 1.2f * timb_n)) * 0.58f;

        /* Stufe 2: Brecher-Impulse & Gischt-Stoesse */
        if (inst->breaker_cooldown > 0u) {
            inst->breaker_cooldown -= 1u;
        }
        float brk_rate = 0.8f + 7.5f * rate_n;
        inst->breaker_accum += brk_rate * inv_sr;
        float u_trig = det_unit_float(inst, 212ULL);
        if (inst->breaker_accum >= (0.85f + 0.30f * u_trig) && inst->breaker_cooldown == 0u) {
            float u_f = det_unit_float(inst, 213ULL);
            float u_s = det_unit_float(inst, 214ULL);
            float u_a = det_unit_float(inst, 215ULL);
            float u_p = det_bipolar_float(inst, 216ULL);

            inst->breaker_accum = 0.0f;
            inst->breaker_f0 = clampf(hz * (1.5f + 5.0f * u_f), 65.0f, 850.0f);
            inst->breaker_f1 = clampf(inst->breaker_f0 * (0.75f + 1.25f * u_s) * (0.80f + 0.50f * timb_n), 90.0f, 1800.0f);
            inst->breaker_env = 0.25f + 0.75f * u_a;
            inst->breaker_pan = u_p * (0.45f + 0.55f * space_n);
            inst->breaker_cooldown = (uint32_t)(sr * (0.04 + 0.20 * (1.0 - 0.65 * rate_n)));
        }

        float b_decay = 8.0f + 16.0f * (1.0f - 0.40f * timb_n);
        inst->breaker_env *= expf(-b_decay * inv_sr);
        if (inst->breaker_env < 1e-6f) inst->breaker_env = 0.0f;

        float sweep = clampf(1.0f - inst->breaker_env, 0.0f, 1.0f);
        float brk_hz = inst->breaker_f0 + (inst->breaker_f1 - inst->breaker_f0) * sweep;
        inst->breaker_phase = wrap01f(inst->breaker_phase + brk_hz * inv_sr);
        float brk_tone = sinf(inst->breaker_phase * SEA_TWO_PI) * inst->breaker_env * (0.16f + 0.30f * timb_n);

        /* Stufe 3: Kuesten-Gischt & Stereo-Raum */
        float n_foam = det_bipolar_float(inst, 217ULL);
        inst->foam_lp += (n_foam - inst->foam_lp) * foam_lp_a;
        inst->foam_hp += (inst->foam_lp - inst->foam_hp) * foam_hp_a;
        float foam_sig = (inst->foam_lp - inst->foam_hp)
                       * (0.04f + 0.16f * timb_n)
                       * (0.25f + 0.75f * swell_env);

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.07f + 0.85f * rate_n) * inv_sr);
        float pan = clampf(inst->breaker_pan + 0.24f * space_n * sinf(inst->space_lfo_phase * SEA_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = surf_core * (0.86f + 0.14f * tide) + brk_tone * w_l + foam_sig * 0.85f;
        float sig_r = surf_core * (0.86f - 0.14f * tide) + brk_tone * w_r + foam_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float _wl = tanhf((mid + side) * gain);
        float _wr = tanhf((mid - side) * gain);
        const float _dc_r = expf(-6.28318530718f * 40.0f * inv_sr);
        float _dl = _wl - inst->dc_x_l + _dc_r * inst->dc_y_l; inst->dc_x_l = _wl; inst->dc_y_l = _dl;
        float _dr = _wr - inst->dc_x_r + _dc_r * inst->dc_y_r; inst->dc_x_r = _wr; inst->dc_y_r = _dr;
        out_l[i] = _dl; out_r[i] = _dr;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sea_create,
    sea_destroy,
    sea_reset,
    sea_set_sample_rate,
    sea_get_io_spec,
    sea_get_param_count,
    sea_get_param_info,
    sea_set_param,
    sea_get_param,
    sea_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
