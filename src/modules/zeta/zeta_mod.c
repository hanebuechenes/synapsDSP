#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define ZETA_DEFAULT_SEED 1337ULL
#define ZETA_TWO_PI 6.28318530717958647692f

typedef enum zeta_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} zeta_param_idx_t;

typedef struct zeta_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Kritische Linie & Nullstellen-Harmonische */
    float crit_lfo_phase;
    float p1;
    float p2;
    float p3;

    /* Stufe 2: Spektrale Spruenge & Kaskaden-Transienten */
    float zero_accum;
    float zero_env;
    float zero_f0;
    float zero_f1;
    float zero_phase;
    float zero_pan;
    float dc_xl, dc_xr, dc_yl, dc_yr;
    uint32_t zero_cooldown;

    /* Stufe 3: Zeta-Spektralrauschen & Stereo-Raum */
    float zeta_lp;
    float zeta_hp;
    float space_lfo_phase;
} zeta_inst_t;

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

static float det_unit_float(const zeta_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const zeta_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void zeta_reset_state(zeta_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : ZETA_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->crit_lfo_phase = det_unit_float(inst, 1ULL);
    inst->p1 = det_unit_float(inst, 2ULL);
    inst->p2 = det_unit_float(inst, 3ULL);
    inst->p3 = det_unit_float(inst, 4ULL);

    inst->zero_accum = 0.75f;
    inst->zero_env = 0.0f;
    inst->zero_f0 = 230.0f;
    inst->zero_f1 = 820.0f;
    inst->zero_phase = det_unit_float(inst, 5ULL);
    inst->zero_pan = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = 0.0f;
    inst->zero_cooldown = 0u;

    inst->zeta_lp = 0.0f;
    inst->zeta_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 6ULL);
}

static synaps_dsp_status_t zeta_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    zeta_inst_t* inst = (zeta_inst_t*)calloc(1, sizeof(zeta_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    zeta_reset_state(inst, ZETA_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void zeta_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t zeta_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    zeta_reset_state((zeta_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t zeta_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    zeta_inst_t* inst = (zeta_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void zeta_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const zeta_inst_t* inst = (const zeta_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t zeta_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t zeta_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t zeta_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    zeta_inst_t* inst = (zeta_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float zeta_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const zeta_inst_t* inst = (const zeta_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t zeta_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                zeta_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                zeta_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                zeta_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    zeta_inst_t* inst = (zeta_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float z_lp_a = 1.0f - expf(-ZETA_TWO_PI * 8500.0f * inv_sr);
    float z_hp_a = 1.0f - expf(-ZETA_TWO_PI * 1550.0f * inv_sr);
    float dc_r = expf(-ZETA_TWO_PI * 20.0f * inv_sr);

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

        /* Stufe 1: Kritische Linie & Nullstellen-Harmonische */
        inst->crit_lfo_phase = wrap01f(inst->crit_lfo_phase + (0.12f + 1.85f * rate_n) * inv_sr);
        float crit_lfo = sinf(inst->crit_lfo_phase * ZETA_TWO_PI);
        float crit_cos = cosf(inst->crit_lfo_phase * ZETA_TWO_PI);

        float r2 = 1.7568f + 0.35f * timb_n * crit_lfo;
        float r3 = 2.4552f + 0.45f * timb_n * crit_cos;

        float f1 = clampf(hz * (1.0f + 0.05f * timb_n * crit_lfo), 24.0f, 1200.0f);
        float f2 = clampf(f1 * r2, 32.0f, 3600.0f);
        float f3 = clampf(f1 * r3, 40.0f, 4200.0f);

        inst->p1 = wrap01f(inst->p1 + f1 * inv_sr);
        float pm = sinf(inst->p2 * ZETA_TWO_PI) * (0.12f + 0.68f * timb_n) * (0.4f + 0.6f * fabsf(crit_cos));
        inst->p2 = wrap01f(inst->p2 + f2 * inv_sr);
        inst->p3 = wrap01f(inst->p3 + f3 * inv_sr);

        float s1 = sinf((inst->p1 + pm * 0.12f) * ZETA_TWO_PI) * 0.44f;
        float s2 = sinf((inst->p2 + pm * 0.16f) * ZETA_TWO_PI) * (0.14f + 0.26f * timb_n);
        float s3 = sinf((inst->p3 + 0.08f * crit_lfo) * ZETA_TWO_PI) * (0.11f + 0.23f * timb_n);

        float zeta_core = tanhf((s1 + s2 + s3) * (1.15f + 1.40f * timb_n)) * 0.56f;

        /* Stufe 2: Spektrale Spruenge & Kaskaden-Transienten */
        if (inst->zero_cooldown > 0u) {
            inst->zero_cooldown -= 1u;
        }
        float z_rate = 1.5f + 14.0f * rate_n;
        inst->zero_accum += z_rate * inv_sr;
        float u_trig = det_unit_float(inst, 281ULL);
        if (inst->zero_accum >= (0.85f + 0.30f * u_trig) && inst->zero_cooldown == 0u) {
            float u_f = det_unit_float(inst, 282ULL);
            float u_s = det_unit_float(inst, 283ULL);
            float u_a = det_unit_float(inst, 284ULL);
            float u_p = det_bipolar_float(inst, 285ULL);

            float mult = (u_f < 0.33f) ? 1.0f : ((u_f < 0.66f) ? r2 : r3);
            inst->zero_accum = 0.0f;
            inst->zero_f0 = clampf(hz * mult * (0.85f + 0.35f * u_s), 70.0f, 3200.0f);
            inst->zero_f1 = clampf(inst->zero_f0 * (0.75f + 0.70f * timb_n), 95.0f, 4800.0f);
            inst->zero_env = 0.24f + 0.76f * u_a;
            inst->zero_pan = u_p * (0.45f + 0.55f * space_n);
            inst->zero_cooldown = (uint32_t)(sr * (0.016 + 0.11 * (1.0 - 0.70 * rate_n)));
        }

        float z_decay = 16.0f + 26.0f * (1.0f - 0.35f * timb_n);
        inst->zero_env *= expf(-z_decay * inv_sr);
        if (inst->zero_env < 1e-6f) inst->zero_env = 0.0f;

        float sweep = clampf(1.0f - inst->zero_env, 0.0f, 1.0f);
        float z_hz = inst->zero_f0 + (inst->zero_f1 - inst->zero_f0) * sweep;
        inst->zero_phase = wrap01f(inst->zero_phase + z_hz * inv_sr);
        float zero_tone = sinf(inst->zero_phase * ZETA_TWO_PI) * inst->zero_env * (0.20f + 0.32f * timb_n);

        /* Stufe 3: Zeta-Spektralrauschen & Stereo-Raum */
        float n_z = det_bipolar_float(inst, 286ULL);
        inst->zeta_lp += (n_z - inst->zeta_lp) * z_lp_a;
        inst->zeta_hp += (inst->zeta_lp - inst->zeta_hp) * z_hp_a;
        float zeta_sig = (inst->zeta_lp - inst->zeta_hp)
                       * (0.045f + 0.16f * timb_n)
                       * (0.45f + 0.55f * fabsf(crit_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.10f + 1.25f * rate_n) * inv_sr);
        float pan = clampf(inst->zero_pan + 0.20f * space_n * sinf(inst->space_lfo_phase * ZETA_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = zeta_core * (0.86f + 0.14f * crit_lfo) + zero_tone * w_l + zeta_sig * 0.85f;
        float sig_r = zeta_core * (0.86f - 0.14f * crit_lfo) + zero_tone * w_r + zeta_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float raw_l = tanhf((mid + side) * gain);
        float raw_r = tanhf((mid - side) * gain);
        float dcl = raw_l - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = raw_l; inst->dc_yl = dcl;
        float dcr = raw_r - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = raw_r; inst->dc_yr = dcr;
        out_l[i] = dcl;
        out_r[i] = dcr;

        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    zeta_create,
    zeta_destroy,
    zeta_reset,
    zeta_set_sample_rate,
    zeta_get_io_spec,
    zeta_get_param_count,
    zeta_get_param_info,
    zeta_set_param,
    zeta_get_param,
    zeta_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
