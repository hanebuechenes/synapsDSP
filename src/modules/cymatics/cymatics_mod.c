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

#define CYM_TWO_PI (6.28318530717958647692f)
#define CYM_MODES 6u
#define CYM_MAX_DELAY_SEC 2.5f

typedef enum cym_param_idx {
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
    PARAM_COUNT = 12
} cym_param_idx_t;

typedef struct cym_mode {
    float phase;
    float mod_phase;
    float ratio;
    float pan;
    float lp;
} cym_mode_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    cym_mode_t modes[CYM_MODES];
    float sweep_phase;
    float exc_lp;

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
    float dc_y_r;
    float env;
    int gate_on;
    float* itd_l;
    float* itd_r;
    uint32_t itd_cap;
    uint32_t itd_idx;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_cym_params[PARAM_COUNT] = {
    { 0u,  "base_hz",  "Base Hz",     "Hz", "core",    36.0f, 240.0f, 65.0f, 1.0f,  1u, SYNAPS_DSP_PARAM_NONE },
    { 1u,  "rate",     "Rate",        "",   "motion",   0.0f,  1.0f,  0.40f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "timbre",   "Timbre",      "",   "timbre",   0.0f,  1.0f,  0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "space",    "Space",       "",   "space",    0.0f,  1.0f,  0.50f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "level",    "Level",       "",   "out",      0.0f,  1.0f,  0.75f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "mode_m",   "Chladni M",   "",   "chladni",  1.0f,  9.0f,  3.0f,  1.0f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "mode_n",   "Chladni N",   "",   "chladni",  1.0f,  9.0f,  5.0f,  1.0f,  0u, SYNAPS_DSP_PARAM_NONE },
    { 7u,  "tension",  "Tension",     "",   "chladni",  0.2f,  2.5f,  1.15f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "coupling", "Coupling",    "",   "chladni",  0.0f,  1.0f,  0.55f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "itd_ms",   "ITD Delay",   "ms", "spatial",  0.0f,  2.0f,  0.80f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 10u, "width",    "Stereo W",    "",   "spatial",  0.0f,  2.0f,  1.25f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE },
    { 11u, "damp",     "Echo Damp",   "",   "spatial",  0.0f,  1.0f,  0.45f, 0.01f, 0u, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float ph) {
    ph = fmodf(ph, CYM_TWO_PI);
    if (ph < 0.0f) ph += CYM_TWO_PI;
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

static synaps_dsp_status_t cym_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    static const float chladni_ratios[CYM_MODES] = {
        1.0000f, 1.4142f, 2.0000f, 2.2361f, 2.8284f, 3.1623f
    };
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->sweep_phase = wrap_two_pi(rng_unit(inst) * CYM_TWO_PI);
    inst->exc_lp = 0.0f;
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

    for (uint32_t m = 0u; m < CYM_MODES; ++m) {
        inst->modes[m].phase = wrap_two_pi(rng_unit(inst) * CYM_TWO_PI);
        inst->modes[m].mod_phase = wrap_two_pi(rng_unit(inst) * CYM_TWO_PI);
        inst->modes[m].ratio = chladni_ratios[m];
        inst->modes[m].pan = (((float)m / (float)(CYM_MODES - 1u)) * 2.0f - 1.0f) * 0.85f;
        inst->modes[m].lp = 0.0f;
    }
    inst->env = 0.75f;
    inst->gate_on = 1;
    uint32_t itd_cap = (uint32_t)(inst->sample_rate * 0.006) + 16u;
    if (itd_cap < 64u) itd_cap = 64u;
    free(inst->itd_l); free(inst->itd_r);
    inst->itd_l = (float*)calloc(itd_cap, sizeof(float));
    inst->itd_r = (float*)calloc(itd_cap, sizeof(float));
    inst->itd_cap = (inst->itd_l && inst->itd_r) ? itd_cap : 0u;
    inst->itd_idx = 0u;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cym_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)CYM_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l); free(inst->dly_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_cym_params[i].default_val;
    }
    cym_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void cym_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t cym_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return cym_reset_internal(instance, seed);
}

static synaps_dsp_status_t cym_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)CYM_MAX_DELAY_SEC) + 32u;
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
    return cym_reset_internal(instance, instance->seed);
}

static void cym_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t cym_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t cym_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_cym_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cym_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_cym_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float cym_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t cym_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                instance->gate_on = 1;
                instance->env = 1.0f;
            } else if (_ev->type == SYNAPS_DSP_EVENT_NOTE_OFF) {
                instance->gate_on = 0;
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                cym_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0 && _ev->data1 < (int32_t)PARAM_COUNT) {
                cym_set_param(instance, (uint32_t)_ev->data1, _ev->value);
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
    float smooth_coeff = clampf(CYM_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(CYM_TWO_PI * 30.0f * inv_sr, 0.0004f, 0.035f);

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

        instance->sweep_phase = wrap_two_pi(instance->sweep_phase + CYM_TWO_PI * (0.06f + 0.45f * rate) * inv_sr);
        float sweep = sinf(instance->sweep_phase);

        float exc_a = clampf(CYM_TWO_PI * (320.0f + 2200.0f * timbre) * inv_sr, 0.005f, 0.55f);
        instance->exc_lp += exc_a * (rng_signed(instance) - instance->exc_lp);
        float plate_exc = instance->exc_lp * (0.04f + 0.14f * timbre);

        float dry_l = plate_exc * 0.6f;
        float dry_r = -plate_exc * 0.6f;
        float cut_hz = clampf(320.0f + powf(timbre, 1.2f) * 3800.0f + 220.0f * sweep, 140.0f, 6400.0f);
        float lp_a = clampf(CYM_TWO_PI * cut_hz * inv_sr, 0.004f, 0.70f);

        float mode_m = clampf(instance->smooth[PARAM_MODE_M], 1.0f, 9.0f);
        float mode_n = clampf(instance->smooth[PARAM_MODE_N], 1.0f, 9.0f);
        float tension = clampf(instance->smooth[PARAM_TENSION], 0.2f, 2.5f);
        float coupling = clampf(instance->smooth[PARAM_COUPLING], 0.0f, 1.0f);
        float itd_ms = clampf(instance->smooth[PARAM_ITD_MS], 0.0f, 2.0f);
        float width = clampf(instance->smooth[PARAM_WIDTH], 0.0f, 2.0f);
        float damp = clampf(instance->smooth[PARAM_DAMP], 0.0f, 1.0f);

        float env_target = instance->gate_on ? 1.0f : 0.35f;
        instance->env += (env_target - instance->env) * (1.0f - expf(-inv_sr / 0.18f));

        float mean_mod = 0.0f;
        for (uint32_t m_idx = 0u; m_idx < CYM_MODES; ++m_idx) mean_mod += instance->modes[m_idx].mod_phase;
        mean_mod /= (float)CYM_MODES;

        for (uint32_t m_idx = 0u; m_idx < CYM_MODES; ++m_idx) {
            cym_mode_t* mode = &instance->modes[m_idx];
            float mod_hz = (0.15f + 0.90f * rate) * (0.7f + 0.18f * (float)m_idx);
            float kuramoto_pull = coupling * 1.4f * sinf(mean_mod - mode->mod_phase);
            mode->mod_phase = wrap_two_pi(mode->mod_phase + CYM_TWO_PI * (mod_hz + kuramoto_pull) * inv_sr);

            float x_k = 0.15f + 0.13f * (float)m_idx;
            float y_k = 0.85f - 0.11f * (float)m_idx;
            float chladni_w = fabsf(cosf(mode_m * 3.14159265f * x_k) * cosf(mode_n * 3.14159265f * y_k)
                                  - cosf(mode_n * 3.14159265f * x_k) * cosf(mode_m * 3.14159265f * y_k));
            float node_env = (0.35f + 0.65f * chladni_w) * (0.55f + 0.45f * sinf(mode->mod_phase + (float)m_idx * 0.75f));

            float f_mode = clampf(base_hz * 1.5f * mode->ratio * tension * (1.0f + 0.03f * timbre * sinf(mode->mod_phase)), 30.0f, 3200.0f);
            mode->phase = wrap_two_pi(mode->phase + CYM_TWO_PI * f_mode * inv_sr);

            float fm = sinf(mode->phase + timbre * 0.85f * sinf(mode->phase * 2.0f + sweep));
            float over = sinf(mode->phase * 3.0f) * (0.15f + 0.35f * timbre);
            float raw = soft_clip((fm + over) * node_env * 0.22f, 0.78f);

            mode->lp += lp_a * (raw - mode->lp);
            float p = clampf((mode->pan + 0.25f * (chladni_w - 0.5f)) * (0.4f + 0.55f * space), -0.95f, 0.95f);
            dry_l += mode->lp * 0.5f * (1.0f - p);
            dry_r += mode->lp * 0.5f * (1.0f + p);
        }

        if (instance->itd_cap > 4u) {
            uint32_t itd_s = (uint32_t)clampf((float)sr * itd_ms * 0.001f, 0.0f, (float)(instance->itd_cap - 2u));
            uint32_t r_i = (instance->itd_idx + instance->itd_cap - itd_s) % instance->itd_cap;
            instance->itd_l[instance->itd_idx] = dry_l;
            instance->itd_r[instance->itd_idx] = dry_r;
            float it_l = 0.75f * dry_l + 0.25f * instance->itd_r[r_i];
            float it_r = 0.75f * dry_r + 0.25f * instance->itd_l[r_i];
            instance->itd_idx = (instance->itd_idx + 1u) % instance->itd_cap;
            dry_l = it_l; dry_r = it_r;
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.14f + 0.42f * space), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.23f + 0.56f * space), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l[(instance->dly_idx + cap - d_l) % cap];
        float tap_r = instance->dly_r[(instance->dly_idx + cap - d_r) % cap];
        float lp_damp = clampf(0.006f + 0.045f * (1.0f - damp), 0.004f, 0.06f);
        instance->echo_lp_l += lp_damp * (tap_l - instance->echo_lp_l);
        instance->echo_lp_r += lp_damp * (tap_r - instance->echo_lp_r);

        float fb = clampf(0.14f + 0.44f * space, 0.06f, 0.62f);
        instance->dly_l[instance->dly_idx] = soft_clip(dry_l + instance->echo_lp_r * fb, 1.15f);
        instance->dly_r[instance->dly_idx] = soft_clip(dry_r + instance->echo_lp_l * fb, 1.15f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.12f + 0.44f * space, 0.05f, 0.58f);
        float mix_l = (dry_l * (1.0f - 0.14f * wet) + instance->echo_lp_l * wet) * instance->env;
        float mix_r = (dry_r * (1.0f - 0.14f * wet) + instance->echo_lp_r * wet) * instance->env;

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * width;
        mix_l = mid + side;
        mix_r = mid - side;

        instance->hp_l += hp_alpha * (mix_l - instance->hp_l);
        instance->hp_r += hp_alpha * (mix_r - instance->hp_r);

        float pre_l = mix_l - instance->hp_l;
        float pre_r = mix_r - instance->hp_r;

        float gain = (level <= 0.01f) ? 0.0f : clampf(powf(level, 0.72f) * 1.20f, 0.0f, 1.30f);
        out_l[i] = soft_clip(pre_l * gain, 0.72f);
        out_r[i] = soft_clip(pre_r * gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_cym_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    cym_create,
    cym_destroy,
    cym_reset,
    cym_set_sample_rate,
    cym_get_io_spec,
    cym_get_param_count,
    cym_get_param_info,
    cym_set_param,
    cym_get_param,
    cym_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_cym_api;
}
