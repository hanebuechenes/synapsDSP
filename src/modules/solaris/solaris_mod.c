#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SOL_TWO_PI       6.28318530717958647692f
#define SOL_HALF_PI      1.57079632679489661923f
#define SOL_PLANET_COUNT 9u
#define SOL_DEFAULT_SEED 1337ULL
#define SOL_MAX_ECHO_SEC 2.40f

static const float g_base_freq_hz[SOL_PLANET_COUNT] = {
    126.22f, /* 0: Sonne */
    141.27f, /* 1: Merkur */
    221.23f, /* 2: Venus */
    136.10f, /* 3: Erde */
    144.72f, /* 4: Mars */
    183.58f, /* 5: Jupiter */
    147.85f, /* 6: Saturn */
    207.36f, /* 7: Uranus */
    211.44f  /* 8: Neptun */
};

static const float g_orbit_radius[SOL_PLANET_COUNT] = {
    0.15f, 0.28f, 0.40f, 0.52f, 0.65f, 0.82f, 1.00f, 1.18f, 1.35f
};

static const float g_orbit_rate[SOL_PLANET_COUNT] = {
    0.020f, 0.160f, 0.115f, 0.090f, 0.068f, 0.042f, 0.029f, 0.019f, 0.013f
};

static const float g_depth_3d[SOL_PLANET_COUNT] = {
    0.20f, 0.28f, 0.36f, 0.44f, 0.54f, 0.66f, 0.78f, 0.88f, 0.96f
};

typedef enum sol_param_idx {
    PARAM_WARP_SPD    = 0,
    PARAM_DOPPLER     = 1,
    PARAM_FOCUS       = 2,
    PARAM_PROXIM      = 3,
    PARAM_CORONA      = 4,
    PARAM_STORM_JUP   = 5,
    PARAM_RING_SAT    = 6,
    PARAM_GRAVITY_RES = 7,
    PARAM_TRANS       = 8,
    PARAM_WARMTH      = 9,
    PARAM_SPACE_3D    = 10,
    PARAM_STEREO_W    = 11,
    PARAM_LEVEL       = 12,
    PARAM_COUNT
} sol_param_idx_t;

typedef struct sol_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float phases[SOL_PLANET_COUNT];
    float sub_phases[SOL_PLANET_COUNT];
    float orbit_angles[SOL_PLANET_COUNT];
    float smooth_gains[SOL_PLANET_COUNT];
    float smooth_pans[SOL_PLANET_COUNT];
    float res_y1[SOL_PLANET_COUNT];
    float res_y2[SOL_PLANET_COUNT];

    float ship_phase;
    float corona_ph;
    float corona_lp_l;
    float corona_lp_r;
    float corona_hp_l;
    float corona_hp_r;

    float jupiter_storm;
    float storm_env;
    float ring_phase;

    float early_lp_l;
    float early_lp_r;
    float late_lp_l;
    float late_lp_r;
    float air_lp_l;
    float air_lp_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;
    float sm_tap_near_l, sm_tap_near_r, sm_tap_far_l, sm_tap_far_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} sol_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "warp_spd",    "Warp Spd",     "",      "Orbit",    0.0f,   1.0f,  0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  1u, "doppler",     "Doppler",      "",      "Orbit",    0.0f,   1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "focus",       "Focus",        "",      "Orbit",    0.0f,   9.0f,  0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  3u, "proxim",      "Proxim",       "",      "Orbit",    0.0f,   1.0f,  0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "corona",      "Corona",       "",      "Solar",    0.0f,   1.0f,  0.44f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "storm_jup",   "Storm Jup",    "",      "Planets",  0.0f,   1.0f,  0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "ring_sat",    "Ring Sat",     "",      "Planets",  0.0f,   1.0f,  0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "gravity_res", "Gravity Res",  "",      "Planets",  0.0f,   1.0f,  0.54f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "trans",       "Trans",        "st",    "Core",   -24.0f,  24.0f,  0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "warmth",      "Warmth",       "",      "Tone",     0.0f,   1.0f,  0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "space_3d",    "Space 3D",     "",      "Space 3D", 0.0f,   1.0f,  0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "stereo_w",    "Stereo Width", "",      "Space 3D", 0.0f,   1.0f,  0.88f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "level",       "Level",        "",      "Output",   0.0f,   1.0f,  0.68f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, SOL_TWO_PI);
    if (x < 0.0f) x += SOL_TWO_PI;
    return x;
}

static inline float organic_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.35f, 2.8f);
    return tanhf(x * d) / tanhf(d);
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(sol_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(sol_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float step_grav_modal(sol_inst_t* inst,
                                    uint32_t p,
                                    float exc,
                                    float freq_hz,
                                    float inv_sr,
                                    float res_amt) {
    float f = clampf(freq_hz, 36.0f, 3200.0f);
    float w = SOL_TWO_PI * f * inv_sr;
    if (w > 1.25f) w = 1.25f;

    float r = clampf(0.84f + 0.135f * res_amt, 0.75f, 0.992f);
    float a1 = -2.0f * r * cosf(w);
    float a2 = r * r;
    float gain = (1.0f - r) * 0.42f * res_amt;

    float y = gain * exc - a1 * inst->res_y1[p] - a2 * inst->res_y2[p];
    if (!isfinite(y)) {
        inst->res_y1[p] = 0.0f;
        inst->res_y2[p] = 0.0f;
        return 0.0f;
    }
    inst->res_y2[p] = inst->res_y1[p];
    inst->res_y1[p] = y;
    return y;
}

static synaps_dsp_status_t sol_realloc_echo(sol_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)SOL_MAX_ECHO_SEC) + 64u;
    if (len < 8192u) len = 8192u;

    float* el = (float*)calloc((size_t)len, sizeof(float));
    float* er = (float*)calloc((size_t)len, sizeof(float));
    if (!el || !er) {
        free(el);
        free(er);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->echo_l);
    free(inst->echo_r);
    inst->echo_l = el;
    inst->echo_r = er;
    inst->echo_len = len;
    inst->echo_idx = 0u;
    inst->sm_tap_near_l = inst->sm_tap_near_r = inst->sm_tap_far_l = inst->sm_tap_far_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static void sol_reset_state(sol_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : SOL_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t p = 0u; p < SOL_PLANET_COUNT; ++p) {
        inst->phases[p] = wrap_two_pi(rng01(inst) * SOL_TWO_PI);
        inst->sub_phases[p] = wrap_two_pi(rng01(inst) * SOL_TWO_PI);
        inst->orbit_angles[p] = wrap_two_pi((float)p * 0.72f);
        inst->smooth_gains[p] = (p == 0u || p == 3u) ? 0.5f : 0.15f;
        inst->smooth_pans[p] = 0.5f;
        inst->res_y1[p] = 0.0f;
        inst->res_y2[p] = 0.0f;
    }

    inst->ship_phase = 0.25f;
    inst->corona_ph = wrap_two_pi(rng01(inst) * SOL_TWO_PI);
    inst->corona_lp_l = 0.0f;
    inst->corona_lp_r = 0.0f;
    inst->corona_hp_l = 0.0f;
    inst->corona_hp_r = 0.0f;

    inst->jupiter_storm = 0.0f;
    inst->storm_env = 0.0f;
    inst->ring_phase = 0.0f;

    inst->early_lp_l = 0.0f;
    inst->early_lp_r = 0.0f;
    inst->late_lp_l  = 0.0f;
    inst->late_lp_r  = 0.0f;
    inst->air_lp_l   = 0.0f;
    inst->air_lp_r   = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }
}

static synaps_dsp_status_t sol_create(double sample_rate,
                                    uint32_t max_block_size,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    sol_inst_t* inst = (sol_inst_t*)calloc(1, sizeof(sol_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (sol_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    sol_reset_state(inst, SOL_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sol_destroy(synaps_dsp_instance_t* instance) {
    sol_inst_t* inst = (sol_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t sol_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sol_reset_state((sol_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sol_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sol_inst_t* inst = (sol_inst_t*)instance;
    if (sol_realloc_echo(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    sol_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void sol_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sol_inst_t* inst = (const sol_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sol_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sol_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sol_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sol_inst_t* inst = (sol_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float sol_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const sol_inst_t* inst = (const sol_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t sol_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                sol_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                sol_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                sol_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sol_inst_t* inst = (sol_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    uint32_t echo_len = inst->echo_len;
    float max_tap = (float)(echo_len - 16u);
    float smooth_coeff = clampf(SOL_TWO_PI * 24.0f * inv_sr, 0.0008f, 0.16f);
    float dc_r = expf(-SOL_TWO_PI * 18.0f * inv_sr);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if (cv2 > 0.85f && inst->storm_env < 0.25f) {
            inst->ship_phase = wrap_two_pi(inst->ship_phase + 0.65f + rng01(inst) * 0.85f);
            for (uint32_t p = 0u; p < SOL_PLANET_COUNT; ++p) {
                inst->orbit_angles[p] = wrap_two_pi(inst->orbit_angles[p] + 0.22f * (0.5f + rng01(inst)));
            }
            inst->storm_env = 0.75f;
        }

        float warp_norm    = clampf(inst->smooth[PARAM_WARP_SPD]    + cv0 * 0.25f, 0.0f, 1.0f);
        float doppler_norm = clampf(inst->smooth[PARAM_DOPPLER]     + cv1 * 0.20f, 0.0f, 1.0f);
        int   focus_idx    = (int)llroundf(clampf(inst->smooth[PARAM_FOCUS], 0.0f, (float)SOL_PLANET_COUNT));
        float proxim_norm  = clampf(inst->smooth[PARAM_PROXIM]      + cv1 * 0.15f, 0.0f, 1.0f);
        float corona_norm  = clampf(inst->smooth[PARAM_CORONA]      + cv2 * 0.20f, 0.0f, 1.0f);
        float storm_norm   = clampf(inst->smooth[PARAM_STORM_JUP]   + cv2 * 0.20f, 0.0f, 1.0f);
        float ring_norm    = clampf(inst->smooth[PARAM_RING_SAT]    + cv2 * 0.15f, 0.0f, 1.0f);
        float grav_norm    = clampf(inst->smooth[PARAM_GRAVITY_RES] + cv1 * 0.15f, 0.0f, 1.0f);
        float trans_semis  = clampf(inst->smooth[PARAM_TRANS]       + cv0 * 4.0f, -24.0f, 24.0f);
        float pitch_scale  = powf(2.0f, trans_semis / 12.0f);
        float warmth_norm  = clampf(inst->smooth[PARAM_WARMTH], 0.0f, 1.0f);
        float space_norm   = clampf(inst->smooth[PARAM_SPACE_3D]    + cv3 * 0.25f, 0.0f, 1.0f);
        float stereo_norm  = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm   = clampf(inst->smooth[PARAM_LEVEL]       + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float warp_rate = 0.015f + warp_norm * 0.24f;
        inst->ship_phase = wrap_two_pi(inst->ship_phase + SOL_TWO_PI * warp_rate * inv_sr);

        float ship_r = 0.10f + 1.25f * (0.5f + 0.5f * sinf(inst->ship_phase * 0.5f));
        float ship_x = ship_r * cosf(inst->ship_phase);
        float ship_y = ship_r * 0.78f * sinf(inst->ship_phase);

        if (rng01(inst) < (0.012f + storm_norm * 0.045f) * inv_sr) {
            float cand = 0.25f + 0.75f * rng01(inst);
            if (cand > inst->storm_env) inst->storm_env = cand;
        }
        inst->storm_env *= clampf(1.0f - (1.8f - storm_norm * 0.9f) * inv_sr, 0.80f, 0.99995f);
        if (fabsf(inst->storm_env) < 1e-12f) inst->storm_env = 0.0f;

        inst->ring_phase = wrap_two_pi(inst->ring_phase + SOL_TWO_PI * (0.22f + ring_norm * 1.45f) * inv_sr);
        float ring_mod = sinf(inst->ring_phase);

        float target_freqs[SOL_PLANET_COUNT];
        float target_gains[SOL_PLANET_COUNT];
        float target_pans[SOL_PLANET_COUNT];
        float weight_sum = 0.0f;

        float tx = -sinf(inst->ship_phase);
        float ty = 0.78f * cosf(inst->ship_phase);

        for (uint32_t p = 0u; p < SOL_PLANET_COUNT; ++p) {
            inst->orbit_angles[p] = wrap_two_pi(
                inst->orbit_angles[p] + SOL_TWO_PI * g_orbit_rate[p] * (0.15f + warp_norm * 2.5f) * inv_sr
            );

            float px = g_orbit_radius[p] * cosf(inst->orbit_angles[p]);
            float py = g_orbit_radius[p] * sinf(inst->orbit_angles[p]);

            float dx = px - ship_x;
            float dy = py - ship_y;
            float dist = hypotf(dx, dy);
            if (!(dist > 1e-5f)) dist = 1.0f;

            float inv_dist = 1.0f / fmaxf(dist, 0.08f);
            float nx = dx * inv_dist;
            float ny = dy * inv_dist;

            float radial_vel = (nx * tx + ny * ty) * (0.2f + warp_norm * 1.5f);
            float doppler_ratio = clampf(1.0f - radial_vel * 0.035f * doppler_norm, 0.92f, 1.08f);

            target_freqs[p] = clampf(g_base_freq_hz[p] * pitch_scale * doppler_ratio, 36.0f, 1800.0f);

            float cross_dir = tx * ny - ty * nx;
            target_pans[p] = clampf(0.5f + cross_dir * 0.48f * stereo_norm, 0.05f, 0.95f);

            float prox_base = clampf(1.0f / (1.0f + dist * (1.2f + proxim_norm * 2.2f)), 0.0f, 1.0f);
            float prox_curve = (prox_base > 0.0f) ? powf(prox_base, 0.7f + proxim_norm) : 0.0f;
            float focus_weight = 1.0f;
            if (focus_idx >= 1 && focus_idx <= (int)SOL_PLANET_COUNT) {
                focus_weight = ((int)p == (focus_idx - 1)) ? 1.0f : 0.08f;
            }

            float w = prox_curve * focus_weight;
            target_gains[p] = w;
            weight_sum += w;
        }

        float inv_weight = (weight_sum > 0.05f) ? (1.0f / weight_sum) : (1.0f / (float)SOL_PLANET_COUNT);
        float smooth_alpha = clampf(12.0f * inv_sr, 0.002f, 0.25f);

        inst->jupiter_storm = wrap_two_pi(inst->jupiter_storm + SOL_TWO_PI * (3.5f + storm_norm * 19.0f) * inv_sr);
        float storm_wave = sinf(inst->jupiter_storm) * ((0.5f + 0.5f * inst->storm_env) * storm_norm);
        float sat_mod = 1.0f + 0.10f * ring_mod * ring_norm;

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t p = 0u; p < SOL_PLANET_COUNT; ++p) {
            inst->smooth_gains[p] += smooth_alpha * ((target_gains[p] * inv_weight * 1.15f) - inst->smooth_gains[p]);
            inst->smooth_pans[p] += smooth_alpha * (target_pans[p] - inst->smooth_pans[p]);

            float amp = inst->smooth_gains[p] * 0.54f;
            float pan_l = cosf(inst->smooth_pans[p] * SOL_HALF_PI);
            float pan_r = sinf(inst->smooth_pans[p] * SOL_HALF_PI);

            inst->phases[p] = wrap_two_pi(inst->phases[p] + SOL_TWO_PI * target_freqs[p] * inv_sr);
            inst->sub_phases[p] = wrap_two_pi(inst->sub_phases[p] + SOL_TWO_PI * (target_freqs[p] * 0.5f) * inv_sr);

            float phase_val = inst->phases[p];
            if (p == 5u) {
                phase_val += storm_wave * 0.55f;
            }

            float fundamental = sinf(phase_val);
            float sub_harm = sinf(inst->sub_phases[p]) * lerpf(0.18f, 0.44f, warmth_norm);
            float fifth_harm = sinf(wrap_two_pi(phase_val * 1.5f)) * (0.08f + 0.14f * grav_norm) * lerpf(1.2f, 0.55f, warmth_norm);

            float core = fundamental + sub_harm + fifth_harm;
            if (p == 6u) {
                core = organic_sat(core * sat_mod, 1.05f + 0.45f * ring_norm);
            }

            float modal_body = step_grav_modal(inst, p, core * 0.65f, target_freqs[p] * ((p % 2u == 0u) ? 1.0f : 1.5f), inv_sr, grav_norm);
            float dist_atten = lerpf(1.0f, 0.42f, g_depth_3d[p] * space_norm);
            float body = organic_sat((core * 0.78f + modal_body) * dist_atten, lerpf(1.30f, 0.85f, warmth_norm));

            dry_l += body * amp * pan_l;
            dry_r += body * amp * pan_r;
        }

        /* Sonnenwind & Korona-Plasma (weiche magnetische Schwebungen ohne Rausch-Zischen) */
        inst->corona_ph = wrap_two_pi(inst->corona_ph + SOL_TWO_PI * (0.03f + 0.16f * corona_norm + 0.08f * warp_norm) * inv_sr);
        float corona_env = 0.50f + 0.50f * sinf(inst->corona_ph);
        float p_f1 = clampf(g_base_freq_hz[0] * pitch_scale * 0.5f, 28.0f, 320.0f);
        float p_f2 = p_f1 * (1.0f + 0.0035f + 0.006f * corona_norm);
        float p_f3 = p_f1 * 1.498f;
        float plasma_l = 0.52f * sinf(inst->corona_ph * 4.0f)
                       + 0.30f * sinf(inst->corona_ph * 4.0f * (p_f2 / p_f1))
                       + 0.18f * sinf(inst->corona_ph * 4.0f * (p_f3 / p_f1));
        float plasma_r = 0.52f * sinf(inst->corona_ph * 4.0f + 0.38f)
                       + 0.30f * sinf(inst->corona_ph * 4.0f * (p_f2 / p_f1) - 0.24f)
                       + 0.18f * sinf(inst->corona_ph * 4.0f * (p_f3 / p_f1) + 0.17f);
        float c_cut = clampf(lerpf(220.0f, 880.0f, corona_norm) * lerpf(1.25f, 0.55f, warmth_norm), 90.0f, 1400.0f);
        float c_a = clampf(SOL_TWO_PI * c_cut * inv_sr, 0.001f, 0.20f);
        inst->corona_lp_l += c_a * (organic_sat(plasma_l, 1.2f) - inst->corona_lp_l);
        inst->corona_lp_r += c_a * (organic_sat(plasma_r, 1.2f) - inst->corona_lp_r);

        float cor_gain = (0.015f + 0.16f * corona_norm) * corona_env;
        dry_l += inst->corona_lp_l * cor_gain;
        dry_r += inst->corona_lp_r * cor_gain;

        /* 3D-Tiefraum- & Orbital-Echo-Netzwerk */
        float tgt_nl = clampf((float)sr * (0.08f + 0.24f * space_norm), 48.0f, max_tap - 2.0f);
        float tgt_nr = clampf((float)sr * (0.12f + 0.31f * space_norm), 48.0f, max_tap - 2.0f);
        float tgt_fl = clampf((float)sr * (0.38f + 0.78f * space_norm), 96.0f, max_tap - 2.0f);
        float tgt_fr = clampf((float)sr * (0.52f + 0.98f * space_norm), 96.0f, max_tap - 2.0f);
        if (inst->sm_tap_near_l <= 0.0f) { inst->sm_tap_near_l = tgt_nl; inst->sm_tap_near_r = tgt_nr; inst->sm_tap_far_l = tgt_fl; inst->sm_tap_far_r = tgt_fr; }
        float ta = clampf(SOL_TWO_PI * 0.6f * inv_sr, 1e-6f, 0.02f);
        inst->sm_tap_near_l += ta * (tgt_nl - inst->sm_tap_near_l);
        inst->sm_tap_near_r += ta * (tgt_nr - inst->sm_tap_near_r);
        inst->sm_tap_far_l  += ta * (tgt_fl - inst->sm_tap_far_l);
        inst->sm_tap_far_r  += ta * (tgt_fr - inst->sm_tap_far_r);
        float p_nl = (float)echo_len - inst->sm_tap_near_l, p_nr = (float)echo_len - inst->sm_tap_near_r;
        float p_fl = (float)echo_len - inst->sm_tap_far_l,  p_fr = (float)echo_len - inst->sm_tap_far_r;
        uint32_t i0 = (inst->echo_idx + (uint32_t)p_nl) % echo_len, i1 = (i0 + 1u) % echo_len; float e_l = inst->echo_l[i0] + (p_nl - floorf(p_nl)) * (inst->echo_l[i1] - inst->echo_l[i0]);
        i0 = (inst->echo_idx + (uint32_t)p_nr) % echo_len; i1 = (i0 + 1u) % echo_len; float e_r = inst->echo_r[i0] + (p_nr - floorf(p_nr)) * (inst->echo_r[i1] - inst->echo_r[i0]);
        i0 = (inst->echo_idx + (uint32_t)p_fl) % echo_len; i1 = (i0 + 1u) % echo_len; float l_l = inst->echo_l[i0] + (p_fl - floorf(p_fl)) * (inst->echo_l[i1] - inst->echo_l[i0]);
        i0 = (inst->echo_idx + (uint32_t)p_fr) % echo_len; i1 = (i0 + 1u) % echo_len; float l_r = inst->echo_r[i0] + (p_fr - floorf(p_fr)) * (inst->echo_r[i1] - inst->echo_r[i0]);

        float early_cut = clampf(lerpf(1200.0f, 3200.0f, warmth_norm), 650.0f, 4200.0f);
        float late_cut  = clampf(lerpf(550.0f,  1800.0f, warmth_norm), 350.0f, 2600.0f);
        float ea = clampf(SOL_TWO_PI * early_cut * inv_sr, 0.003f, 0.50f);
        float la = clampf(SOL_TWO_PI * late_cut  * inv_sr, 0.002f, 0.35f);

        inst->early_lp_l += ea * (e_l - inst->early_lp_l);
        inst->early_lp_r += ea * (e_r - inst->early_lp_r);
        inst->late_lp_l  += la * (l_l - inst->late_lp_l);
        inst->late_lp_r  += la * (l_r - inst->late_lp_r);

        float echo_fb = clampf(0.12f + 0.24f * space_norm, 0.04f, 0.42f);
        inst->echo_l[inst->echo_idx] = organic_sat(dry_l * 0.42f + inst->late_lp_r * echo_fb, 1.0f);
        inst->echo_r[inst->echo_idx] = organic_sat(dry_r * 0.42f + inst->late_lp_l * echo_fb, 1.0f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float room_l = inst->early_lp_l * 0.55f + inst->late_lp_l * 0.45f;
        float room_r = inst->early_lp_r * 0.55f + inst->late_lp_r * 0.45f;

        float echo_wet = clampf(0.10f + 0.34f * space_norm, 0.04f, 0.46f);
        float dry_mix  = 1.0f - 0.15f * echo_wet;
        float mix_l = dry_l * dry_mix + room_l * echo_wet;
        float mix_r = dry_r * dry_mix + room_r * echo_wet;

        float mid  = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * lerpf(0.20f, 1.25f, stereo_norm);
        mix_l = mid + side;
        mix_r = mid - side;

        float air_cut = clampf(lerpf(8500.0f, 2200.0f, warmth_norm), 1600.0f, 9800.0f);
        float air_a   = clampf(SOL_TWO_PI * air_cut * inv_sr, 0.02f, 0.85f);
        inst->air_lp_l += air_a * (mix_l - inst->air_lp_l);
        inst->air_lp_r += air_a * (mix_r - inst->air_lp_r);

        float dc_l = inst->air_lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->air_lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->air_lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->air_lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.72f) * 1.15f);
        out_l[i] = organic_sat(dc_l * out_gain, 1.10f) * 0.76f;
        out_r[i] = organic_sat(dc_r_val * out_gain, 1.10f) * 0.76f;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_sol_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    sol_create,
    sol_destroy,
    sol_reset,
    sol_set_sample_rate,
    sol_get_io_spec,
    sol_get_param_count,
    sol_get_param_info,
    sol_set_param,
    sol_get_param,
    sol_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_sol_api;
}
