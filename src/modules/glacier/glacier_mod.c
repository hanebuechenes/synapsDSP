#include "synaps_dsp.h"

#include "synaps_adda.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define GL_TWO_PI       6.28318530717958647692f
#define GL_DEFAULT_SEED 1337ULL
#define GL_VOICE_COUNT  10u
#define GL_MAX_ROOM_SEC 2.80f

typedef enum gl_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_DRIFT,
    PARAM_SHIMMER,
    PARAM_CRACK_AMT,
    PARAM_CALVE_AMT,
    PARAM_FROST_HZ,
    PARAM_ECHO_DECAY,
    PARAM_CHAOS_RATE,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} gl_param_idx_t;

typedef struct gl_biquad {
    float b0, b1, b2, a1, a2;
    float x1, x2, y1, y2;
} gl_biquad_t;

typedef struct gl_voice_spec {
    float min_wait;
    float max_wait;
    float decay;
    float pan;
    float f0;
    float f1;
    float bp_q;
    float gain;
} gl_voice_spec_t;

typedef struct gl_voice_state {
    float timer;
    float env;
    float ph;
    float sub_ph;
    float pan;
    float pan_target;
    int burst_left;
    float burst_gap;
    gl_biquad_t bp;
} gl_voice_state_t;

typedef struct gl_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float ice_stress;
    float calving_env;
    float crack_transient;
    float drift_ph_a;
    float drift_ph_b;
    float drift_ph_c;
    float rand_scale;

    float bed_ph_l;
    float bed_ph_r;
    float bed_sub_ph;
    float bed_mod_ph;
    gl_biquad_t bed_bp_l;
    gl_biquad_t bed_bp_r;
    float bed_sub_lp;

    gl_voice_state_t voices[GL_VOICE_COUNT];

    float* room_l;
    float* room_r;
    uint32_t room_len;
    uint32_t room_idx;

    float diff_lp_l;
    float diff_lp_r;

    float out_lp_l;
    float out_lp_r;
    float out_hp_l;
    float out_hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_xl; float dc2_yl; float dc2_xr; float dc2_yr;
    float rm_dc_xl; float rm_dc_yl; float rm_dc_xr; float rm_dc_yr;

    int last_trig_high;
    synaps_adda_state_t adda_l;
    synaps_adda_state_t adda_r;
} gl_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "base_hz",    "Base Hz",    "Hz", "core",  80.0f, 1200.0f,  220.0f, 0.1f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "drift",      "Drift",      "",   "mod",    0.0f,    1.0f,    0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "shimmer",    "Shimmer",    "",   "dsp",    0.0f,    1.0f,    0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "crack_amt",  "Crack Amt",  "",   "dsp",    0.0f,    1.0f,    0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "calve_amt",  "Calve Amt",  "",   "dsp",    0.0f,    1.0f,    0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "frost_hz",   "Frost Hz",   "Hz", "dsp",  350.0f, 6400.0f, 2400.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  6u, "echo_decay", "Echo Decay", "",   "fx",     0.0f,    1.0f,    0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "chaos_rate", "Chaos Rate", "",   "mod",    0.0f,    1.0f,    0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "space",      "Space",      "",   "fx",     0.0f,    1.0f,    0.68f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "stereo_w",   "Stereo W",   "",   "fx",     0.0f,    1.0f,    0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",      "Level",      "",   "out",    0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static const gl_voice_spec_t g_specs[GL_VOICE_COUNT] = {
    { 2.20f, 5.50f, 1.85f, -0.90f,   58.0f,   38.0f, 1.4f, 0.72f },
    { 1.80f, 4.60f, 0.24f,  0.55f,  480.0f,   76.0f, 2.2f, 0.74f },
    { 1.60f, 4.20f, 1.25f, -0.35f,  210.0f,   58.0f, 1.6f, 0.68f },
    { 0.50f, 1.65f, 0.12f,  0.40f,  420.0f, 1180.0f, 4.2f, 0.54f },
    { 1.40f, 3.60f, 1.40f,  0.75f,  128.0f,   98.0f, 1.8f, 0.64f },
    { 0.95f, 2.60f, 0.95f, -0.90f,  860.0f,  690.0f, 4.8f, 0.54f },
    { 0.80f, 2.10f, 1.05f,  0.15f,  640.0f,  420.0f, 1.3f, 0.52f },
    { 2.20f, 5.50f, 0.08f, -0.20f, 1680.0f,  480.0f, 3.2f, 0.56f },
    { 1.50f, 3.80f, 1.25f,  0.85f,  175.0f,  124.0f, 2.4f, 0.60f },
    { 0.45f, 1.50f, 0.14f, -0.45f,  590.0f,  940.0f, 4.5f, 0.52f }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, GL_TWO_PI);
    if (x < 0.0f) x += GL_TWO_PI;
    return x;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float a = fabsf(x);
    float k = ceiling * 0.74f;
    if (a <= k) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = a - k;
    float span = ceiling - k;
    return sign * (k + span * (over / (over + span * 1.05f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(gl_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(gl_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float rng_range(gl_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static inline void biquad_set_bandpass(gl_biquad_t* bq, float freq, float q, double sr) {
    float f = clampf(freq, 25.0f, (float)(sr * 0.44));
    float safe_q = clampf(q, 0.4f, 16.0f);
    float w0 = GL_TWO_PI * f / (float)sr;
    float cos_w = cosf(w0);
    float sin_w = sinf(w0);
    float alpha = sin_w / (2.0f * safe_q);
    float a0 = 1.0f + alpha;
    bq->b0 = alpha / a0;
    bq->b1 = 0.0f;
    bq->b2 = -alpha / a0;
    bq->a1 = (-2.0f * cos_w) / a0;
    bq->a2 = (1.0f - alpha) / a0;
}

static inline float biquad_step(gl_biquad_t* bq, float x) {
    float s = isfinite(x) ? x : 0.0f;
    float y = bq->b0 * s + bq->b1 * bq->x1 + bq->b2 * bq->x2 - bq->a1 * bq->y1 - bq->a2 * bq->y2;
    if (!isfinite(y)) {
        bq->x1 = 0.0f;
        bq->x2 = 0.0f;
        bq->y1 = 0.0f;
        bq->y2 = 0.0f;
        return 0.0f;
    }
    bq->x2 = bq->x1;
    bq->x1 = s;
    bq->y2 = bq->y1;
    bq->y1 = y;
    return y;
}

static void gl_trigger_voice(gl_inst_t* inst, uint32_t idx, float strength, int has_pan_override, float pan_override) {
    if (idx >= GL_VOICE_COUNT) return;
    gl_voice_state_t* v = &inst->voices[idx];
    const gl_voice_spec_t* sp = &g_specs[idx];
    float s = clampf(strength, 0.35f, 1.35f);
    v->env = clampf(fmaxf(v->env * 0.40f, s), 0.30f, 1.0f);
    v->ph = 0.0f;
    v->sub_ph = rng_range(inst, 0.0f, GL_TWO_PI);
    v->pan_target = has_pan_override
        ? clampf(pan_override, -0.95f, 0.95f)
        : clampf(sp->pan + rng_signed(inst) * 0.45f, -0.95f, 0.95f);

    if (idx == 3u || idx == 9u) {
        v->burst_left = 1 + (int)(rng01(inst) * 3.0f);
        v->burst_gap = rng_range(inst, 0.025f, 0.09f);
    } else if (idx == 7u) {
        v->burst_left = 1 + (int)(rng01(inst) * 2.0f);
        v->burst_gap = rng_range(inst, 0.02f, 0.065f);
    }
}

static void gl_trigger_impulse(gl_inst_t* inst, float strength, int has_pan_override, float pan_override) {
    static const uint32_t pool[3] = { 1u, 2u, 8u };
    uint32_t pick = pool[(uint32_t)(rng01(inst) * 3.0f) % 3u];
    gl_trigger_voice(inst, pick, strength, has_pan_override, pan_override);
    gl_trigger_voice(inst, 0u, strength * 0.85f, has_pan_override, pan_override);
    gl_trigger_voice(inst, 5u, strength * 0.75f, has_pan_override, has_pan_override ? -pan_override : 0.0f);
    inst->calving_env = clampf(inst->calving_env + 0.55f * strength, 0.0f, 1.0f);
    inst->crack_transient = clampf(inst->crack_transient + 0.60f * strength, 0.0f, 1.0f);
}

static synaps_dsp_status_t gl_realloc_room(gl_inst_t* inst, double sr) {
    uint32_t rlen = (uint32_t)(sr * (double)GL_MAX_ROOM_SEC) + 128u;
    if (rlen < 64000u) rlen = 64000u;

    float* rl = (float*)calloc((size_t)rlen, sizeof(float));
    float* rr = (float*)calloc((size_t)rlen, sizeof(float));
    if (!rl || !rr) {
        free(rl);
        free(rr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->room_l);
    free(inst->room_r);
    inst->room_l = rl;
    inst->room_r = rr;
    inst->room_len = rlen;
    inst->room_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void gl_reset_state(gl_inst_t* inst, uint64_t seed) {
    double sr = (inst && inst->sr > 1.0) ? inst->sr : 48000.0;
    synaps_adda_reset(&inst->adda_l, sr);
    synaps_adda_reset(&inst->adda_r, sr);
    inst->seed = (seed != 0ULL) ? seed : GL_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->ice_stress = rng_range(inst, 0.25f, 0.65f);
    inst->calving_env = 0.25f;
    inst->crack_transient = 0.0f;
    inst->drift_ph_a = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->drift_ph_b = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->drift_ph_c = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->rand_scale = rng_range(inst, 0.85f, 1.20f);

    inst->bed_ph_l = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->bed_ph_r = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->bed_sub_ph = rng_range(inst, 0.0f, GL_TWO_PI);
    inst->bed_mod_ph = rng_range(inst, 0.0f, GL_TWO_PI);
    memset(&inst->bed_bp_l, 0, sizeof(inst->bed_bp_l));
    memset(&inst->bed_bp_r, 0, sizeof(inst->bed_bp_r));
    inst->bed_sub_lp = 0.0f;

    for (uint32_t idx = 0u; idx < GL_VOICE_COUNT; ++idx) {
        const gl_voice_spec_t* sp = &g_specs[idx];
        gl_voice_state_t* v = &inst->voices[idx];
        memset(v, 0, sizeof(*v));
        v->timer = rng_range(inst, 0.05f, sp->max_wait * 0.35f);
        v->env = (idx < 5u) ? rng_range(inst, 0.60f, 0.90f) : rng_range(inst, 0.35f, 0.65f);
        v->ph = rng_range(inst, 0.0f, GL_TWO_PI);
        v->sub_ph = rng_range(inst, 0.0f, GL_TWO_PI);
        v->pan = sp->pan;
        v->pan_target = sp->pan;
        v->burst_left = (idx == 3u || idx == 9u) ? 1 : 0;
        v->burst_gap = rng_range(inst, 0.03f, 0.08f);
    }

    inst->diff_lp_l = 0.0f;
    inst->diff_lp_r = 0.0f;
    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;
    inst->out_hp_l = 0.0f;
    inst->out_hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->dc2_xl = 0.0f; inst->dc2_yl = 0.0f; inst->dc2_xr = 0.0f; inst->dc2_yr = 0.0f;
    inst->rm_dc_xl = 0.0f; inst->rm_dc_yl = 0.0f; inst->rm_dc_xr = 0.0f; inst->rm_dc_yr = 0.0f;

    inst->last_trig_high = 0;

    if (inst->room_l && inst->room_len > 0u) {
        memset(inst->room_l, 0, (size_t)inst->room_len * sizeof(float));
    }
    if (inst->room_r && inst->room_len > 0u) {
        memset(inst->room_r, 0, (size_t)inst->room_len * sizeof(float));
    }
    inst->room_idx = 0u;
}

static synaps_dsp_status_t gl_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    gl_inst_t* inst = (gl_inst_t*)calloc(1, sizeof(gl_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (gl_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    gl_reset_state(inst, GL_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void gl_destroy(synaps_dsp_instance_t* instance) {
    gl_inst_t* inst = (gl_inst_t*)instance;
    if (!inst) return;
    free(inst->room_l);
    free(inst->room_r);
    free(inst);
}

static synaps_dsp_status_t gl_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    gl_reset_state((gl_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t gl_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    gl_inst_t* inst = (gl_inst_t*)instance;
    if (gl_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    gl_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void gl_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const gl_inst_t* inst = (const gl_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t gl_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t gl_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t gl_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    gl_inst_t* inst = (gl_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float gl_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const gl_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t gl_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                gl_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                gl_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                gl_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    gl_inst_t* inst = (gl_inst_t*)instance;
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

    uint32_t room_len = inst->room_len;
    uint32_t room_idx = inst->room_idx;
    float smooth_coeff = clampf(GL_TWO_PI * 16.0f * inv_sr, 0.0005f, 0.14f);
    float dc_r = expf(-GL_TWO_PI * 40.0f * inv_sr);
    float calving_decay = expf(-inv_sr / 1.85f);
    float crack_decay = expf(-inv_sr / 0.14f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        int trig_high = (fabsf(cv1) > 0.88f || fabsf(cv2) > 0.88f) ? 1 : 0;
        if (trig_high && !inst->last_trig_high) {
            gl_trigger_impulse(inst, rng_range(inst, 0.70f, 1.15f), 1, cv0 * 0.5f);
        }
        inst->last_trig_high = trig_high;

        float base_hz    = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, cv0 * 0.35f), 80.0f, 1200.0f);
        float drift      = clampf(inst->smooth[PARAM_DRIFT] + cv1 * 0.25f, 0.0f, 1.0f);
        float shimmer    = clampf(inst->smooth[PARAM_SHIMMER] + cv2 * 0.25f, 0.0f, 1.0f);
        float crack_amt  = clampf(inst->smooth[PARAM_CRACK_AMT] + cv2 * 0.25f, 0.0f, 1.0f);
        float calve_amt  = clampf(inst->smooth[PARAM_CALVE_AMT] + cv1 * 0.20f, 0.0f, 1.0f);
        float frost_hz   = clampf(inst->smooth[PARAM_FROST_HZ] * (1.0f + cv2 * 0.25f), 350.0f, 6400.0f);
        float echo_dec   = clampf(inst->smooth[PARAM_ECHO_DECAY] + cv3 * 0.25f, 0.0f, 1.0f);
        float chaos_rate = clampf(inst->smooth[PARAM_CHAOS_RATE] + cv1 * 0.25f, 0.0f, 1.0f);
        float space      = clampf(inst->smooth[PARAM_SPACE] + cv3 * 0.25f, 0.0f, 1.0f);
        float stereo_w   = clampf(inst->smooth[PARAM_STEREO_W] + cv3 * 0.20f, 0.0f, 1.0f);
        float level      = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level <= 0.005f) level = 0.0f;

        if (rng01(inst) < (0.000010f + 0.000030f * chaos_rate)) {
            inst->rand_scale = rng_range(inst, 0.82f, 1.24f);
        }

        inst->ice_stress = clampf(inst->ice_stress + (0.015f + 0.080f * chaos_rate * inst->rand_scale) * inv_sr, 0.0f, 1.15f);
        if (inst->ice_stress >= 1.0f) {
            inst->ice_stress = rng_range(inst, 0.05f, 0.25f);
            gl_trigger_impulse(inst, rng_range(inst, 0.65f, 1.10f) * (0.5f + 0.5f * calve_amt), 0, 0.0f);
        }
        inst->calving_env *= calving_decay;
        inst->crack_transient *= crack_decay;

        inst->drift_ph_a = wrap_two_pi(inst->drift_ph_a + GL_TWO_PI * (0.025f + 0.11f * drift) * inv_sr);
        inst->drift_ph_b = wrap_two_pi(inst->drift_ph_b + GL_TWO_PI * (0.047f + 0.16f * chaos_rate) * inv_sr);
        inst->drift_ph_c = wrap_two_pi(inst->drift_ph_c + GL_TWO_PI * (0.079f + 0.22f * shimmer) * inv_sr);

        float drift_a = sinf(inst->drift_ph_a);
        float drift_b = sinf(inst->drift_ph_b + 0.5f * drift_a);
        float drift_c = sinf(inst->drift_ph_c - 0.4f * drift_b);

        float pitch_scale = (base_hz / 196.0f) * (1.0f + (0.01f + 0.04f * drift) * drift_a);
        float rate_mult = (0.75f + chaos_rate * 1.35f) * inst->rand_scale;

        inst->bed_mod_ph = wrap_two_pi(inst->bed_mod_ph + inv_sr * (0.09f + drift * 0.28f));
        float bed_breath = 0.5f + 0.5f * sinf(inst->bed_mod_ph);
        float f_bed_l = clampf(base_hz * 0.45f * (0.92f + 0.14f * bed_breath), 32.0f, 380.0f);
        float f_bed_r = clampf(base_hz * 0.675f * (0.92f + 0.14f * cosf(inst->bed_mod_ph * 0.82f)), 42.0f, 560.0f);
        float sub_hz = clampf(base_hz * 0.25f * (0.95f + 0.06f * drift_b), 24.0f, 180.0f);

        biquad_set_bandpass(&inst->bed_bp_l, f_bed_l * 1.35f, 1.35f, sr);
        biquad_set_bandpass(&inst->bed_bp_r, f_bed_r * 1.35f, 1.35f, sr);

        inst->bed_ph_l = wrap_two_pi(inst->bed_ph_l + GL_TWO_PI * f_bed_l * inv_sr);
        inst->bed_ph_r = wrap_two_pi(inst->bed_ph_r + GL_TWO_PI * f_bed_r * inv_sr);
        inst->bed_sub_ph = wrap_two_pi(inst->bed_sub_ph + GL_TWO_PI * sub_hz * inv_sr);

        float sub_raw = sinf(inst->bed_sub_ph) * (0.42f + 0.25f * inst->calving_env);
        float sub_alpha = clampf(GL_TWO_PI * 95.0f * inv_sr, 0.002f, 0.20f);
        inst->bed_sub_lp += sub_alpha * (sub_raw - inst->bed_sub_lp);

        float bed_sig_l = biquad_step(&inst->bed_bp_l, sinf(inst->bed_ph_l + sinf(inst->bed_ph_l * 0.5f) * 0.75f))
                        * (0.24f + 0.14f * bed_breath) + inst->bed_sub_lp * 0.65f;
        float bed_sig_r = biquad_step(&inst->bed_bp_r, sinf(inst->bed_ph_r + sinf(inst->bed_ph_r * 0.5f) * 0.75f))
                        * (0.24f + 0.14f * (1.0f - bed_breath)) + inst->bed_sub_lp * 0.65f;

        float frost_noise = rng_signed(inst) * (0.05f + 0.18f * shimmer * (0.4f + 0.6f * inst->crack_transient + 0.3f * (0.5f + 0.5f * drift_c)));

        float sum_l = bed_sig_l + frost_noise * (0.5f + 0.3f * drift_a);
        float sum_r = bed_sig_r + frost_noise * (0.5f - 0.3f * drift_a);

        for (uint32_t idx = 0u; idx < GL_VOICE_COUNT; ++idx) {
            gl_voice_state_t* v = &inst->voices[idx];
            const gl_voice_spec_t* sp = &g_specs[idx];

            if (v->burst_left > 0) {
                v->burst_gap -= inv_sr;
                if (v->burst_gap <= 0.0f) {
                    v->burst_left -= 1;
                    v->burst_gap = rng_range(inst, 0.025f, 0.09f);
                    v->env = clampf(fmaxf(v->env * 0.45f, rng_range(inst, 0.40f, 0.90f)), 0.30f, 1.0f);
                    v->ph = 0.0f;
                }
            }

            float weight = 0.75f;
            if (idx == 0u || idx == 2u || idx == 4u) weight = 0.55f + 0.75f * calve_amt;
            else if (idx == 1u || idx == 7u || idx == 8u) weight = 0.45f + 0.85f * crack_amt;
            else if (idx == 5u || idx == 6u) weight = 0.50f + 0.75f * shimmer;
            else if (idx == 3u || idx == 9u) weight = 0.55f + 0.65f * (1.0f - drift * 0.20f);

            v->timer -= inv_sr * rate_mult * (0.75f + 0.85f * weight);
            if (v->timer <= 0.0f) {
                gl_trigger_voice(inst, idx, rng_range(inst, 0.55f, 1.20f) * (0.65f + 0.35f * weight), 0, 0.0f);
                v->timer = rng_range(inst, sp->min_wait, sp->max_wait) / (0.85f + chaos_rate * 0.65f);
            }

            float pan_rate = clampf(1.0f - expf(-inv_sr * (0.35f + drift * 1.2f)), 0.0001f, 0.25f);
            v->pan += (v->pan_target - v->pan) * pan_rate;

            float dec_tau = fmaxf(sp->decay * (0.90f + echo_dec * 0.65f), 0.03f);
            v->env *= expf(-inv_sr / dec_tau);
            if (v->env < 0.0005f) {
                v->env = 0.0f;
                continue;
            }

            float env_shape = powf(clampf(v->env, 0.0f, 1.0f), 0.65f);
            float f_cur = sp->f1 + (sp->f0 - sp->f1) * env_shape;
            if (idx == 5u) f_cur = sp->f0 * pitch_scale * (0.95f + 0.10f * sinf(v->sub_ph));
            else if (idx == 6u) f_cur = frost_hz * (0.72f + 0.48f * sinf(v->sub_ph));
            else if (idx == 0u || idx == 2u || idx == 4u || idx == 8u) {
                f_cur = clampf(f_cur * powf(pitch_scale, 0.55f), 32.0f, 2600.0f);
            } else {
                f_cur = clampf(f_cur * powf(pitch_scale, 0.35f), 45.0f, 6200.0f);
            }

            biquad_set_bandpass(&v->bp, clampf(f_cur * (idx == 6u ? 1.0f : 1.35f), 42.0f, 7500.0f), sp->bp_q, sr);

            v->ph = wrap_two_pi(v->ph + GL_TWO_PI * clampf(f_cur, 28.0f, 8000.0f) * inv_sr);
            v->sub_ph = wrap_two_pi(v->sub_ph + GL_TWO_PI * clampf(f_cur * 0.5f, 18.0f, 4000.0f) * inv_sr);

            float e = powf(v->env, 1.10f);
            float sig = 0.0f;
            if (idx == 0u) sig = (sinf(v->ph) * 0.68f + sinf(v->sub_ph) * 0.32f) * e;
            else if (idx == 1u) sig = sinf(v->ph + sinf(v->sub_ph) * 1.65f) * powf(v->env, 1.35f);
            else if (idx == 2u) sig = (sinf(v->ph) * 0.62f + sinf(v->sub_ph * 1.5f) * 0.38f) * e;
            else if (idx == 3u) sig = sinf(v->ph + sinf(v->ph * 2.0f) * 0.85f) * powf(v->env, 1.25f);
            else if (idx == 4u) sig = (sinf(v->ph) * 0.52f + sinf(v->ph * 1.018f + v->sub_ph) * 0.48f) * e;
            else if (idx == 5u) sig = (sinf(v->ph) * 0.65f + sinf(v->ph * 2.41f) * 0.35f) * powf(v->env, 1.15f);
            else if (idx == 6u) sig = sinf(v->ph + sinf(v->sub_ph) * 2.4f) * e * 0.72f;
            else if (idx == 7u) sig = sinf(v->ph * 1.8f + v->sub_ph * 3.1f) * powf(v->env, 1.55f);
            else if (idx == 8u) sig = (sinf(v->ph) * 0.58f + sinf(v->sub_ph * 2.0f) * 0.42f) * e;
            else sig = sinf(v->ph + sinf(v->ph * 1.5f) * 0.75f) * powf(v->env, 1.30f);

            float filtered = biquad_step(&v->bp, sig) * sp->gain;

            float pan_eff = clampf(v->pan * (0.35f + 0.65f * stereo_w), -0.98f, 0.98f);
            float pan_norm = clampf(0.50f + 0.46f * pan_eff, 0.02f, 0.98f);
            float g_l = cosf(pan_norm * (float)M_PI * 0.5f);
            float g_r = sinf(pan_norm * (float)M_PI * 0.5f);
            int itd = (int)lrintf(pan_eff * (float)sr * 0.0012f);

            uint32_t idx_l = (room_idx + room_len - (uint32_t)(itd > 0 ? itd : 0)) % room_len;
            uint32_t idx_r = (room_idx + room_len - (uint32_t)(itd < 0 ? -itd : 0)) % room_len;
            float ref_l = inst->room_l[idx_l];
            float ref_r = inst->room_r[idx_r];

            sum_l += (filtered * 0.78f + ref_l * 0.28f) * g_l;
            sum_r += (filtered * 0.78f + ref_r * 0.28f) * g_r;
        }

        uint32_t tap_el = (uint32_t)clampf((float)sr * (0.05f + 0.16f * space), 36.0f, (float)(room_len - 64u));
        uint32_t tap_er = (uint32_t)clampf((float)sr * (0.09f + 0.22f * space), 36.0f, (float)(room_len - 64u));
        uint32_t tap_ml = (uint32_t)clampf((float)sr * (0.35f + 0.60f * space), 80.0f, (float)(room_len - 64u));
        uint32_t tap_mr = (uint32_t)clampf((float)sr * (0.48f + 0.72f * space), 80.0f, (float)(room_len - 64u));
        uint32_t tap_ll = (uint32_t)clampf((float)sr * (0.95f + 1.25f * space), 120.0f, (float)(room_len - 64u));
        uint32_t tap_lr = (uint32_t)clampf((float)sr * (1.20f + 1.35f * space), 120.0f, (float)(room_len - 64u));

        float e_l = inst->room_l[(room_idx + room_len - tap_el) % room_len];
        float e_r = inst->room_r[(room_idx + room_len - tap_er) % room_len];
        float m_l = inst->room_l[(room_idx + room_len - tap_ml) % room_len];
        float m_r = inst->room_r[(room_idx + room_len - tap_mr) % room_len];
        float l_l = inst->room_l[(room_idx + room_len - tap_ll) % room_len];
        float l_r = inst->room_r[(room_idx + room_len - tap_lr) % room_len];

        float hall_l = e_l * 0.36f + m_l * 0.38f + l_l * 0.26f;
        float hall_r = e_r * 0.36f + m_r * 0.38f + l_r * 0.26f;

        float diff_a = clampf(GL_TWO_PI * (420.0f + 900.0f * shimmer) * inv_sr, 0.008f, 0.45f);
        inst->diff_lp_l += diff_a * (hall_l - inst->diff_lp_l);
        inst->diff_lp_r += diff_a * (hall_r - inst->diff_lp_r);

        float fb = clampf(0.28f + echo_dec * 0.52f * (0.40f + 0.60f * space), 0.0f, 0.76f);
        float wet = clampf(0.26f + space * 0.54f, 0.0f, 0.74f);
        float dry = 1.0f - 0.14f * wet;

        {
            float rl_in = sum_l * 0.58f + inst->diff_lp_r * fb * 0.65f + inst->diff_lp_l * fb * 0.35f;
            float rr_in = sum_r * 0.58f + inst->diff_lp_l * fb * 0.65f + inst->diff_lp_r * fb * 0.35f;
            float rdl = rl_in - inst->rm_dc_xl + dc_r * inst->rm_dc_yl;
            float rdr = rr_in - inst->rm_dc_xr + dc_r * inst->rm_dc_yr;
            inst->rm_dc_xl = rl_in; inst->rm_dc_yl = rdl;
            inst->rm_dc_xr = rr_in; inst->rm_dc_yr = rdr;
            inst->room_l[room_idx] = soft_clip(rdl, 0.90f);
            inst->room_r[room_idx] = soft_clip(rdr, 0.90f);
        }
        room_idx = (room_idx + 1u) % room_len;

        float mix_l = sum_l * dry + inst->diff_lp_l * wet;
        float mix_r = sum_r * dry + inst->diff_lp_r * wet;

        float lp_hz = clampf(1800.0f + shimmer * 4600.0f + frost_hz * 0.28f, 800.0f, 10500.0f);
        float lp_alpha = clampf((GL_TWO_PI * lp_hz) / ((float)sr + GL_TWO_PI * lp_hz), 0.02f, 0.85f);
        float hp_alpha = clampf(GL_TWO_PI * 20.0f * inv_sr, 0.0005f, 0.03f);

        inst->out_lp_l += lp_alpha * (mix_l - inst->out_lp_l);
        inst->out_lp_r += lp_alpha * (mix_r - inst->out_lp_r);

        inst->out_hp_l += hp_alpha * (inst->out_lp_l - inst->out_hp_l);
        inst->out_hp_r += hp_alpha * (inst->out_lp_r - inst->out_hp_r);

        float shaped_l = inst->out_lp_l - inst->out_hp_l * 0.35f;
        float shaped_r = inst->out_lp_r - inst->out_hp_r * 0.35f;

        float out_gain = (level <= 0.01f) ? 0.0f : (powf(level, 0.72f) * 2.10f);
        float pre_l = soft_clip(shaped_l * out_gain, 0.80f);
        float pre_r = soft_clip(shaped_r * out_gain, 0.80f);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;
        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;
        {
            float _ol = soft_clip(dc_l * 0.68f, 0.80f);
            float _or = soft_clip(dc_r_val * 0.68f, 0.80f);
            float _cl = _ol - inst->dc2_xl + dc_r * inst->dc2_yl; inst->dc2_xl = _ol; inst->dc2_yl = _cl;
            float _cr = _or - inst->dc2_xr + dc_r * inst->dc2_yr; inst->dc2_xr = _or; inst->dc2_yr = _cr;
            out_l[i] = _cl; out_r[i] = _cr;
        }
    }

    inst->room_idx = room_idx;
        {
        gl_inst_t* inst = (gl_inst_t*)instance;
        synaps_adda_cfg_t cfg = { 1.0f, 20.0f, 0.0f, 1.0f };
        double sr = (ctx->sample_rate > 1.0) ? ctx->sample_rate : ((inst->sr > 1.0) ? inst->sr : 48000.0);
        if (inst->adda_l.sr <= 1.0) synaps_adda_reset(&inst->adda_l, sr);
        if (inst->adda_r.sr <= 1.0) synaps_adda_reset(&inst->adda_r, sr);
        double sum_l = 0.0, sum_r = 0.0;
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            out_l[i] = synaps_adda_process_sample(&inst->adda_l, &cfg, out_l[i], 1.0f);
            out_r[i] = synaps_adda_process_sample(&inst->adda_r, &cfg, out_r[i], 1.0f);
            sum_l += out_l[i]; sum_r += out_r[i];
        }
        if (ctx->num_frames > 0) {
            float mean_l = (float)(sum_l / (double)ctx->num_frames);
            float mean_r = (float)(sum_r / (double)ctx->num_frames);
            for (uint32_t i = 0; i < ctx->num_frames; ++i) {
                out_l[i] -= mean_l * 0.5f;
                out_r[i] -= mean_r * 0.5f;
            }
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_gl_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    gl_create,
    gl_destroy,
    gl_reset,
    gl_set_sample_rate,
    gl_get_io_spec,
    gl_get_param_count,
    gl_get_param_info,
    gl_set_param,
    gl_get_param,
    gl_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_gl_api;
}
