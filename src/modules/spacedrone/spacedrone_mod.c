#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define SDRONE_DEFAULT_SEED 1337ULL
#define SDRONE_TWO_PI 6.28318530717958647692f

typedef enum sdrone_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} sdrone_param_idx_t;

typedef struct sdrone_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Stufe 1: Drone-Oszillatoren & Schwebungs-Kopplung */
    float drone_lfo_phase;
    float p1;
    float p2;
    float p3;
    float fb_state;

    /* Stufe 2: Oberton-/Puls-Impulse & Sweeps */
    float pulse_accum;
    float pulse_env;
    float pulse_f0;
    float pulse_f1;
    float pulse_phase;
    float pulse_pan;
    uint32_t pulse_cooldown;

    /* Stufe 3: Kosmisches Rauschen & Stereo-Raum */
    float sd_lp;
    float sd_hp;
    float space_lfo_phase;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} sdrone_inst_t;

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

static float det_unit_float(const sdrone_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float det_bipolar_float(const sdrone_inst_t* inst, uint64_t stream_tag) {
    return det_unit_float(inst, stream_tag) * 2.0f - 1.0f;
}

static void sdrone_reset_state(sdrone_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : SDRONE_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->drone_lfo_phase = det_unit_float(inst, 1ULL);
    inst->p1 = det_unit_float(inst, 2ULL);
    inst->p2 = det_unit_float(inst, 3ULL);
    inst->p3 = det_unit_float(inst, 4ULL);
    inst->fb_state = 0.0f;

    inst->pulse_accum = 0.75f;
    inst->pulse_env = 0.0f;
    inst->pulse_f0 = 165.0f;
    inst->pulse_f1 = 540.0f;
    inst->pulse_phase = det_unit_float(inst, 5ULL);
    inst->pulse_pan = 0.0f;
    inst->pulse_cooldown = 0u;

    inst->sd_lp = 0.0f;
    inst->sd_hp = 0.0f;
    inst->space_lfo_phase = det_unit_float(inst, 6ULL);

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t sdrone_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdrone_inst_t* inst = (sdrone_inst_t*)calloc(1, sizeof(sdrone_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    sdrone_reset_state(inst, SDRONE_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sdrone_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t sdrone_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sdrone_reset_state((sdrone_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sdrone_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdrone_inst_t* inst = (sdrone_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void sdrone_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sdrone_inst_t* inst = (const sdrone_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sdrone_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sdrone_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sdrone_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdrone_inst_t* inst = (sdrone_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float sdrone_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const sdrone_inst_t* inst = (const sdrone_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t sdrone_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdrone_inst_t* inst = (sdrone_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    float d_lp_a = 1.0f - expf(-SDRONE_TWO_PI * 6400.0f * inv_sr);
    float d_hp_a = 1.0f - expf(-SDRONE_TWO_PI * 720.0f * inv_sr);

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

        /* Stufe 1: Drone-Oszillatoren & Schwebungs-Kopplung */
        inst->drone_lfo_phase = wrap01f(inst->drone_lfo_phase + (0.06f + 0.95f * rate_n) * inv_sr);
        float d_lfo = sinf(inst->drone_lfo_phase * SDRONE_TWO_PI);
        float d_cos = cosf(inst->drone_lfo_phase * SDRONE_TWO_PI);

        float ratio2 = 1.498f + 0.52f * timb_n + 0.04f * d_lfo;
        float ratio3 = 2.002f + 1.05f * timb_n + 0.06f * d_cos;

        float f1 = clampf(hz * (1.0f + 0.02f * d_lfo), 24.0f, 1200.0f);
        float f2 = clampf(f1 * ratio2, 36.0f, 2600.0f);
        float f3 = clampf(f1 * ratio3, 48.0f, 3600.0f);

        float dr_coup = 0.024f * (0.22f + 0.78f * timb_n) * (0.4f + 0.6f * fabsf(d_lfo));
        inst->p1 = wrap01f(inst->p1 + f1 * inv_sr + inst->fb_state * dr_coup);
        inst->p2 = wrap01f(inst->p2 + f2 * inv_sr + sinf(inst->p1 * SDRONE_TWO_PI) * dr_coup * 0.70f);
        inst->p3 = wrap01f(inst->p3 + f3 * inv_sr + cosf(inst->p2 * SDRONE_TWO_PI) * dr_coup * 0.50f);

        float o1 = sinf(inst->p1 * SDRONE_TWO_PI) * 0.45f;
        float o2 = sinf(inst->p2 * SDRONE_TWO_PI) * (0.14f + 0.24f * timb_n);
        float o3 = sinf(inst->p3 * SDRONE_TWO_PI) * (0.10f + 0.20f * timb_n);

        inst->fb_state = tanhf((o1 + o2 + o3) * (1.08f + 1.20f * timb_n));
        float sd_core = inst->fb_state * 0.56f;

        /* Stufe 2: Oberton-/Puls-Impulse & Sweeps */
        if (inst->pulse_cooldown > 0u) {
            inst->pulse_cooldown -= 1u;
        }
        float p_rate = 0.9f + 8.5f * rate_n;
        inst->pulse_accum += p_rate * inv_sr;
        float u_trig = det_unit_float(inst, 481ULL);
        if (inst->pulse_accum >= (0.85f + 0.30f * u_trig) && inst->pulse_cooldown == 0u) {
            float u_f = det_unit_float(inst, 482ULL);
            float u_s = det_unit_float(inst, 483ULL);
            float u_a = det_unit_float(inst, 484ULL);
            float u_p = det_bipolar_float(inst, 485ULL);

            float mult = (u_f < 0.33f) ? 1.0f : ((u_f < 0.66f) ? ratio2 : ratio3);
            inst->pulse_accum = 0.0f;
            inst->pulse_f0 = clampf(hz * mult * (0.88f + 0.28f * u_s), 65.0f, 2400.0f);
            inst->pulse_f1 = clampf(inst->pulse_f0 * (0.85f + 0.55f * timb_n), 80.0f, 3400.0f);
            inst->pulse_env = 0.20f + 0.80f * u_a;
            inst->pulse_pan = u_p * (0.45f + 0.55f * space_n);
            inst->pulse_cooldown = (uint32_t)(sr * (0.020 + 0.140 * (1.0 - 0.70 * rate_n)));
        }

        float p_decay = 8.5f + 14.0f * (1.0f - 0.35f * timb_n);
        inst->pulse_env *= expf(-p_decay * inv_sr);
        if (inst->pulse_env < 1e-6f) inst->pulse_env = 0.0f;

        float sweep = clampf(1.0f - inst->pulse_env, 0.0f, 1.0f);
        float p_hz = inst->pulse_f0 + (inst->pulse_f1 - inst->pulse_f0) * sweep;
        inst->pulse_phase = wrap01f(inst->pulse_phase + p_hz * inv_sr);
        float pulse_tone = sinf(inst->pulse_phase * SDRONE_TWO_PI) * inst->pulse_env * (0.18f + 0.28f * timb_n);

        /* Stufe 3: Kosmisches Rauschen & Stereo-Raum */
        float n_sd = det_bipolar_float(inst, 486ULL);
        inst->sd_lp += (n_sd - inst->sd_lp) * d_lp_a;
        inst->sd_hp += (inst->sd_lp - inst->sd_hp) * d_hp_a;
        float sd_sig = (inst->sd_lp - inst->sd_hp)
                     * (0.038f + 0.140f * timb_n)
                     * (0.38f + 0.62f * fabsf(d_lfo));

        inst->space_lfo_phase = wrap01f(inst->space_lfo_phase + (0.07f + 0.90f * rate_n) * inv_sr);
        float pan = clampf(inst->pulse_pan + 0.18f * space_n * sinf(inst->space_lfo_phase * SDRONE_TWO_PI), -0.90f, 0.90f);
        float w_l = 0.70710678f * (1.0f - pan);
        float w_r = 0.70710678f * (1.0f + pan);

        float sig_l = sd_core * (0.86f + 0.14f * d_lfo) + pulse_tone * w_l + sd_sig * 0.85f;
        float sig_r = sd_core * (0.86f - 0.14f * d_lfo) + pulse_tone * w_r + sd_sig * 1.15f;

        float mid = 0.5f * (sig_l + sig_r);
        float side = 0.5f * (sig_l - sig_r) * (0.45f + 1.15f * space_n);

        float pre_l = mid + side;
        float pre_r = mid - side;

        float dc_r = expf(-SDRONE_TWO_PI * 20.0f * inv_sr);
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
    sdrone_create,
    sdrone_destroy,
    sdrone_reset,
    sdrone_set_sample_rate,
    sdrone_get_io_spec,
    sdrone_get_param_count,
    sdrone_get_param_info,
    sdrone_set_param,
    sdrone_get_param,
    sdrone_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
