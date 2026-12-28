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

#define EL_TWO_PI (6.28318530717958647692f)
#define EL_VOICES 4u
#define EL_MAX_DELAY_SEC 2.5f

typedef enum el_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_MODE_M = 5,
    PARAM_MODE_N = 6,
    PARAM_TENSION = 7,
    PARAM_COUPLING = 8,
    PARAM_ITD_MS = 9,
    PARAM_WIDTH = 10,
    PARAM_DAMP = 11,
    PARAM_SUB_RATIO = 12,
    PARAM_FOLD_DRIVE = 13,
    PARAM_FORM_Q = 14,
    PARAM_AIR_MIX = 15,
    PARAM_COUNT = 16
} el_param_idx_t;

typedef struct el_voice {
    float phase;
    float mod_phase;
    float gate_phase;
    float ratio;
    float pan;
    float lp;
} el_voice_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    el_voice_t voices[EL_VOICES];
    float pulse_phase;
    float spark_env;
    float spark_lp;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float echo_lp_l;
    float echo_lp_r;
    float hp_l;
    float hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float el_env;
    int el_gate;
    float el_drift_ph;
    float* el_itd_l;
    float* el_itd_r;
    uint32_t el_itd_cap;
    uint32_t el_itd_idx;

    float dc_y_r;
    float el_sub_ph;
    float el_diff_l;
    float el_diff_r;
    float el_air_lp;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_el_params[PARAM_COUNT] = {
    { 0u,  "base_hz",  "Base Hz",     "Hz", "core",    36.0f, 240.0f, 65.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 1u,  "rate",     "Rate",        "",   "motion",   0.0f,  1.0f,  0.40f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "timbre",   "Timbre",      "",   "timbre",   0.0f,  1.0f,  0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "space",    "Space",       "",   "space",    0.0f,  1.0f,  0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "level",    "Level",       "",   "out",      0.0f,  1.0f,  0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "mode_m",   "Harmonic M",  "",   "matrix",   1.0f,  9.0f,  3.0f,  1.0f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "mode_n",   "Harmonic N",  "",   "matrix",   1.0f,  9.0f,  5.0f,  1.0f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 7u,  "tension",  "Tension",     "",   "matrix",   0.2f,  2.5f,  1.15f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "coupling", "Coupling",    "",   "matrix",   0.0f,  1.0f,  0.60f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "itd_ms",   "ITD Delay",   "ms", "spatial",  0.0f,  2.0f,  0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 10u, "width",    "Stereo W",    "",   "spatial",  0.0f,  2.0f,  1.30f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
        { 11u, "damp",       "Echo Damp",   "",   "spatial",  0.0f,  1.0f,  0.45f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 12u, "sub_ratio",  "Sub Ratio",   "",   "core",     0.25f, 2.0f,  0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 13u, "fold_drive", "Fold Drive",  "",   "matrix",   0.0f,  2.5f,  0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 14u, "form_q",     "Formant Q",   "",   "timbre",   0.0f,  1.0f,  0.45f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 15u, "air_mix",    "Air Mix",     "",   "spatial",  0.0f,  1.0f,  0.30f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, EL_TWO_PI);
    if (ph < 0.0f) ph += EL_TWO_PI;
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

static synaps_dsp_status_t el_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    static const float ratios[EL_VOICES] = { 1.0f, 1.5f, 2.0f, 2.75f };
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->pulse_phase = wrap_two_pi(rng_unit(inst) * EL_TWO_PI);
    inst->spark_env = 0.0f;
    inst->spark_lp = 0.0f;
    inst->dly_idx = 0u;
    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t v = 0u; v < EL_VOICES; ++v) {
        inst->voices[v].phase = wrap_two_pi(rng_unit(inst) * EL_TWO_PI);
        inst->voices[v].mod_phase = wrap_two_pi(rng_unit(inst) * EL_TWO_PI);
        inst->voices[v].gate_phase = wrap_two_pi(rng_unit(inst) * EL_TWO_PI);
        inst->voices[v].ratio = ratios[v];
        inst->voices[v].pan = (((float)v / (float)(EL_VOICES - 1u)) * 2.0f - 1.0f) * 0.85f;
        inst->voices[v].lp = 0.0f;
    }
    inst->el_env = 0.8f;
    inst->el_gate = 1;
    inst->el_drift_ph = 0.0f;
    uint32_t icap = (uint32_t)(inst->sample_rate * 0.006) + 16u;
    if (icap < 64u) icap = 64u;
    free(inst->el_itd_l); free(inst->el_itd_r);
    inst->el_itd_l = (float*)calloc(icap, sizeof(float));
    inst->el_itd_r = (float*)calloc(icap, sizeof(float));
    inst->el_itd_cap = (inst->el_itd_l && inst->el_itd_r) ? icap : 0u;
    inst->el_itd_idx = 0u;
    inst->el_sub_ph = 0.0f;
    inst->el_diff_l = 0.0f;
    inst->el_diff_r = 0.0f;
    inst->el_air_lp = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t el_create(double sample_rate,
                                   uint32_t max_block_frames,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)EL_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l); free(inst->dly_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_el_params[i].default_val;
    }
    el_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void el_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance->el_itd_l);
    free(instance->el_itd_r);
    free(instance);
}

static synaps_dsp_status_t el_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return el_reset_internal(instance, seed);
}

static synaps_dsp_status_t el_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)EL_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl); free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->dly_l); free(instance->dly_r);
    instance->dly_l = nl; instance->dly_r = nr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return el_reset_internal(instance, instance->seed);
}

static void el_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t el_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t el_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_el_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t el_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_el_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float el_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t el_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                instance->el_gate = 1;
                instance->el_env = 1.0f;
            } else if (_ev->type == SYNAPS_DSP_EVENT_NOTE_OFF) {
                instance->el_gate = 0;
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                el_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                el_set_param(instance, (uint32_t)_ev->data1, _ev->value);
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
    float smooth_coeff = clampf(EL_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(EL_TWO_PI * 35.0f * inv_sr, 0.0004f, 0.04f);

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

        instance->pulse_phase = wrap_two_pi(instance->pulse_phase + EL_TWO_PI * (0.25f + 2.8f * rate) * inv_sr);
        float pulse_env = powf(0.5f + 0.5f * sinf(instance->pulse_phase), 2.0f);

        if (rng_unit(instance) < (0.0005f + 0.0045f * rate)) {
            float sp_target = clampf(instance->spark_env + 0.45f + 0.35f * rng_unit(instance), 0.0f, 1.0f); instance->spark_env = 0.65f * instance->spark_env + 0.35f * sp_target;
        }
        instance->spark_env *= expf(-14.0f * inv_sr);

        float sp_a = clampf(EL_TWO_PI * (800.0f + 4200.0f * timbre) * inv_sr, 0.01f, 0.80f);
        instance->spark_lp += sp_a * (rng_signed(instance) - instance->spark_lp);
        float spark_sig = soft_clip(instance->spark_lp * instance->spark_env * (0.25f + 0.75f * timbre), 0.70f);

        float dry_l = spark_sig * 0.45f;
        float dry_r = -spark_sig * 0.45f;
        float cut_hz = clampf(280.0f + powf(timbre, 1.25f) * 4200.0f + 350.0f * pulse_env, 140.0f, 7200.0f);
        float lp_a = clampf(EL_TWO_PI * cut_hz * inv_sr, 0.004f, 0.72f);

        for (uint32_t v_idx = 0u; v_idx < EL_VOICES; ++v_idx) {
            el_voice_t* v = &instance->voices[v_idx];
            float g_hz = (0.35f + 2.4f * rate) * (0.75f + 0.22f * (float)v_idx);
            v->gate_phase = wrap_two_pi(v->gate_phase + EL_TWO_PI * g_hz * inv_sr);
            float gate = powf(0.5f + 0.5f * sinf(v->gate_phase + (float)v_idx * 1.2f), 1.5f);

            float f_v = clampf(base_hz * v->ratio * (1.0f + 0.03f * timbre * pulse_env), 32.0f, 3200.0f);
            v->phase = wrap_two_pi(v->phase + EL_TWO_PI * f_v * inv_sr);
            v->mod_phase = wrap_two_pi(v->mod_phase + EL_TWO_PI * (f_v * 1.4142f) * inv_sr);

            float fm = sinf(v->phase + (0.4f + 1.6f * timbre) * sinf(v->mod_phase));
            float sq = (sinf(v->phase * 2.0f) >= 0.0f) ? 0.22f : -0.22f;
            float raw = soft_clip((fm + sq * timbre) * (0.35f + 0.65f * gate) * 0.22f, 0.80f);
            v->lp += lp_a * (raw - v->lp);

            float p = clampf(v->pan * (0.4f + 0.55f * space), -0.95f, 0.95f);
            dry_l += v->lp * 0.5f * (1.0f - p);
            dry_r += v->lp * 0.5f * (1.0f + p);
        }

        
        if (instance->el_itd_cap > 4u) {
            float itd_ms = clampf(instance->smooth[PARAM_ITD_MS], 0.0f, 2.0f);
            uint32_t itd_s = (uint32_t)clampf((float)sr * itd_ms * 0.001f, 0.0f, (float)(instance->el_itd_cap - 2u));
            uint32_t r_i = (instance->el_itd_idx + instance->el_itd_cap - itd_s) % instance->el_itd_cap;
            instance->el_itd_l[instance->el_itd_idx] = dry_l;
            instance->el_itd_r[instance->el_itd_idx] = dry_r;
            float tl = 0.88f * dry_l + 0.12f * instance->el_itd_r[r_i];
            float tr = 0.88f * dry_r + 0.12f * instance->el_itd_l[r_i];
            instance->el_itd_idx = (instance->el_itd_idx + 1u) % instance->el_itd_cap;
            dry_l = tl; dry_r = tr;
        }
        float mode_m = clampf(instance->smooth[PARAM_MODE_M], 1.0f, 9.0f);
        float mode_n = clampf(instance->smooth[PARAM_MODE_N], 1.0f, 9.0f);
        float tension = clampf(instance->smooth[PARAM_TENSION], 0.2f, 2.5f);
        float coupling = clampf(instance->smooth[PARAM_COUPLING], 0.0f, 1.0f);
        float width = clampf(instance->smooth[PARAM_WIDTH], 0.0f, 2.0f);
        float damp = clampf(instance->smooth[PARAM_DAMP], 0.0f, 1.0f);
        instance->el_drift_ph += EL_TWO_PI * (0.012f + 0.04f * rate) * inv_sr;
        if (instance->el_drift_ph > EL_TWO_PI) instance->el_drift_ph -= EL_TWO_PI;
        float drift = 0.5f + 0.5f * sinf(instance->el_drift_ph);
        float env_t = instance->el_gate ? 1.0f : 0.30f;
        instance->el_env += (env_t - instance->el_env) * (1.0f - expf(-inv_sr / 0.22f));
        float col_gain = 1.0f + coupling * 0.35f * fabsf(cosf(mode_m * 0.5f) - sinf(mode_n * 0.5f));
        dry_l = soft_clip(dry_l * tension * col_gain * (0.84f + 0.16f * drift), 1.25f);
        dry_r = soft_clip(dry_r * tension * col_gain * (0.84f + 0.16f * (1.0f - drift)), 1.25f);

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.12f + 0.42f * space), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.21f + 0.54f * space), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l[(instance->dly_idx + cap - d_l) % cap];
        float tap_r = instance->dly_r[(instance->dly_idx + cap - d_r) % cap];
        instance->echo_lp_l += clampf(0.006f + 0.045f * (1.0f - damp), 0.004f, 0.06f) * (tap_l - instance->echo_lp_l);
        instance->echo_lp_r += clampf(0.006f + 0.045f * (1.0f - damp), 0.004f, 0.06f) * (tap_r - instance->echo_lp_r);

        float fb = clampf(0.14f + 0.42f * space, 0.06f, 0.58f);
        instance->dly_l[instance->dly_idx] = soft_clip(dry_l + instance->echo_lp_r * fb, 1.15f);
        instance->dly_r[instance->dly_idx] = soft_clip(dry_r + instance->echo_lp_l * fb, 1.15f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.12f + 0.44f * space, 0.05f, 0.56f);
        float mix_l = dry_l * (1.0f - 0.14f * wet) + instance->echo_lp_l * wet;
        float mix_r = dry_r * (1.0f - 0.14f * wet) + instance->echo_lp_r * wet;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float _m = 0.5f * (mix_l + mix_r); float _s = 0.5f * (mix_l - mix_r) * width;
        mix_l = (_m + _s) * instance->el_env; mix_r = (_m - _s) * instance->el_env;
        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float dc_r = expf(-EL_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

                /* SYNAPS_EL_V12_STAGE */
        float sub_ratio = clampf(instance->smooth[PARAM_SUB_RATIO], 0.25f, 2.0f);
        float fold_drive = clampf(instance->smooth[PARAM_FOLD_DRIVE], 0.0f, 2.5f);
        float form_q = clampf(instance->smooth[PARAM_FORM_Q], 0.0f, 1.0f);
        float air_mix = clampf(instance->smooth[PARAM_AIR_MIX], 0.0f, 1.0f);

        instance->el_sub_ph += EL_TWO_PI * clampf(base_hz * sub_ratio, 18.0f, 600.0f) * inv_sr;
        if (instance->el_sub_ph > EL_TWO_PI) instance->el_sub_ph -= EL_TWO_PI;
        float sub_sig = sinf(instance->el_sub_ph) * 0.22f * instance->el_env;

        float fold_l = sinf(pre_l * (1.0f + fold_drive * 2.2f) + 0.35f * form_q * sinf(pre_l * 5.0f));
        float fold_r = sinf(pre_r * (1.0f + fold_drive * 2.2f) - 0.35f * form_q * sinf(pre_r * 5.0f));
        float mix_f = 0.25f * fold_drive / 2.5f;
        pre_l = (1.0f - mix_f) * pre_l + mix_f * fold_l + sub_sig * 0.65f;
        pre_r = (1.0f - mix_f) * pre_r + mix_f * fold_r + sub_sig * 0.65f;

        instance->el_diff_l = 0.82f * instance->el_diff_l + 0.18f * (pre_r * (0.06f + 0.10f * space));
        instance->el_diff_r = 0.82f * instance->el_diff_r + 0.18f * (pre_l * (0.06f + 0.10f * space));
        pre_l = soft_clip(pre_l + instance->el_diff_l, 1.10f);
        pre_r = soft_clip(pre_r + instance->el_diff_r, 1.10f);

        float air_a = clampf(EL_TWO_PI * 6500.0f * inv_sr, 0.02f, 0.85f);
        instance->el_air_lp += air_a * ((pre_l - pre_r) - instance->el_air_lp);
        pre_l += air_mix * 0.14f * instance->el_air_lp;
        pre_r -= air_mix * 0.14f * instance->el_air_lp;

        float gain = (level <= 0.01f) ? 0.0f : clampf(powf(level, 0.72f) * 1.20f, 0.0f, 1.30f);
        out_l[i] = soft_clip(dc_l * gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_el_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    el_create,
    el_destroy,
    el_reset,
    el_set_sample_rate,
    el_get_io_spec,
    el_get_param_count,
    el_get_param_info,
    el_set_param,
    el_get_param,
    el_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_el_api;
}
