#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define RAIN_DEFAULT_SEED 1337ULL
#define RAIN_TWO_PI 6.28318530717958647692f

typedef enum rain_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} rain_param_idx_t;

typedef struct rain_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Dichter Regen-Schleier & Schauer-Modulation */
    float shower_lfo_phase;
    float shower_lp1;
    float shower_lp2;

    /* Stufe 2: Stochastische Regentropfen & Aufprall-Sweeps */
    float drop_accum;
    float drop_env;
    float drop_f0;
    float drop_f1;
    float drop_phase;
    float drop_pan;
    uint32_t drop_cooldown;

    /* Stufe 3: Feines Gischt-Prasseln & Stereo-Klangraum */
    float spray_lp;
    float spray_hp;
    float space_lfo_phase;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} rain_inst_t;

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

static float det_unit_float(const rain_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const rain_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void rain_reset_state(rain_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : RAIN_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->shower_lfo_phase = det_unit_float(inst, 1ULL);
    inst->shower_lp1 = 0.0f;
    inst->shower_lp2 = 0.0f;

    inst->drop_accum = 0.75f;
    inst->drop_env = 0.0f;
    inst->drop_f0 = 600.0f;
    inst->drop_f1 = 1200.0f;
    inst->drop_phase = det_unit_float(inst, 2ULL);
    inst->drop_pan = 0.0f;
    inst->drop_cooldown = 0u;

    inst->spray_lp = 0.0f;
    inst->spray_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 3ULL);

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t rain_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rain_inst_t* inst = (rain_inst_t*)calloc(1, sizeof(rain_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    rain_reset_state(inst, RAIN_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void rain_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t rain_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    rain_reset_state((rain_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t rain_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rain_inst_t* inst = (rain_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void rain_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const rain_inst_t* inst = (const rain_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t rain_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t rain_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t rain_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rain_inst_t* inst = (rain_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float rain_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const rain_inst_t* inst = (const rain_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t rain_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                rain_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                rain_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                rain_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    rain_inst_t* inst = (rain_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float spray_lp_a = 1.0f - expf(-RAIN_TWO_PI * 9200.0f * inv_sr);
    float spray_hp_a = 1.0f - expf(-RAIN_TWO_PI * 2600.0f * inv_sr);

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
        float level_norm = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(level_norm, 0.72f) * 1.20f;

        /* Stufe 1: Dichter Regen-Schleier & Schauer-Modulation */
        inst->shower_lfo_phase = wrap01f(inst->shower_lfo_phase + (0.09f + 1.5f * rate_n) * inv_sr);
        float shower_lfo = sinf(inst->shower_lfo_phase * RAIN_TWO_PI);

        float sh_cut = clampf(hz * (8.0f + 22.0f * timb_n) * (1.0f + 0.30f * shower_lfo), 240.0f, 7500.0f);
        float sh_a = 1.0f - expf(-RAIN_TWO_PI * sh_cut * inv_sr);
        float n_shower = det_bipolar_float(inst, 201ULL);
        inst->shower_lp1 += (n_shower - inst->shower_lp1) * sh_a;
        inst->shower_lp2 += (inst->shower_lp1 - inst->shower_lp2) * sh_a;

        float rain_bed = tanhf(inst->shower_lp2 * (1.2f + 1.6f * timb_n) * (0.75f + 0.25f * shower_lfo)) * 0.54f;

        /* Stufe 2: Stochastische Regentropfen & Aufprall-Sweeps */
        if (inst->drop_cooldown > 0u) {
            inst->drop_cooldown -= 1u;
        }
        float drop_rate = 3.0f + 22.0f * rate_n;
        inst->drop_accum += drop_rate * inv_sr;
        float u_trig = det_unit_float(inst, 202ULL);
        if (inst->drop_accum >= (0.85f + 0.30f * u_trig) && inst->drop_cooldown == 0u) {
            float u_f = det_unit_float(inst, 203ULL);
            float u_s = det_unit_float(inst, 204ULL);
            float u_a = det_unit_float(inst, 205ULL);
            float u_p = det_bipolar_float(inst, 206ULL);

            inst->drop_accum = 0.0f;
            float nf0 = clampf(hz * (6.0f + 18.0f * u_f), 280.0f, 2600.0f);
            float nf1 = clampf(nf0 * (1.15f + 1.40f * u_s) * (0.85f + 0.50f * timb_n), 400.0f, 4800.0f);
            inst->drop_f0 = 0.65f * inst->drop_f0 + 0.35f * nf0;
            inst->drop_f1 = 0.65f * inst->drop_f1 + 0.35f * nf1;
            float next_env = 0.20f + 0.80f * u_a;
            inst->drop_env = (inst->drop_env > next_env) ? inst->drop_env : (0.55f * inst->drop_env + 0.45f * next_env);
            inst->drop_pan = 0.65f * inst->drop_pan + 0.35f * (u_p * (0.45f + 0.55f * space_n));
            inst->drop_cooldown = (uint32_t)(sr * (0.012 + 0.08 * (1.0 - 0.72 * rate_n)));
        }

        float d_decay = 24.0f + 38.0f * (1.0f - 0.40f * timb_n);
        inst->drop_env *= expf(-d_decay * inv_sr);
        if (inst->drop_env < 1e-6f) inst->drop_env = 0.0f;

        float sweep = clampf(1.0f - inst->drop_env, 0.0f, 1.0f);
        float drop_hz = inst->drop_f0 + (inst->drop_f1 - inst->drop_f0) * sweep;
        inst->drop_phase = wrap01f(inst->drop_phase + drop_hz * inv_sr);
        float drop_tone = sinf(inst->drop_phase * RAIN_TWO_PI) * inst->drop_env * (0.18f + 0.32f * timb_n);

        /* Stufe 3: Feines Gischt-Prasseln & Stereo-Klangraum */
        float n_spray = det_bipolar_float(inst, 207ULL);
        inst->spray_lp += (n_spray - inst->spray_lp) * spray_lp_a;
        inst->spray_hp += (inst->spray_lp - inst->spray_hp) * spray_hp_a;
        float spray_sig = (inst->spray_lp - inst->spray_hp)
                        * (0.05f + 0.18f * timb_n)
                        * (0.55f + 0.45f * fabsf(shower_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.11f + 1.3f * rate_n) * inv_sr);
        float pan = clampf(inst->drop_pan + 0.18f * space_n * sinf(inst->space_lfo_phase * RAIN_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = rain_bed * (0.86f + 0.14f * shower_lfo) + drop_tone * w_l + spray_sig * 0.85f;
        float sig_r = rain_bed * (0.86f - 0.14f * shower_lfo) + drop_tone * w_r + spray_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float pre_l = mid + side;
        float pre_r = mid - side;

        float dc_r = expf(-RAIN_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;

        out_l[i] = tanhf((dc_l * out_gain) / 0.72f) * 0.72f;
        out_r[i] = tanhf((dc_r_val * out_gain) / 0.72f) * 0.72f;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    rain_create,
    rain_destroy,
    rain_reset,
    rain_set_sample_rate,
    rain_get_io_spec,
    rain_get_param_count,
    rain_get_param_info,
    rain_set_param,
    rain_get_param,
    rain_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
