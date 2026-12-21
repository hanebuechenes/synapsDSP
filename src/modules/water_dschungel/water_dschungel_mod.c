#include "synaps_dsp.h"

#include "synaps_adda.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define JUNGLE_DEFAULT_SEED 1337ULL
#define JUNGLE_TWO_PI 6.28318530717958647692f

typedef enum jungle_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} jungle_param_idx_t;

typedef struct jungle_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Strömung & Blasen-Eigenmoden */
    float flow_lfo_phase;
    float p1;
    float p2;
    float p3;
    float fb_state;

    /* Stufe 2: Tropfen-/Blasen-Impulse & Sweeps */
    float drop_accum;
    float drop_env;
    float drop_f0;
    float drop_f1;
    float drop_phase;
    float drop_pan;
    uint32_t drop_cooldown;

    /* Stufe 3: Sprüh-/Blätter-Rauschen & Stereo-Raum */
    float jg_lp;
    float jg_hp;
    float space_lfo_phase;
    synaps_adda_state_t adda_l;
    synaps_adda_state_t adda_r;
} jungle_inst_t;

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

static float det_unit_float(const jungle_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const jungle_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void jungle_reset_state(jungle_inst_t* inst, uint64_t seed) {
    double sr = (inst && inst->sr > 1.0) ? inst->sr : 48000.0;
    synaps_adda_reset(&inst->adda_l, sr);
    synaps_adda_reset(&inst->adda_r, sr);
    inst->seed = (seed != 0ULL) ? seed : JUNGLE_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->flow_lfo_phase = det_unit_float(inst, 1ULL);
    inst->p1 = det_unit_float(inst, 2ULL);
    inst->p2 = det_unit_float(inst, 3ULL);
    inst->p3 = det_unit_float(inst, 4ULL);
    inst->fb_state = 0.0f;

    inst->drop_accum = 0.75f;
    inst->drop_env = 0.0f;
    inst->drop_f0 = 260.0f;
    inst->drop_f1 = 1180.0f;
    inst->drop_phase = det_unit_float(inst, 5ULL);
    inst->drop_pan = 0.0f;
    inst->drop_cooldown = 0u;

    inst->jg_lp = 0.0f;
    inst->jg_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 6ULL);
}

static synaps_dsp_status_t jungle_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jungle_inst_t* inst = (jungle_inst_t*)calloc(1, sizeof(jungle_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    jungle_reset_state(inst, JUNGLE_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void jungle_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t jungle_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    jungle_reset_state((jungle_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jungle_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jungle_inst_t* inst = (jungle_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void jungle_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const jungle_inst_t* inst = (const jungle_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t jungle_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t jungle_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jungle_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jungle_inst_t* inst = (jungle_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float jungle_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const jungle_inst_t* inst = (const jungle_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t jungle_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                jungle_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                jungle_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                jungle_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jungle_inst_t* inst = (jungle_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float j_lp_a = 1.0f - expf(-JUNGLE_TWO_PI * 9200.0f * inv_sr);
    float j_hp_a = 1.0f - expf(-JUNGLE_TWO_PI * 1800.0f * inv_sr);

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

        /* Stufe 1: Strömung & Blasen-Eigenmoden */
        inst->flow_lfo_phase = wrap01f(inst->flow_lfo_phase + (0.14f + 2.10f * rate_n) * inv_sr);
        float f_lfo = sinf(inst->flow_lfo_phase * JUNGLE_TWO_PI);
        float f_cos = cosf(inst->flow_lfo_phase * JUNGLE_TWO_PI);

        float ratio2 = 1.732f + 1.15f * timb_n + 0.12f * f_lfo;
        float ratio3 = 2.828f + 1.85f * timb_n + 0.16f * f_cos;

        float f1 = clampf(hz * (1.0f + 0.04f * f_lfo), 24.0f, 1200.0f);
        float f2 = clampf(f1 * ratio2, 40.0f, 3800.0f);
        float f3 = clampf(f1 * ratio3, 60.0f, 4800.0f);

        float flow_coup = 0.032f * (0.25f + 0.75f * timb_n) * (0.4f + 0.6f * fabsf(f_lfo));
        inst->p1 = wrap01f(inst->p1 + f1 * inv_sr + inst->fb_state * flow_coup);
        inst->p2 = wrap01f(inst->p2 + f2 * inv_sr + sinf(inst->p1 * JUNGLE_TWO_PI) * flow_coup * 0.8f);
        inst->p3 = wrap01f(inst->p3 + f3 * inv_sr + cosf(inst->p2 * JUNGLE_TWO_PI) * flow_coup * 0.6f);

        float w1 = sinf(inst->p1 * JUNGLE_TWO_PI) * 0.42f;
        float w2 = sinf(inst->p2 * JUNGLE_TWO_PI) * (0.15f + 0.28f * timb_n);
        float w3 = sinf(inst->p3 * JUNGLE_TWO_PI) * (0.12f + 0.24f * timb_n);

        inst->fb_state = tanhf((w1 + w2 + w3) * (1.15f + 1.38f * timb_n));
        float jg_core = inst->fb_state * 0.56f;

        /* Stufe 2: Tropfen-/Blasen-Impulse & Sweeps */
        if (inst->drop_cooldown > 0u) {
            inst->drop_cooldown -= 1u;
        }
        float d_rate = 1.8f + 16.0f * rate_n;
        inst->drop_accum += d_rate * inv_sr;
        float u_trig = det_unit_float(inst, 391ULL);
        if (inst->drop_accum >= (0.85f + 0.30f * u_trig) && inst->drop_cooldown == 0u) {
            float u_f = det_unit_float(inst, 392ULL);
            float u_s = det_unit_float(inst, 393ULL);
            float u_a = det_unit_float(inst, 394ULL);
            float u_p = det_bipolar_float(inst, 395ULL);

            float mult = (u_f < 0.33f) ? 1.5f : ((u_f < 0.66f) ? ratio2 : ratio3);
            inst->drop_accum = 0.0f;
            inst->drop_f0 = clampf(hz * mult * (0.85f + 0.40f * u_s), 90.0f, 3600.0f);
            inst->drop_f1 = clampf(inst->drop_f0 * (1.15f + 0.90f * timb_n), 120.0f, 5200.0f);
            inst->drop_env = 0.24f + 0.76f * u_a;
            inst->drop_pan = u_p * (0.45f + 0.55f * space_n);
            inst->drop_cooldown = (uint32_t)(sr * (0.014 + 0.105 * (1.0 - 0.70 * rate_n)));
        }

        float d_decay = 15.0f + 26.0f * (1.0f - 0.35f * timb_n);
        inst->drop_env *= expf(-d_decay * inv_sr);
        if (inst->drop_env < 1e-6f) inst->drop_env = 0.0f;

        float sweep = clampf(1.0f - inst->drop_env, 0.0f, 1.0f);
        float d_hz = inst->drop_f0 + (inst->drop_f1 - inst->drop_f0) * sweep;
        inst->drop_phase = wrap01f(inst->drop_phase + d_hz * inv_sr);
        float drop_tone = sinf(inst->drop_phase * JUNGLE_TWO_PI) * inst->drop_env * (0.20f + 0.32f * timb_n);

        /* Stufe 3: Sprüh-/Blätter-Rauschen & Stereo-Raum */
        float n_jg = det_bipolar_float(inst, 396ULL);
        inst->jg_lp += (n_jg - inst->jg_lp) * j_lp_a;
        inst->jg_hp += (inst->jg_lp - inst->jg_hp) * j_hp_a;
        float jg_sig = (inst->jg_lp - inst->jg_hp)
                     * (0.045f + 0.165f * timb_n)
                     * (0.38f + 0.62f * fabsf(f_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.12f + 1.35f * rate_n) * inv_sr);
        float pan = clampf(inst->drop_pan + 0.22f * space_n * sinf(inst->space_lfo_phase * JUNGLE_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = jg_core * (0.86f + 0.14f * f_lfo) + drop_tone * w_l + jg_sig * 0.85f;
        float sig_r = jg_core * (0.86f - 0.14f * f_lfo) + drop_tone * w_r + jg_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        out_l[i] = tanhf((mid + side) * gain);
        out_r[i] = tanhf((mid - side) * gain);

        inst->sample_counter += 1ULL;
    }

        {
        jungle_inst_t* inst = (jungle_inst_t*)instance;
        synaps_adda_cfg_t cfg = { 1.0f, 20.0f, 0.0f, 1.0f };
        double sr = (ctx->sample_rate > 1.0) ? ctx->sample_rate : ((inst->sr > 1.0) ? inst->sr : 48000.0);
        if (inst->adda_l.sr <= 1.0) synaps_adda_reset(&inst->adda_l, sr);
        if (inst->adda_r.sr <= 1.0) synaps_adda_reset(&inst->adda_r, sr);
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            out_l[i] = synaps_adda_process_sample(&inst->adda_l, &cfg, out_l[i], 1.0f);
            out_r[i] = synaps_adda_process_sample(&inst->adda_r, &cfg, out_r[i], 1.0f);
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    jungle_create,
    jungle_destroy,
    jungle_reset,
    jungle_set_sample_rate,
    jungle_get_io_spec,
    jungle_get_param_count,
    jungle_get_param_info,
    jungle_set_param,
    jungle_get_param,
    jungle_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
