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

#define CHL_TWO_PI (6.28318530717958647692f)
#define CHL_MAX_DELAY_SEC 3.0f

typedef enum chl_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} chl_param_idx_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float cx;
    float cy;
    float cz;
    float osc_phase;
    float drift_phase;
    float burst_env;
    float velvet_accum;
    float velvet_val;
    float noise_lp;

    float lp_l;
    float lp_r;
    float res_l;
    float res_r;
    float hp_l;
    float hp_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;

    float* echo_l;
    float* echo_r;
    uint32_t echo_cap;
    uint32_t echo_idx;
    float echo_lp_l;
    float echo_lp_r;
    float deep_lp_l;
    float deep_lp_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_chl_params[PARAM_COUNT] = {
    { 0u, "base_hz", "Base Hz", "Hz", "core",   36.0f, 240.0f, 65.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",    "Rate",    "",   "motion", 0.0f,  1.0f,   0.40f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",  "Timbre",  "",   "timbre", 0.0f,  1.0f,   0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",   "Space",   "",   "space",  0.0f,  1.0f,   0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "out",    0.0f,  1.0f,   0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, CHL_TWO_PI);
    if (ph < 0.0f) ph += CHL_TWO_PI;
    return ph;
}

static inline float soft_limit(float x, float ceiling) {
    if (!isfinite(x)) return 0.0f;
    if (ceiling <= 1e-6f) return 0.0f;
    float ax = fabsf(x);
    float knee = ceiling * 0.65f;
    if (ax <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    return sign * (knee + span * (over / (over + span * 1.15f)));
}

static inline float fold_wave(float x, float drive) {
    float g = 1.0f + drive * 2.8f;
    float v = x * g;
    for (int k = 0; k < 2; ++k) {
        if (v > 1.0f) v = 2.0f - v;
        else if (v < -1.0f) v = -2.0f - v;
    }
    return clampf(v, -1.0f, 1.0f);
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

static synaps_dsp_status_t chl_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->cx = 0.1f + 0.2f * rng_signed(inst);
    inst->cy = 0.1f + 0.2f * rng_signed(inst);
    inst->cz = 12.0f + 4.0f * rng_unit(inst);
    inst->osc_phase = wrap_two_pi(rng_unit(inst) * CHL_TWO_PI);
    inst->drift_phase = wrap_two_pi(rng_unit(inst) * CHL_TWO_PI);
    inst->burst_env = 0.0f;
    inst->velvet_accum = 0.0f;
    inst->velvet_val = 0.0f;
    inst->noise_lp = 0.0f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->res_l = 0.0f;
    inst->res_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->echo_idx = 0u;
    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;
    inst->deep_lp_l = 0.0f;
    inst->deep_lp_r = 0.0f;

    if (inst->echo_l && inst->echo_cap > 0u) memset(inst->echo_l, 0, (size_t)inst->echo_cap * sizeof(float));
    if (inst->echo_r && inst->echo_cap > 0u) memset(inst->echo_r, 0, (size_t)inst->echo_cap * sizeof(float));

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t chl_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)CHL_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->echo_cap = cap;
    inst->echo_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->echo_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->echo_l || !inst->echo_r) {
        free(inst->echo_l); free(inst->echo_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_chl_params[i].default_val;
    }
    chl_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void chl_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->echo_l);
    free(instance->echo_r);
    free(instance);
}

static synaps_dsp_status_t chl_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return chl_reset_internal(instance, seed);
}

static synaps_dsp_status_t chl_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)CHL_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl); free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->echo_l); free(instance->echo_r);
    instance->echo_l = nl; instance->echo_r = nr;
    instance->echo_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return chl_reset_internal(instance, instance->seed);
}

static void chl_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t chl_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t chl_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_chl_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t chl_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_chl_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float chl_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t chl_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                chl_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                chl_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                chl_set_param(instance, (uint32_t)_ev->data1, _ev->value);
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
    uint32_t cap = instance->echo_cap;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    float smooth_coeff = clampf(CHL_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(CHL_TWO_PI * 30.0f * inv_sr, 0.0004f, 0.035f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.45f), 36.0f, 240.0f);
        float rate = clampf(instance->smooth[PARAM_RATE] + 0.35f * m1, 0.0f, 1.0f);
        float timbre = clampf(instance->smooth[PARAM_TIMBRE] + 0.35f * m2, 0.0f, 1.0f);
        float space = clampf(instance->smooth[PARAM_SPACE] + 0.30f * m3, 0.0f, 1.0f);
        float level = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        float drift_slw = clampf(0.20f + 0.60f * space, 0.0f, 1.0f);
        float fold_drv = clampf(0.15f + 0.75f * timbre, 0.0f, 1.0f);
        float noise_lv = clampf(0.18f + 0.62f * timbre, 0.0f, 1.0f);
        float reso_fb = clampf(0.15f + 0.65f * timbre, 0.0f, 1.0f);
        float cutoff_n = clampf(0.25f + 0.65f * timbre, 0.0f, 1.0f);
        float deep_room = clampf(0.20f + 0.70f * space, 0.0f, 1.0f);
        float stereo_w = clampf(0.55f + 0.40f * space, 0.0f, 1.0f);

        instance->drift_phase = wrap_two_pi(instance->drift_phase + CHL_TWO_PI * (0.015f + 0.045f * drift_slw) * inv_sr);
        float slow_mod = sinf(instance->drift_phase);

        if (rng_unit(instance) < (0.0004f + 0.0045f * rate)) {
            instance->burst_env = clampf(instance->burst_env + 0.45f + 0.45f * rng_unit(instance), 0.0f, 1.0f);
        }
        instance->burst_env *= expf(-6.0f * inv_sr);

        float dt = (0.00035f + rate * 0.0055f) * (0.90f + 0.10f * slow_mod + 0.25f * instance->burst_env);
        const float sigma = 10.0f;
        const float rho = 28.0f;
        const float beta = 8.0f / 3.0f;
        for (int s = 0; s < 2; ++s) {
            float dx = sigma * (instance->cy - instance->cx);
            float dy = instance->cx * (rho - instance->cz) - instance->cy;
            float dz = instance->cx * instance->cy - beta * instance->cz;
            instance->cx = clampf(instance->cx + dx * dt * 0.5f, -35.0f, 35.0f);
            instance->cy = clampf(instance->cy + dy * dt * 0.5f, -35.0f, 35.0f);
            instance->cz = clampf(instance->cz + dz * dt * 0.5f, 0.0f, 60.0f);
        }

        float norm_x = clampf(instance->cx / 18.0f, -1.0f, 1.0f);
        float norm_y = clampf(instance->cy / 22.0f, -1.0f, 1.0f);

        float inst_hz = clampf(base_hz * (1.0f + 0.16f * norm_x * drift_slw + 0.015f * slow_mod), 20.0f, 2200.0f);
        instance->osc_phase = wrap_two_pi(instance->osc_phase + CHL_TWO_PI * inst_hz * inv_sr);
        float raw_core = sinf(instance->osc_phase + 0.65f * norm_y * timbre) + 0.28f * sinf(instance->osc_phase * 2.0f);
        float folded = fold_wave(raw_core, fold_drv + instance->burst_env * 0.18f);

        instance->velvet_accum += (0.012f + rate * 0.10f) * (1.0f + 0.6f * instance->burst_env);
        if (instance->velvet_accum >= 1.0f) {
            instance->velvet_accum -= 1.0f;
            instance->velvet_val = rng_signed(instance) * (0.35f + 0.65f * instance->burst_env);
        }
        float white_n = rng_signed(instance);
        float lp_a_n = clampf(CHL_TWO_PI * (220.0f + 2400.0f * timbre) * inv_sr, 0.005f, 0.65f);
        instance->noise_lp += lp_a_n * (white_n - instance->noise_lp);
        float noise_sample = 0.55f * instance->noise_lp + 0.45f * instance->velvet_val;

        float mix_mono = folded * (1.0f - 0.45f * noise_lv) + noise_sample * (0.08f + 0.68f * noise_lv);
        float pan = clampf(0.5f + 0.42f * norm_y * stereo_w, 0.05f, 0.95f);
        float in_l = mix_mono * (1.0f - pan) * 1.4f;
        float in_r = mix_mono * pan * 1.4f;

        uint32_t echo_l = (uint32_t)clampf((float)sr * (0.060f + 0.150f * space), 32.0f, (float)(cap - 16u));
        uint32_t echo_r = (uint32_t)clampf((float)sr * (0.095f + 0.195f * space), 32.0f, (float)(cap - 16u));
        uint32_t deep_l = (uint32_t)clampf((float)sr * (0.380f + 1.050f * deep_room), 64.0f, (float)(cap - 16u));
        uint32_t deep_r = (uint32_t)clampf((float)sr * (0.520f + 1.350f * deep_room), 64.0f, (float)(cap - 16u));

        float tap_el = instance->echo_l[(instance->echo_idx + cap - echo_l) % cap];
        float tap_er = instance->echo_r[(instance->echo_idx + cap - echo_r) % cap];
        float tap_dl = instance->echo_l[(instance->echo_idx + cap - deep_l) % cap];
        float tap_dr = instance->echo_r[(instance->echo_idx + cap - deep_r) % cap];

        instance->echo_lp_l += 0.025f * (tap_el - instance->echo_lp_l);
        instance->echo_lp_r += 0.025f * (tap_er - instance->echo_lp_r);
        instance->deep_lp_l += 0.010f * (tap_dl - instance->deep_lp_l);
        instance->deep_lp_r += 0.010f * (tap_dr - instance->deep_lp_r);

        float mix_echo_l = instance->echo_lp_l * (1.0f - 0.5f * deep_room) + instance->deep_lp_l * (0.5f * deep_room);
        float mix_echo_r = instance->echo_lp_r * (1.0f - 0.5f * deep_room) + instance->deep_lp_r * (0.5f * deep_room);

        float echo_fb = clampf((0.14f + 0.36f * space) * (0.65f + 0.35f * deep_room), 0.0f, 0.54f);
        instance->echo_l[instance->echo_idx] = soft_limit(in_l * 0.45f + mix_echo_r * echo_fb, 0.68f);
        instance->echo_r[instance->echo_idx] = soft_limit(in_r * 0.45f + mix_echo_l * echo_fb, 0.68f);
        instance->echo_idx = (instance->echo_idx + 1u) % cap;

        float echo_wet = clampf(0.12f + 0.44f * space, 0.04f, 0.58f);
        float comb_l = in_l * (1.0f - 0.25f * echo_wet) + mix_echo_l * echo_wet;
        float comb_r = in_r * (1.0f - 0.25f * echo_wet) + mix_echo_r * echo_wet;

        float reso_fb_gain = clampf(0.08f + reso_fb * 0.42f, 0.05f, 0.52f);
        float reso_hz = clampf(base_hz * 2.0f * (1.0f + 0.15f * norm_x), 60.0f, 2400.0f);
        float reso_a = clampf(CHL_TWO_PI * reso_hz * inv_sr, 0.004f, 0.35f);
        instance->res_l += reso_a * (comb_l + instance->res_r * reso_fb_gain - instance->res_l);
        instance->res_r += reso_a * (comb_r + instance->res_l * reso_fb_gain - instance->res_r);

        float r_l = comb_l + (instance->res_l - comb_l) * reso_fb * 0.45f;
        float r_r = comb_r + (instance->res_r - comb_r) * reso_fb * 0.45f;

        float cut_hz = clampf(140.0f + powf(cutoff_n, 1.35f) * 4400.0f + 140.0f * slow_mod, 90.0f, 6800.0f);
        float lp_a = clampf(CHL_TWO_PI * cut_hz * inv_sr, 0.004f, 0.72f);
        instance->lp_l += lp_a * (r_l - instance->lp_l);
        instance->lp_r += lp_a * (r_r - instance->lp_r);

        instance->hp_l += hp_alpha * (instance->lp_l - instance->hp_l);
        instance->hp_r += hp_alpha * (instance->lp_r - instance->hp_r);

        float dc_r = expf(-CHL_TWO_PI * 40.0f * inv_sr);

        float in_dc_l = instance->lp_l - instance->hp_l;
        float dc_l = in_dc_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = in_dc_l;
        instance->dc_y_l = dc_l;

        float in_dc_r = instance->lp_r - instance->hp_r;
        float dc_r_val = in_dc_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = in_dc_r;
        instance->dc_y_r = dc_r_val;

        float gain_out = (level <= 0.01f) ? 0.0f : clampf(powf(level, 0.72f) * 1.45f, 0.0f, 1.55f);
        out_l[i] = soft_limit(dc_l * gain_out * 0.78f, 0.90f);
        out_r[i] = soft_limit(dc_r_val * gain_out * 0.78f, 0.90f);
    }

        {
        double dc_trim_sum_l = 0.0, dc_trim_sum_r = 0.0;
        for (uint32_t _i = 0; _i < ctx->num_frames; ++_i) {
            dc_trim_sum_l += out_l[_i]; dc_trim_sum_r += out_r[_i];
        }
        if (ctx->num_frames > 0) {
            float _ml = (float)(dc_trim_sum_l / (double)ctx->num_frames);
            float _mr = (float)(dc_trim_sum_r / (double)ctx->num_frames);
            for (uint32_t _i = 0; _i < ctx->num_frames; ++_i) {
                out_l[_i] -= _ml; out_r[_i] -= _mr;
            }
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_chl_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    chl_create,
    chl_destroy,
    chl_reset,
    chl_set_sample_rate,
    chl_get_io_spec,
    chl_get_param_count,
    chl_get_param_info,
    chl_set_param,
    chl_get_param,
    chl_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_chl_api;
}
