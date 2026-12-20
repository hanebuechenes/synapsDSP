#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define TDRUM_DEFAULT_SEED 1337ULL
#define TDRUM_TWO_PI 6.28318530717958647692f

typedef enum tdrum_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} tdrum_param_idx_t;

typedef struct tdrum_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Kick- & Sub-Oszillatoren */
    float drum_lfo_phase;
    float p1;
    float p2;
    float p3;
    float fb_state;

    /* Stufe 2: Transienten-Click & Pitch-Sweep-Hits */
    float hit_accum;
    float hit_env;
    float hit_f0;
    float hit_f1;
    float hit_phase;
    float hit_pan;
    uint32_t hit_cooldown;

    /* Stufe 3: Hi-Hat-/Metallic-Rauschen & Stereo-Raum */
    float td_lp;
    float td_hp;
    float space_lfo_phase;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} tdrum_inst_t;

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

static float det_unit_float(const tdrum_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const tdrum_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void tdrum_reset_state(tdrum_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : TDRUM_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->drum_lfo_phase = det_unit_float(inst, 1ULL);
    inst->p1 = det_unit_float(inst, 2ULL);
    inst->p2 = det_unit_float(inst, 3ULL);
    inst->p3 = det_unit_float(inst, 4ULL);
    inst->fb_state = 0.0f;

    inst->hit_accum = 0.75f;
    inst->hit_env = 0.0f;
    inst->hit_f0 = 310.0f;
    inst->hit_f1 = 85.0f;
    inst->hit_phase = det_unit_float(inst, 5ULL);
    inst->hit_pan = 0.0f;
    inst->hit_cooldown = 0u;

    inst->td_lp = 0.0f;
    inst->td_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 6ULL);

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t tdrum_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tdrum_inst_t* inst = (tdrum_inst_t*)calloc(1, sizeof(tdrum_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    tdrum_reset_state(inst, TDRUM_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void tdrum_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t tdrum_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    tdrum_reset_state((tdrum_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tdrum_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tdrum_inst_t* inst = (tdrum_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void tdrum_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const tdrum_inst_t* inst = (const tdrum_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t tdrum_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t tdrum_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tdrum_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tdrum_inst_t* inst = (tdrum_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float tdrum_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const tdrum_inst_t* inst = (const tdrum_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t tdrum_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                tdrum_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                tdrum_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                tdrum_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tdrum_inst_t* inst = (tdrum_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float d_lp_a = 1.0f - expf(-TDRUM_TWO_PI * 10500.0f * inv_sr);
    float d_hp_a = 1.0f - expf(-TDRUM_TWO_PI * 2400.0f * inv_sr);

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

        /* Stufe 1: Kick- & Sub-Oszillatoren */
        inst->drum_lfo_phase = wrap01f(inst->drum_lfo_phase + (0.22f + 2.80f * rate_n) * inv_sr);
        float d_lfo = sinf(inst->drum_lfo_phase * TDRUM_TWO_PI);
        float d_cos = cosf(inst->drum_lfo_phase * TDRUM_TWO_PI);

        float ratio2 = 1.50f + 1.45f * timb_n + 0.08f * d_lfo;
        float ratio3 = 2.667f + 2.35f * timb_n + 0.12f * d_cos;

        float f1 = clampf(hz * (1.0f + 0.04f * d_lfo), 24.0f, 1200.0f);
        float f2 = clampf(f1 * ratio2, 40.0f, 3800.0f);
        float f3 = clampf(f1 * ratio3, 64.0f, 5200.0f);

        float dr_coup = 0.036f * (0.25f + 0.75f * timb_n) * (0.4f + 0.6f * fabsf(d_cos));
        inst->p1 = wrap01f(inst->p1 + f1 * inv_sr + inst->fb_state * dr_coup);
        inst->p2 = wrap01f(inst->p2 + f2 * inv_sr + sinf(inst->p1 * TDRUM_TWO_PI) * dr_coup * 0.80f);
        inst->p3 = wrap01f(inst->p3 + f3 * inv_sr + cosf(inst->p2 * TDRUM_TWO_PI) * dr_coup * 0.60f);

        float k1 = sinf(inst->p1 * TDRUM_TWO_PI) * 0.46f;
        float k2 = sinf(inst->p2 * TDRUM_TWO_PI) * (0.15f + 0.27f * timb_n);
        float k3 = sinf(inst->p3 * TDRUM_TWO_PI) * (0.11f + 0.23f * timb_n);

        inst->fb_state = tanhf((k1 + k2 + k3) * (1.28f + 1.65f * timb_n));
        float td_core = inst->fb_state * 0.56f;

        /* Stufe 2: Transienten-Click & Pitch-Sweep-Hits */
        if (inst->hit_cooldown > 0u) {
            inst->hit_cooldown -= 1u;
        }
        float h_rate = 3.0f + 18.0f * rate_n;
        inst->hit_accum += h_rate * inv_sr;
        float u_trig = det_unit_float(inst, 501ULL);
        if (inst->hit_accum >= (0.85f + 0.30f * u_trig) && inst->hit_cooldown == 0u) {
            float u_f = det_unit_float(inst, 502ULL);
            float u_s = det_unit_float(inst, 503ULL);
            float u_a = det_unit_float(inst, 504ULL);
            float u_p = det_bipolar_float(inst, 505ULL);

            float mult = (u_f < 0.33f) ? 1.0f : ((u_f < 0.66f) ? ratio2 : ratio3);
            inst->hit_accum = 0.0f;
            inst->hit_f0 = clampf(hz * mult * (1.20f + 0.65f * u_s), 95.0f, 4200.0f);
            inst->hit_f1 = clampf(hz * (0.65f + 0.45f * timb_n), 32.0f, 1600.0f);
            inst->hit_env = 0.25f + 0.75f * u_a;
            inst->hit_pan = u_p * (0.45f + 0.55f * space_n);
            inst->hit_cooldown = (uint32_t)(sr * (0.010 + 0.085 * (1.0 - 0.70 * rate_n)));
        }

        float h_decay = 20.0f + 34.0f * (1.0f - 0.35f * timb_n);
        inst->hit_env *= expf(-h_decay * inv_sr);
        if (inst->hit_env < 1e-6f) inst->hit_env = 0.0f;

        float sweep = clampf(1.0f - inst->hit_env, 0.0f, 1.0f);
        float h_hz = inst->hit_f0 + (inst->hit_f1 - inst->hit_f0) * sweep;
        inst->hit_phase = wrap01f(inst->hit_phase + h_hz * inv_sr);
        float hit_tone = sinf(inst->hit_phase * TDRUM_TWO_PI) * inst->hit_env * (0.22f + 0.34f * timb_n);

        /* Stufe 3: Hi-Hat-/Metallic-Rauschen & Stereo-Raum */
        float n_td = det_bipolar_float(inst, 506ULL);
        inst->td_lp += (n_td - inst->td_lp) * d_lp_a;
        inst->td_hp += (inst->td_lp - inst->td_hp) * d_hp_a;
        float td_sig = (inst->td_lp - inst->td_hp)
                     * (0.045f + 0.175f * timb_n)
                     * (0.38f + 0.62f * fabsf(d_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.16f + 1.50f * rate_n) * inv_sr);
        float pan = clampf(inst->hit_pan + 0.22f * space_n * sinf(inst->space_lfo_phase * TDRUM_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = td_core * (0.86f + 0.14f * d_lfo) + hit_tone * w_l + td_sig * 0.85f;
        float sig_r = td_core * (0.86f - 0.14f * d_lfo) + hit_tone * w_r + td_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float pre_l = mid + side;
        float pre_r = mid - side;

        float dc_r = expf(-TDRUM_TWO_PI * 20.0f * inv_sr);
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
    tdrum_create,
    tdrum_destroy,
    tdrum_reset,
    tdrum_set_sample_rate,
    tdrum_get_io_spec,
    tdrum_get_param_count,
    tdrum_get_param_info,
    tdrum_set_param,
    tdrum_get_param,
    tdrum_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
