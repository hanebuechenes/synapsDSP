#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define GL_TWO_PI 6.28318530717958647692f
#define GL_HALF_PI 1.57079632679489661923f
#define GL_DEFAULT_SEED 1337ULL
#define GL_SLICE_COUNT 8u
#define GL_MAX_RING_SEC 1.20f
#define GL_MAX_ECHO_SEC 1.50f

typedef enum gl_param_idx {
    PARAM_PITCH = 0,
    PARAM_CHAOS,
    PARAM_ENTANGLE,
    PARAM_GLITCH,
    PARAM_RATE,
    PARAM_TONE,
    PARAM_FM_DEPTH,
    PARAM_SLICE_LEN,
    PARAM_ECHO_FB,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} gl_param_idx_t;

typedef struct gl_slice {
    int active;
    uint32_t pos;
    uint32_t len;
    float rate;
    double read_pos;
    uint32_t start_pos;
    uint32_t stutter_len;
    float az;
    float el;
    float amp;
} gl_slice_t;

typedef struct gl_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float* ring_l;
    float* ring_r;
    uint32_t ring_len;
    uint32_t write_idx;

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    gl_slice_t slices[GL_SLICE_COUNT];

    float chaos_x;
    float chaos_y;
    float chaos_z;

    float ph_a;
    float ph_b;
    float ph_c;
    float ph_mod;

    float slice_timer;
    float next_slice_sec;
    float pulse_env;

    float lp_l;
    float lp_r;
    float echo_lp_l;
    float echo_lp_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;
} gl_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u,  "pitch",     "Pitch",     "Hz", "Core",   35.0f,  900.0f,   145.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u,  "chaos",     "Chaos",     "",   "Glitch", 0.0f,   1.0f,     0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "entangle",  "Entangle",  "",   "Glitch", 0.0f,   1.0f,     0.50f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "glitch",    "Glitch",    "",   "Glitch", 0.0f,   1.0f,     0.38f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "rate",      "Rate",      "",   "Slice",  0.0f,   1.0f,     0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "tone",      "Tone",      "",   "Filter", 0.0f,   1.0f,     0.58f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "fm_depth",  "FM Depth",  "",   "Core",   0.0f,   1.0f,     0.48f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u,  "slice_len", "Slice Len", "",   "Slice",  0.0f,   1.0f,     0.52f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "echo_fb",   "Echo FB",   "",   "Space",  0.0f,   1.0f,     0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "space",     "Space",     "",   "Space",  0.0f,   1.0f,     0.48f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",     "Level",     "",   "Output", 0.0f,   1.0f,     0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, GL_TWO_PI);
    if (x < 0.0f) x += GL_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    if (span <= 1e-6f) return sign * ceiling;
    return sign * (knee + span * (over / (over + span)));
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(gl_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(gl_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(gl_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static float read_interp(const float* buf, uint32_t len, double pos) {
    if (!buf || len <= 1u || !isfinite(pos)) return 0.0f;
    double dlen = (double)len;
    double w = fmod(pos, dlen);
    if (w < 0.0) w += dlen;
    uint32_t i0 = (uint32_t)floor(w) % len;
    uint32_t i1 = (i0 + 1u) % len;
    float frac = (float)(w - floor(w));
    return buf[i0] + frac * (buf[i1] - buf[i0]);
}

static void gl_spawn_slice(gl_inst_t* inst, float chaos_norm, float entangle_norm, float glitch_norm, float slice_len_norm) {
    uint32_t slot = 0u;
    int found = 0;
    for (uint32_t s = 0u; s < GL_SLICE_COUNT; ++s) {
        if (!inst->slices[s].active) {
            slot = s;
            found = 1;
            break;
        }
    }
    if (!found) {
        slot = (uint32_t)(rng01(inst) * (float)GL_SLICE_COUNT) % GL_SLICE_COUNT;
    }

    gl_slice_t* sl = &inst->slices[slot];
    sl->active = 1;
    sl->pos = 0u;

    float dur_sec = rng_range(inst, 0.030f, 0.24f) *
                    (0.55f + slice_len_norm * 1.15f) *
                    (1.15f - glitch_norm * 0.35f);
    uint32_t max_sl = (inst->ring_len > 256u) ? (uint32_t)((float)inst->ring_len * 0.6f) : 256u;
    uint32_t raw_len = (uint32_t)(dur_sec * (float)inst->sr);
    if (raw_len < 220u) raw_len = 220u;
    if (raw_len > max_sl) raw_len = max_sl;
    sl->len = raw_len;

    if (rng01(inst) < (0.45f + 0.45f * glitch_norm)) {
        sl->stutter_len = (uint32_t)rng_range(inst, 140.0f, 900.0f);
    } else {
        sl->stutter_len = 0u;
    }

    static const float pitch_steps[8] = { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f };
    uint32_t p_idx = (uint32_t)(rng01(inst) * 8.0f) & 7u;
    float ratio = pitch_steps[p_idx] * (1.0f + rng_signed(inst) * (0.02f + 0.08f * chaos_norm));
    int reverse = (rng01(inst) < (0.28f + 0.35f * entangle_norm)) ? 1 : 0;
    sl->rate = clampf(ratio * (reverse ? -1.0f : 1.0f), -2.5f, 2.5f);

    uint32_t max_back = (inst->ring_len > 240u) ? (inst->ring_len - 240u) : 240u;
    uint32_t back_off = 120u + ((uint32_t)(rng01(inst) * (float)max_back) % (max_back > 0u ? max_back : 1u));
    sl->start_pos = (inst->write_idx + inst->ring_len - back_off) % inst->ring_len;
    sl->read_pos = (double)sl->start_pos;

    sl->az = clampf(rng_signed(inst) * (0.45f + 0.55f * entangle_norm), -1.0f, 1.0f);
    sl->el = rng_signed(inst) * 0.85f;
    sl->amp = clampf((0.24f + 0.28f * glitch_norm + 0.16f * inst->pulse_env) * rng_range(inst, 0.75f, 1.15f), 0.15f, 0.62f);
}

static void gl_trigger_pulse(gl_inst_t* inst, float strength) {
    float s = clampf(strength, 0.2f, 1.25f);
    inst->pulse_env = clampf(fmaxf(inst->pulse_env * 0.4f, s), 0.2f, 1.0f);
    inst->chaos_x = clampf(inst->chaos_x + rng_signed(inst) * 0.4f, -2.5f, 2.5f);
    inst->chaos_y = clampf(inst->chaos_y + rng_signed(inst) * 0.4f, -2.5f, 2.5f);
    inst->chaos_z = clampf(inst->chaos_z + rng_signed(inst) * 0.3f, -1.0f, 3.5f);
    for (uint32_t k = 0u; k < 2u; ++k) {
        gl_spawn_slice(inst,
                       inst->params[PARAM_CHAOS],
                       inst->params[PARAM_ENTANGLE],
                       inst->params[PARAM_GLITCH],
                       inst->params[PARAM_SLICE_LEN]);
    }
    inst->next_slice_sec = rng_range(inst, 0.05f, 0.25f);
}

static synaps_dsp_status_t gl_realloc_buffers(gl_inst_t* inst, double sr) {
    uint32_t r_len = (uint32_t)(sr * (double)GL_MAX_RING_SEC) + 128u;
    if (r_len < 16384u) r_len = 16384u;

    uint32_t e_len = (uint32_t)(sr * (double)GL_MAX_ECHO_SEC) + 128u;
    if (e_len < 24576u) e_len = 24576u;

    float* rl = (float*)calloc((size_t)r_len, sizeof(float));
    float* rr = (float*)calloc((size_t)r_len, sizeof(float));
    float* el = (float*)calloc((size_t)e_len, sizeof(float));
    float* er = (float*)calloc((size_t)e_len, sizeof(float));
    if (!rl || !rr || !el || !er) {
        free(rl);
        free(rr);
        free(el);
        free(er);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->ring_l);
    free(inst->ring_r);
    free(inst->echo_l);
    free(inst->echo_r);
    inst->ring_l = rl;
    inst->ring_r = rr;
    inst->ring_len = r_len;
    inst->write_idx = 0u;

    inst->echo_l = el;
    inst->echo_r = er;
    inst->echo_len = e_len;
    inst->echo_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void gl_reset_state(gl_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : GL_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->write_idx = 0u;
    inst->echo_idx = 0u;
    if (inst->ring_len > 0u) {
        if (inst->ring_l) memset(inst->ring_l, 0, (size_t)inst->ring_len * sizeof(float));
        if (inst->ring_r) memset(inst->ring_r, 0, (size_t)inst->ring_len * sizeof(float));
    }
    if (inst->echo_len > 0u) {
        if (inst->echo_l) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
        if (inst->echo_r) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }

    for (uint32_t s = 0u; s < GL_SLICE_COUNT; ++s) {
        memset(&inst->slices[s], 0, sizeof(gl_slice_t));
        inst->slices[s].len = 1024u;
        inst->slices[s].rate = 1.0f;
        inst->slices[s].amp = 0.32f;
    }

    inst->chaos_x = 0.14f;
    inst->chaos_y = -0.18f;
    inst->chaos_z = 0.10f;

    inst->ph_a = wrap_two_pi(rng_range(inst, 0.0f, GL_TWO_PI));
    inst->ph_b = wrap_two_pi(rng_range(inst, 0.0f, GL_TWO_PI));
    inst->ph_c = wrap_two_pi(rng_range(inst, 0.0f, GL_TWO_PI));
    inst->ph_mod = wrap_two_pi(rng_range(inst, 0.0f, GL_TWO_PI));

    inst->slice_timer = 0.0f;
    inst->next_slice_sec = 0.09f;
    inst->pulse_env = 0.65f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->echo_lp_l = 0.0f;
    inst->echo_lp_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    gl_trigger_pulse(inst, 0.85f);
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

    if (gl_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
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
    free(inst->ring_l);
    free(inst->ring_r);
    free(inst->echo_l);
    free(inst->echo_r);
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
    if (gl_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    gl_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void gl_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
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

static synaps_dsp_status_t gl_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    gl_inst_t* inst = (gl_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float gl_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const gl_inst_t* inst = (const gl_inst_t*)instance;
    return inst->params[index];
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

    uint32_t ring_len = inst->ring_len;
    uint32_t echo_len = inst->echo_len;
    float max_tap = (float)(echo_len - 32u);
    float smooth_coeff = clampf(GL_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float pulse_decay = expf(-inv_sr / 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->pulse_env < 0.25f) {
            gl_trigger_pulse(inst, 0.90f);
        }

        float pitch_hz     = clampf(inst->smooth[PARAM_PITCH] * powf(2.0f, clampf(cv0 * 0.25f, -0.5f, 0.5f)), 35.0f, 900.0f);
        float chaos_norm   = clampf(inst->smooth[PARAM_CHAOS]     + cv1 * 0.15f, 0.0f, 1.0f);
        float entangle_n   = clampf(inst->smooth[PARAM_ENTANGLE]  + cv2 * 0.15f, 0.0f, 1.0f);
        float glitch_norm  = clampf(inst->smooth[PARAM_GLITCH]    + cv2 * 0.15f, 0.0f, 1.0f);
        float rate_norm    = clampf(inst->smooth[PARAM_RATE]      + cv1 * 0.15f, 0.0f, 1.0f);
        float tone_norm    = clampf(inst->smooth[PARAM_TONE]      + cv0 * 0.10f, 0.0f, 1.0f);
        float fm_depth_n   = clampf(inst->smooth[PARAM_FM_DEPTH]  + cv2 * 0.10f, 0.0f, 1.0f);
        float slice_len_n  = clampf(inst->smooth[PARAM_SLICE_LEN] + cv1 * 0.10f, 0.0f, 1.0f);
        float echo_fb_n    = clampf(inst->smooth[PARAM_ECHO_FB]   + cv3 * 0.10f, 0.0f, 1.0f);
        float space_norm   = clampf(inst->smooth[PARAM_SPACE]     + cv3 * 0.15f, 0.0f, 1.0f);
        float level_norm   = clampf(inst->smooth[PARAM_LEVEL]     + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float dt_chaos = (0.002f + 0.012f * chaos_norm) * inv_sr * 60.0f;
        float dx = 10.0f * (inst->chaos_y - inst->chaos_x);
        float dy = inst->chaos_x * (18.0f - inst->chaos_z) - inst->chaos_y;
        float dz = inst->chaos_x * inst->chaos_y - 2.66f * inst->chaos_z;
        inst->chaos_x = clampf(inst->chaos_x + dx * dt_chaos * 0.01f, -2.5f, 2.5f);
        inst->chaos_y = clampf(inst->chaos_y + dy * dt_chaos * 0.01f, -2.5f, 2.5f);
        inst->chaos_z = clampf(inst->chaos_z + dz * dt_chaos * 0.01f, -1.0f, 3.5f);

        float slice_rate = 0.5f + powf(rate_norm, 1.05f) * 6.5f;
        inst->slice_timer += inv_sr * slice_rate;
        if (inst->slice_timer >= inst->next_slice_sec) {
            inst->slice_timer = 0.0f;
            uint32_t count = (rng01(inst) < (0.25f + 0.5f * glitch_norm)) ? 2u : 1u;
            for (uint32_t c = 0u; c < count; ++c) {
                gl_spawn_slice(inst, chaos_norm, entangle_n, glitch_norm, slice_len_n);
            }
            inst->next_slice_sec = rng_range(inst, 0.06f, 0.38f) / (0.6f + rate_norm * 1.1f);
        }

        inst->pulse_env *= pulse_decay;
        if (fabsf(inst->pulse_env) < 1e-12f) inst->pulse_env = 0.0f;

        float f_a   = clampf(pitch_hz * (1.0f + inst->chaos_x * 0.02f * chaos_norm), 35.0f, 2400.0f);
        float f_b   = clampf(pitch_hz * (1.5f + inst->chaos_y * 0.03f * entangle_n), 50.0f, 3600.0f);
        float f_c   = clampf(pitch_hz * 2.0f, 70.0f, 4400.0f);
        float f_mod = clampf(pitch_hz * (3.0f + glitch_norm * 2.0f), 100.0f, 5200.0f);

        inst->ph_a   = wrap_two_pi(inst->ph_a   + GL_TWO_PI * f_a   * inv_sr);
        inst->ph_b   = wrap_two_pi(inst->ph_b   + GL_TWO_PI * f_b   * inv_sr);
        inst->ph_c   = wrap_two_pi(inst->ph_c   + GL_TWO_PI * f_c   * inv_sr);
        inst->ph_mod = wrap_two_pi(inst->ph_mod + GL_TWO_PI * f_mod * inv_sr);

        float mod_sig = sinf(inst->ph_mod) * (0.15f + 0.75f * fm_depth_n + 0.35f * glitch_norm);
        float v_a = sinf(inst->ph_a + mod_sig) * 0.45f + sinf(inst->ph_a * 2.0f) * (0.18f + 0.22f * entangle_n);
        float v_b = sinf(inst->ph_b + sinf(inst->ph_c) * 0.35f * chaos_norm) * 0.35f;
        float v_c = sinf(inst->ph_c) * (0.16f + 0.22f * glitch_norm);

        float s_in = soft_clip((v_a + v_b + v_c) * 0.48f, 0.74f);
        inst->ring_l[inst->write_idx] = s_in;
        inst->ring_r[inst->write_idx] = s_in;

        float slice_l = 0.0f;
        float slice_r = 0.0f;

        for (uint32_t s = 0u; s < GL_SLICE_COUNT; ++s) {
            gl_slice_t* sl = &inst->slices[s];
            if (!sl->active) continue;

            float t = (sl->len > 0u) ? ((float)sl->pos / (float)sl->len) : 1.0f;
            if (t >= 1.0f) {
                sl->active = 0;
                continue;
            }

            float win = 0.5f - 0.5f * cosf(GL_TWO_PI * t);
            float sample_val = read_interp(inst->ring_l, ring_len, sl->read_pos) * win * sl->amp;

            float pan = clampf(0.5f + 0.44f * sl->az, 0.04f, 0.96f);
            int itd = (int)llroundf(sl->az * (float)sr * 0.0008f);
            uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
            uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
            uint32_t idx_l = (inst->write_idx + ring_len - (off_l % ring_len)) % ring_len;
            uint32_t idx_r = (inst->write_idx + ring_len - (off_r % ring_len)) % ring_len;
            float spatial_tail_l = inst->ring_l[idx_l] * win * sl->amp * 0.25f;
            float spatial_tail_r = inst->ring_l[idx_r] * win * sl->amp * 0.25f;

            float elev_scale = 1.0f + sl->el * 0.12f;
            slice_l += (sample_val + spatial_tail_l) * cosf(pan * GL_HALF_PI) * elev_scale;
            slice_r += (sample_val + spatial_tail_r) * sinf(pan * GL_HALF_PI) * (2.0f - elev_scale);

            sl->read_pos += (double)sl->rate;
            if (sl->stutter_len > 0u && sl->pos > 0u && (sl->pos % sl->stutter_len) == 0u) {
                sl->read_pos = (double)sl->start_pos;
            }
            sl->pos += 1u;
        }

        inst->write_idx = (inst->write_idx + 1u) % ring_len;

        float base_mix = s_in * (0.48f - 0.28f * glitch_norm);
        float mix_in_l = soft_clip(base_mix + slice_l * (0.75f + 0.55f * glitch_norm), 0.76f);
        float mix_in_r = soft_clip(base_mix + slice_r * (0.75f + 0.55f * glitch_norm), 0.76f);

        float lp_hz = clampf(650.0f + tone_norm * 7200.0f + inst->pulse_env * 1400.0f, 320.0f, 10500.0f);
        float lp_alpha = clampf((GL_TWO_PI * lp_hz) / ((float)sr + GL_TWO_PI * lp_hz), 0.02f, 0.88f);

        inst->lp_l += lp_alpha * (mix_in_l - inst->lp_l);
        inst->lp_r += lp_alpha * (mix_in_r - inst->lp_r);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.04f + 0.36f * space_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.075f + 0.48f * space_norm), 24.0f, max_tap);
        float fb = clampf(0.10f + space_norm * 0.24f + 0.32f * echo_fb_n, 0.0f, 0.64f);
        float wet = clampf(0.16f + space_norm * 0.52f, 0.0f, 0.60f);
        float dry = 1.0f - 0.15f * wet;

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        inst->echo_lp_l += 0.28f * (d_l - inst->echo_lp_l);
        inst->echo_lp_r += 0.28f * (d_r - inst->echo_lp_r);

        inst->echo_l[inst->echo_idx] = soft_clip(inst->lp_l * 0.48f + (0.72f * inst->echo_lp_l + 0.28f * inst->echo_lp_r) * fb, 0.72f);
        inst->echo_r[inst->echo_idx] = soft_clip(inst->lp_r * 0.48f + (0.72f * inst->echo_lp_r + 0.28f * inst->echo_lp_l) * fb, 0.72f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float inv_sr = 1.0f / (float)sr;
        float dc_r = expf(-GL_TWO_PI * 20.0f * inv_sr);

        float in_dc_l = inst->lp_l * dry + inst->echo_lp_l * wet;
        float dc_l = in_dc_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = in_dc_l;
        inst->dc_y_l = dc_l;

        float in_dc_r = inst->lp_r * dry + inst->echo_lp_r * wet;
        float dc_r_val = in_dc_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = in_dc_r;
        inst->dc_y_r = dc_r_val;

        float gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.65f;
        out_l[i] = soft_clip(dc_l * gain, 0.90f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.90f);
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
