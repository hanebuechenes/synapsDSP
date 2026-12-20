#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WATER_TROPFEN_DEFAULT_SEED 1337ULL
#define WATER_TROPFEN_TWO_PI 6.28318530717958647692f

typedef enum water_tropfen_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} water_tropfen_param_idx_t;

typedef struct water_tropfen_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Haupttropfen & Sweep */
    float drop_accum;
    float drop_env;
    float drop_f0;
    float drop_f1;
    float drop_phase;
    float drop_pan;
    uint32_t drop_cooldown;

    /* Stufe 2: Sekundaere Mikro-Blasen */
    uint32_t micro_delay_samples;
    float micro_env;
    float micro_freq;
    float micro_phase;

    /* Stufe 3: Oberflaechen-Rauschen & Stereo-LFO */
    float surf_lp;
    float surf_hp;
    float space_lfo_phase;
} water_tropfen_inst_t;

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

static float det_unit_float(const water_tropfen_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const water_tropfen_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void water_tropfen_reset_state(water_tropfen_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : WATER_TROPFEN_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->drop_accum = 0.80f;
    inst->drop_env = 0.0f;
    inst->drop_f0 = 360.0f;
    inst->drop_f1 = 1100.0f;
    inst->drop_phase = det_unit_float(inst, 1ULL);
    inst->drop_pan = 0.0f;
    inst->drop_cooldown = 0u;

    inst->micro_delay_samples = 0u;
    inst->micro_env = 0.0f;
    inst->micro_freq = 1400.0f;
    inst->micro_phase = det_unit_float(inst, 2ULL);

    inst->surf_lp = 0.0f;
    inst->surf_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 3ULL);
}

static synaps_dsp_status_t water_tropfen_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_tropfen_inst_t* inst = (water_tropfen_inst_t*)calloc(1, sizeof(water_tropfen_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    water_tropfen_reset_state(inst, WATER_TROPFEN_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void water_tropfen_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t water_tropfen_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    water_tropfen_reset_state((water_tropfen_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_tropfen_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_tropfen_inst_t* inst = (water_tropfen_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void water_tropfen_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const water_tropfen_inst_t* inst = (const water_tropfen_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t water_tropfen_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t water_tropfen_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_tropfen_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_tropfen_inst_t* inst = (water_tropfen_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float water_tropfen_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const water_tropfen_inst_t* inst = (const water_tropfen_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t water_tropfen_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                water_tropfen_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                water_tropfen_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                water_tropfen_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    water_tropfen_inst_t* inst = (water_tropfen_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float surf_lp_a = 1.0f - expf(-WATER_TROPFEN_TWO_PI * 1800.0f * inv_sr);
    float surf_hp_a = 1.0f - expf(-WATER_TROPFEN_TWO_PI * 320.0f * inv_sr);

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
        float gain = inst->smooth[PARAM_LEVEL] * 0.72f;

        /* Stufe 1: Tropfen-Trigger & aufsteigender Blasen-Sweep */
        if (inst->drop_cooldown > 0u) {
            inst->drop_cooldown -= 1u;
        }
        float drop_rate = 1.4f + 14.0f * rate_n;
        inst->drop_accum += drop_rate * inv_sr;
        float u_trig = det_unit_float(inst, 101ULL);
        if (inst->drop_accum >= (0.85f + 0.30f * u_trig) && inst->drop_cooldown == 0u) {
            float u_f = det_unit_float(inst, 102ULL);
            float u_s = det_unit_float(inst, 103ULL);
            float u_a = det_unit_float(inst, 104ULL);
            float u_p = det_bipolar_float(inst, 105ULL);

            inst->drop_accum = 0.0f;
            inst->drop_f0 = clampf(hz * (3.5f + 11.0f * u_f), 160.0f, 1800.0f);
            inst->drop_f1 = clampf(inst->drop_f0 * (1.5f + 1.8f * u_s) * (0.8f + 0.6f * timb_n), 280.0f, 4400.0f);
            inst->drop_env = 0.35f + 0.65f * u_a;
            inst->drop_pan = u_p * (0.35f + 0.65f * space_n);
            inst->drop_cooldown = (uint32_t)(sr * (0.025 + 0.11 * (1.0 - 0.75 * rate_n)));

            if (timb_n > 0.15f && u_a > 0.35f) {
                inst->micro_delay_samples = (uint32_t)(sr * (0.015 + 0.055 * (1.0 - 0.5f * rate_n)));
                inst->micro_freq = clampf(inst->drop_f1 * (1.25f + 0.85f * u_s), 450.0f, 5200.0f);
            }
        }

        float drop_decay = 32.0f + 48.0f * (1.0f - 0.45f * timb_n);
        inst->drop_env *= expf(-drop_decay * inv_sr);
        if (inst->drop_env < 1e-6f) inst->drop_env = 0.0f;

        float sweep_pos = clampf(1.0f - inst->drop_env, 0.0f, 1.0f);
        float drop_hz = inst->drop_f0 + (inst->drop_f1 - inst->drop_f0) * sweep_pos;
        inst->drop_phase = wrap01f(inst->drop_phase + drop_hz * inv_sr);
        float fm_mod = 0.15f * timb_n * inst->drop_env * sinf(inst->drop_phase * WATER_TROPFEN_TWO_PI * 2.0f);
        float drop_sig = tanhf(sinf(inst->drop_phase * WATER_TROPFEN_TWO_PI + fm_mod) * (1.1f + 1.4f * timb_n))
                       * inst->drop_env * 0.85f;

        /* Stufe 2: Sekundaere Mikro-Blasen */
        if (inst->micro_delay_samples > 0u) {
            inst->micro_delay_samples -= 1u;
            if (inst->micro_delay_samples == 0u) {
                inst->micro_env = (0.20f + 0.45f * timb_n) * (0.5f + 0.5f * inst->drop_env + 0.35f);
            }
        }
        float micro_decay = 65.0f + 55.0f * (1.0f - 0.4f * timb_n);
        inst->micro_env *= expf(-micro_decay * inv_sr);
        if (inst->micro_env < 1e-6f) inst->micro_env = 0.0f;

        float micro_hz = clampf(inst->micro_freq * (1.0f + 0.8f * (1.0f - inst->micro_env)), 350.0f, 5600.0f);
        inst->micro_phase = wrap01f(inst->micro_phase + micro_hz * inv_sr);
        float micro_sig = sinf(inst->micro_phase * WATER_TROPFEN_TWO_PI) * inst->micro_env * (0.20f + 0.45f * timb_n);

        /* Stufe 3: Oberflaechen-Rauschen & Stereo-Feld */
        float n_raw = det_bipolar_float(inst, 106ULL);
        inst->surf_lp += (n_raw - inst->surf_lp) * surf_lp_a;
        inst->surf_hp += (inst->surf_lp - inst->surf_hp) * surf_hp_a;
        float surf_sig = (inst->surf_lp - inst->surf_hp) * (0.03f + 0.10f * timb_n);

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.07f + 0.9f * rate_n) * inv_sr);
        float lfo_pan = 0.25f * sinf(inst->space_lfo_phase * WATER_TROPFEN_TWO_PI);
        float pan = clampf(inst->drop_pan + lfo_pan * space_n, -0.85f, 0.85f);

        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float mono_drops = drop_sig + micro_sig;
        float sig_l = mono_drops * w_l + surf_sig * 0.85f;
        float sig_r = mono_drops * w_r + surf_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        out_l[i] = tanhf((mid + side) * gain);
        out_r[i] = tanhf((mid - side) * gain);

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    water_tropfen_create,
    water_tropfen_destroy,
    water_tropfen_reset,
    water_tropfen_set_sample_rate,
    water_tropfen_get_io_spec,
    water_tropfen_get_param_count,
    water_tropfen_get_param_info,
    water_tropfen_set_param,
    water_tropfen_get_param,
    water_tropfen_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
