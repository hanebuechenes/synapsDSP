#include "synaps_dsp.h"

static const synaps_dsp_param_info_t g_params[] __attribute__((unused)) = {
    { 0u, "pitch_hz", "Pitch Hz", "Hz", "Osc", 32.0f, 4000.0f, 220.0f, 1.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 1u, "cutoff_hz", "Cutoff Hz", "Hz", "Filter", 80.0f, 12000.0f, 1800.0f, 10.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 2u, "reso", "Resonance", "", "Filter", 0.0f, 0.9f, 0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "mod", "Mod Depth", "", "Mod", 0.0f, 1.0f, 0.4f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "decay_ms", "Decay ms", "ms", "Env", 15.0f, 2500.0f, 320.0f, 5.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level", "Level", "", "Output", 0.0f, 1.0f, 0.8f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};


#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PLN_TWO_PI (6.28318530717958647692f)
#define PLN_HALF_PI (1.57079632679489661923f)
#define PLN_NUM_ORBITS 5u
#define PLN_MAX_DELAY_SEC 2.8f

typedef enum pln_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} pln_param_idx_t;

typedef struct pln_orbit {
    uint32_t idx;
    float ratio;
    float detune;
    float phase_main;
    float phase_sub;
    float phase_mod;
    float tide_env;
    float pan_pos;
    float pan_l;
    float pan_r;
    float lp_state;
} pln_orbit_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    pln_orbit_t orbits[PLN_NUM_ORBITS];
    double tide_accum_sec;
    uint32_t tide_counter;
    float ecliptic_lfo_phase;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float dly_lp_l;
    float dly_lp_r;
    float hp_l;
    float hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_pln_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core", 45.0f, 440.0f, 136.10f, 0.1f, 1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "mod",   0.0f,  1.0f,   0.24f,   0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "dsp",   0.0f,  1.0f,   0.44f,   0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "fx",    0.0f,  1.0f,   0.62f,   0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",   0.0f,  1.0f,   0.75f,   0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, PLN_TWO_PI);
    if (ph < 0.0f) ph += PLN_TWO_PI;
    return ph;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ax = fabsf(x);
    float knee = lim * 0.65f;
    if (ax <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span * 1.15f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng_unit(synaps_dsp_instance_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(synaps_dsp_instance_t* inst) {
    return rng_unit(inst) * 2.0f - 1.0f;
}

static void excite_planet_orbit(synaps_dsp_instance_t* inst,
                                uint32_t o_idx,
                                float strength) {
    static const float ratios[6] = { 0.5f, 1.0f, 1.25f, 1.5f, 2.0f, 3.0f };
    pln_orbit_t* o = &inst->orbits[o_idx % PLN_NUM_ORBITS];
    uint32_t idx = (inst->tide_counter + o_idx) % 6u;
    float s = clampf(strength, 0.15f, 1.2f);

    o->ratio = ratios[idx];
    o->detune = 1.0f + rng_signed(inst) * 0.006f;
    o->tide_env = clampf(o->tide_env + (0.30f + 0.55f * rng_unit(inst)) * s, 0.15f, 1.0f);

    float slot = (PLN_NUM_ORBITS > 1u)
        ? ((float)o_idx / (float)(PLN_NUM_ORBITS - 1u))
        : 0.5f;
    o->pan_pos = clampf((slot * 2.0f - 1.0f) * 0.88f + rng_signed(inst) * 0.10f, -0.94f, 0.94f);
}

static synaps_dsp_status_t pln_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->tide_accum_sec = 0.0;
    inst->tide_counter = 0u;
    inst->ecliptic_lfo_phase = wrap_two_pi(rng_unit(inst) * PLN_TWO_PI);
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) {
        memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    }
    if (inst->dly_r && inst->dly_cap > 0u) {
        memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t i = 0u; i < PLN_NUM_ORBITS; ++i) {
        pln_orbit_t* o = &inst->orbits[i];
        memset(o, 0, sizeof(*o));
        o->idx = i;
        o->ratio = 0.5f + 0.5f * (float)i;
        o->detune = 1.0f;
        o->phase_main = wrap_two_pi(rng_unit(inst) * PLN_TWO_PI);
        o->phase_sub = wrap_two_pi(rng_unit(inst) * PLN_TWO_PI);
        o->phase_mod = wrap_two_pi(rng_unit(inst) * PLN_TWO_PI);
        o->pan_l = 0.70710678f;
        o->pan_r = 0.70710678f;
        excite_planet_orbit(inst, i, (i < 2u) ? 0.85f : 0.45f);
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t pln_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)PLN_MAX_DELAY_SEC) + 16u;
    if (cap < 256u) cap = 256u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l);
        free(inst->dly_r);
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_pln_params[i].default_val;
    }
    pln_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void pln_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t pln_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return pln_reset_internal(instance, seed);
}

static synaps_dsp_status_t pln_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)PLN_MAX_DELAY_SEC) + 16u;
    if (cap < 256u) cap = 256u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl);
        free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->dly_l);
    free(instance->dly_r);
    instance->dly_l = nl;
    instance->dly_r = nr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return pln_reset_internal(instance, instance->seed);
}

static void pln_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t pln_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t pln_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_pln_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t pln_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_pln_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float pln_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t pln_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                pln_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                pln_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                pln_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : instance->sample_rate;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    uint32_t cap = instance->dly_cap;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    float smooth_coeff = clampf(PLN_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float hp_alpha = clampf(PLN_TWO_PI * 28.0f * inv_sr, 0.0003f, 0.03f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 45.0f, 440.0f);
        float rate_n = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timb_n = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space_n = clampf(instance->smooth[PARAM_SPACE] + 0.35f * m3, 0.0f, 1.0f);
        float level_n = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float tide_hz = 0.16f + 1.6f * rate_n;
        instance->tide_accum_sec += (double)inv_sr;
        double period = 1.0 / (double)tide_hz;
        while (instance->tide_accum_sec >= period) {
            instance->tide_accum_sec -= period;
            instance->tide_counter += 1u;
            uint32_t o_idx = (uint32_t)floorf(rng_unit(instance) * (float)PLN_NUM_ORBITS) % PLN_NUM_ORBITS;
            excite_planet_orbit(instance, o_idx, 0.40f + 0.55f * rng_unit(instance));
        }

        instance->ecliptic_lfo_phase = wrap_two_pi(instance->ecliptic_lfo_phase + PLN_TWO_PI * (0.02f + 0.20f * rate_n) * inv_sr);
        float ecl_lfo = sinf(instance->ecliptic_lfo_phase);

        float sum_l = 0.0f;
        float sum_r = 0.0f;
        for (uint32_t o_idx = 0u; o_idx < PLN_NUM_ORBITS; ++o_idx) {
            pln_orbit_t* o = &instance->orbits[o_idx];

            o->tide_env *= expf(-(0.32f + 0.52f * (1.0f - 0.35f * space_n)) * inv_sr);
            if (o->tide_env < 1e-6f) o->tide_env = 0.0f;

            o->phase_mod = wrap_two_pi(o->phase_mod + PLN_TWO_PI * (0.03f + 0.18f * rate_n + 0.02f * (float)o_idx) * inv_sr);
            float orbit_drift = sinf(o->phase_mod);

            float f_main = clampf(base_hz * o->ratio * o->detune * (1.0f + 0.005f * orbit_drift), 22.0f, 2400.0f);
            float f_sub = clampf(f_main * 0.5f, 18.0f, 1200.0f);

            o->phase_main = wrap_two_pi(o->phase_main + PLN_TWO_PI * f_main * inv_sr);
            o->phase_sub = wrap_two_pi(o->phase_sub + PLN_TWO_PI * f_sub * inv_sr);

            float s_sub = sinf(o->phase_sub);
            float s_main = sinf(o->phase_main + (0.20f + 0.85f * timb_n) * s_sub);
            float raw = (s_sub * 0.48f + s_main * (0.42f + 0.25f * timb_n)) * (0.35f + 0.65f * o->tide_env);

            float cut_hz = clampf(220.0f + 2400.0f * timb_n * (0.35f + 0.65f * o->tide_env), 110.0f, 5600.0f);
            float lp_a = clampf(PLN_TWO_PI * cut_hz * inv_sr, 0.003f, 0.60f);
            o->lp_state += lp_a * (raw - o->lp_state);

            float p_pos = clampf(o->pan_pos + 0.08f * ecl_lfo, -0.94f, 0.94f);
            float tl = cosf((p_pos * 0.5f + 0.5f) * PLN_HALF_PI);
            float tr = sinf((p_pos * 0.5f + 0.5f) * PLN_HALF_PI);
            o->pan_l += 0.003f * (tl - o->pan_l);
            o->pan_r += 0.003f * (tr - o->pan_r);

            float sig = o->lp_state * 0.36f;
            sum_l += sig * o->pan_l;
            sum_r += sig * o->pan_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.25f + 0.82f * space_n + 0.06f * ecl_lfo), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.36f + 1.02f * space_n - 0.06f * ecl_lfo), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l ? instance->dly_l[(instance->dly_idx + cap - d_l) % cap] : 0.0f;
        float tap_r = instance->dly_r ? instance->dly_r[(instance->dly_idx + cap - d_r) % cap] : 0.0f;

        instance->dly_lp_l += 0.015f * (tap_l - instance->dly_lp_l);
        instance->dly_lp_r += 0.015f * (tap_r - instance->dly_lp_r);

        float fb = clampf(0.28f + 0.36f * space_n, 0.0f, 0.62f);
        if (instance->dly_l && cap > 0u) {
            instance->dly_l[instance->dly_idx] = soft_clip(sum_l + instance->dly_lp_r * fb, 1.2f);
        }
        if (instance->dly_r && cap > 0u) {
            instance->dly_r[instance->dly_idx] = soft_clip(sum_r + instance->dly_lp_l * fb, 1.2f);
        }
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.14f + 0.48f * space_n, 0.0f, 0.60f);
        float mix_l = sum_l * (1.0f - 0.15f * wet) + instance->dly_lp_l * wet;
        float mix_r = sum_r * (1.0f - 0.15f * wet) + instance->dly_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-PLN_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level_n <= 0.01f) ? 0.0f : (powf(level_n, 0.72f) * 1.20f);
        out_l[i] = soft_clip(dc_l * gain_out, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain_out, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_pln_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    pln_create,
    pln_destroy,
    pln_reset,
    pln_set_sample_rate,
    pln_get_io_spec,
    pln_get_param_count,
    pln_get_param_info,
    pln_set_param,
    pln_get_param,
    pln_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_pln_api;
}
