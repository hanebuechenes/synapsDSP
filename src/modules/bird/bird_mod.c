#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BIRD_TWO_PI (6.28318530717958647692f)
#define BIRD_VOICES 4u
#define BIRD_MAX_DELAY_SEC 2.0f

typedef enum bird_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE = 1,
    PARAM_TIMBRE = 2,
    PARAM_SPACE = 3,
    PARAM_LEVEL = 4,
    PARAM_COUNT = 5
} bird_param_idx_t;

typedef struct bird_voice {
    float env;
    float syl_timer;
    float syl_dur;
    float pause_timer;
    float phase_main;
    float phase_harm2;
    float phase_fm;
    float f_start;
    float f_end;
    float fm_ratio;
    float fm_idx;
    float pan;
    float form_lp;
} bird_voice_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    bird_voice_t voices[BIRD_VOICES];
    float phrase_phase;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float echo_lp_l;
    float echo_lp_r;
    float out_lp_l;
    float out_lp_r;
    float hp_l;
    float hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_bird_params[PARAM_COUNT] = {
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
    ph = fmodf(ph, BIRD_TWO_PI);
    if (ph < 0.0f) ph += BIRD_TWO_PI;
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

static void start_bird_syllable(synaps_dsp_instance_t* inst,
                                 bird_voice_t* v,
                                 float base_hz,
                                 float rate,
                                 float timbre,
                                 uint32_t v_idx) {
    static const float ratios[4] = { 0.6667f, 0.75f, 1.25f, 1.5f };
    float pitch_mul = powf(2.0f, 2.2f + timbre * 1.6f + (float)v_idx * 0.22f);
    float lo = clampf(base_hz * pitch_mul * 0.72f, 380.0f, 3200.0f);
    float hi = clampf(base_hz * pitch_mul * 1.48f, lo + 180.0f, 5800.0f);

    float r1 = rng_unit(inst);
    float r2 = rng_unit(inst);
    v->f_start = lo + (hi - lo) * r1;
    v->f_end = clampf(v->f_start * (0.72f + 0.65f * r2), lo * 0.85f, hi * 1.15f);

    v->syl_dur = clampf((0.045f + 0.145f * rng_unit(inst)) * (1.25f - 0.55f * rate), 0.025f, 0.28f);
    v->syl_timer = v->syl_dur;
    v->pause_timer = clampf((0.05f + 0.35f * rng_unit(inst)) * (1.35f - 0.75f * rate), 0.03f, 0.75f);
    v->fm_ratio = ratios[(v_idx + (uint32_t)(rng_unit(inst) * 4.0f)) & 3u];
    v->fm_idx = clampf(timbre * (0.35f + 0.85f * rng_unit(inst)), 0.0f, 1.4f);
    v->pan = clampf(rng_signed(inst) * 0.85f, -0.92f, 0.92f);
}

static synaps_dsp_status_t bird_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->phrase_phase = wrap_two_pi(rng_unit(inst) * BIRD_TWO_PI);
    inst->dly_idx = 0u;
    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;
    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;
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

    for (uint32_t v = 0u; v < BIRD_VOICES; ++v) {
        memset(&inst->voices[v], 0, sizeof(bird_voice_t));
        inst->voices[v].phase_main = wrap_two_pi(rng_unit(inst) * BIRD_TWO_PI);
        inst->voices[v].phase_harm2 = wrap_two_pi(rng_unit(inst) * BIRD_TWO_PI);
        inst->voices[v].phase_fm = wrap_two_pi(rng_unit(inst) * BIRD_TWO_PI);
        start_bird_syllable(inst, &inst->voices[v],
                            inst->smooth[PARAM_BASE_HZ],
                            inst->smooth[PARAM_RATE],
                            inst->smooth[PARAM_TIMBRE],
                            v);
    }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bird_create(double sample_rate,
                                     uint32_t max_block_frames,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BIRD_MAX_DELAY_SEC) + 32u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l); free(inst->dly_r); free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_bird_params[i].default_val;
    }
    bird_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bird_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bird_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bird_reset_internal(instance, seed);
}

static synaps_dsp_status_t bird_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BIRD_MAX_DELAY_SEC) + 32u;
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
    return bird_reset_internal(instance, instance->seed);
}

static void bird_get_io_spec(const synaps_dsp_instance_t* instance,
                            synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static uint32_t bird_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bird_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bird_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bird_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bird_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float bird_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t bird_process(synaps_dsp_instance_t* instance,
                                      const synaps_dsp_process_ctx_t* ctx) {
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
    float smooth_coeff = clampf(BIRD_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float hp_alpha = clampf(BIRD_TWO_PI * 45.0f * inv_sr, 0.0005f, 0.05f);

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

        instance->phrase_phase = wrap_two_pi(instance->phrase_phase + BIRD_TWO_PI * (0.14f + 0.55f * rate) * inv_sr);
        float phrase_gate = 0.5f + 0.5f * sinf(instance->phrase_phase);

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t v_idx = 0u; v_idx < BIRD_VOICES; ++v_idx) {
            bird_voice_t* v = &instance->voices[v_idx];

            if (v->syl_timer > 0.0f) {
                v->syl_timer -= inv_sr;
                float u = 1.0f - clampf(v->syl_timer / fmaxf(v->syl_dur, 1e-4f), 0.0f, 1.0f);
                float env_shape = sinf(u * (float)M_PI);
                v->env = env_shape * env_shape * (0.55f + 0.45f * phrase_gate);

                float f_inst = clampf(v->f_start * (1.0f - u) + v->f_end * u, 260.0f, 6800.0f);
                v->phase_fm = wrap_two_pi(v->phase_fm + BIRD_TWO_PI * f_inst * v->fm_ratio * inv_sr);
                float fm_sig = sinf(v->phase_fm) * v->fm_idx;

                v->phase_main = wrap_two_pi(v->phase_main + BIRD_TWO_PI * f_inst * (1.0f + 0.25f * fm_sig) * inv_sr);
                v->phase_harm2 = wrap_two_pi(v->phase_harm2 + BIRD_TWO_PI * f_inst * 2.0f * inv_sr);

                float nl_drive = 1.0f + timbre * 1.8f;
                float tone = sinf(v->phase_main + fm_sig)
                           + (0.20f + 0.35f * timbre) * sinf(v->phase_harm2 + fm_sig * 0.5f);
                float s_sig = soft_clip(tone * nl_drive, 1.25f) * v->env * 0.24f;

                float f_cut = clampf(f_inst * (1.2f + 1.8f * timbre), 500.0f, 9200.0f);
                float f_a = clampf(BIRD_TWO_PI * f_cut * inv_sr, 0.02f, 0.85f);
                v->form_lp += f_a * (s_sig - v->form_lp);

                float p = clampf(v->pan * (0.4f + 0.6f * space), -0.95f, 0.95f);
                dry_l += v->form_lp * 0.5f * (1.0f - p);
                dry_r += v->form_lp * 0.5f * (1.0f + p);
            } else {
                v->env = 0.0f;
                v->pause_timer -= inv_sr;
                if (v->pause_timer <= 0.0f) {
                    start_bird_syllable(instance, v, base_hz, rate, timbre, v_idx);
                }
            }
        }

        uint32_t d_l = (uint32_t)clampf((float)sr * (0.14f + 0.45f * space), 64.0f, (float)(cap - 16u));
        uint32_t d_r = (uint32_t)clampf((float)sr * (0.24f + 0.62f * space), 64.0f, (float)(cap - 16u));

        float tap_l = instance->dly_l[(instance->dly_idx + cap - d_l) % cap];
        float tap_r = instance->dly_r[(instance->dly_idx + cap - d_r) % cap];

        float echo_a = clampf(BIRD_TWO_PI * (1200.0f + 1800.0f * timbre) * inv_sr, 0.02f, 0.65f);
        instance->echo_lp_l += echo_a * (tap_l - instance->echo_lp_l);
        instance->echo_lp_r += echo_a * (tap_r - instance->echo_lp_r);

        float fb = clampf(0.16f + 0.44f * space, 0.08f, 0.62f);
        instance->dly_l[instance->dly_idx] = soft_clip(dry_l + instance->echo_lp_r * fb, 1.15f);
        instance->dly_r[instance->dly_idx] = soft_clip(dry_r + instance->echo_lp_l * fb, 1.15f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float wet = clampf(0.14f + 0.42f * space, 0.05f, 0.56f);
        float mix_l = dry_l * (1.0f - 0.15f * wet) + instance->echo_lp_l * wet;
        float mix_r = dry_r * (1.0f - 0.15f * wet) + instance->echo_lp_r * wet;

        float post_a = clampf(BIRD_TWO_PI * (2600.0f + 4200.0f * timbre) * inv_sr, 0.05f, 0.90f);
        instance->out_lp_l += post_a * (mix_l - instance->out_lp_l);
        instance->out_lp_r += post_a * (mix_r - instance->out_lp_r);
        instance->hp_l += hp_alpha * (instance->out_lp_l - instance->hp_l);
        instance->hp_r += hp_alpha * (instance->out_lp_r - instance->hp_r);

        float pre_l = instance->out_lp_l - instance->hp_l;
        float pre_r = instance->out_lp_r - instance->hp_r;

        float dc_r = expf(-BIRD_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = pre_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = pre_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = pre_r;
        instance->dc_y_r = dc_r_val;

        float gain = (level <= 0.01f) ? 0.0f : clampf(powf(level, 0.72f) * 1.20f, 0.0f, 1.30f);
        out_l[i] = soft_clip(dc_l * gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bird_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bird_create,
    bird_destroy,
    bird_reset,
    bird_set_sample_rate,
    bird_get_io_spec,
    bird_get_param_count,
    bird_get_param_info,
    bird_set_param,
    bird_get_param,
    bird_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bird_api;
}
