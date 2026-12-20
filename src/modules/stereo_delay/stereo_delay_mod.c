#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define SDELAY_DEFAULT_SEED 1337ULL
#define SDELAY_TWO_PI 6.28318530717958647692f
#define SDELAY_MAX_SR 192000.0
#define SDELAY_MAX_SEC 2.5
#define SDELAY_BUF_LEN ((size_t)(SDELAY_MAX_SR * SDELAY_MAX_SEC) + 8u)

typedef enum sdelay_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_COUNT
} sdelay_param_idx_t;

typedef struct sdelay_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float* buf_l;
    float* buf_r;
    size_t buf_len;
    size_t write_idx;

    float fb_l;
    float fb_r;
    float lp_l;
    float lp_r;
    float hp_l;
    float hp_r;
    float lfo_phase;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} sdelay_inst_t;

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

static float det_unit_float(const sdelay_inst_t* inst, uint64_t stream_tag) {
    uint64_t s = inst->seed
               ^ (stream_tag * 0xd6e8feb86659fd93ULL)
               ^ (inst->sample_counter * 0xa5a3564e27f8862dULL);
    uint64_t r = splitmix64_next(&s);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float tap_read_linear(const float* buf, size_t buf_len, size_t write_idx, double delay_samples) {
    double max_d = (double)(buf_len - 4u);
    if (delay_samples < 1.0) delay_samples = 1.0;
    if (delay_samples > max_d) delay_samples = max_d;

    double pos = (double)write_idx - delay_samples;
    while (pos < 0.0) {
        pos += (double)buf_len;
    }
    while (pos >= (double)buf_len) {
        pos -= (double)buf_len;
    }

    size_t i0 = (size_t)pos;
    size_t i1 = i0 + 1u;
    if (i1 >= buf_len) i1 = 0u;
    float frac = (float)(pos - (double)i0);
    return buf[i0] + (buf[i1] - buf[i0]) * frac;
}

static void sdelay_reset_state(sdelay_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : SDELAY_DEFAULT_SEED;
    inst->sample_counter = 0ULL;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    if (inst->buf_l && inst->buf_r && inst->buf_len > 0u) {
        for (size_t n = 0u; n < inst->buf_len; ++n) {
            inst->buf_l[n] = 0.0f;
            inst->buf_r[n] = 0.0f;
        }
    }
    inst->write_idx = 0u;
    inst->fb_l = 0.0f;
    inst->fb_r = 0.0f;
    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->hp_l = 0.0f;
    inst->hp_r = 0.0f;
    inst->lfo_phase = det_unit_float(inst, 7ULL);

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static synaps_dsp_status_t sdelay_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdelay_inst_t* inst = (sdelay_inst_t*)calloc(1, sizeof(sdelay_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->buf_len = SDELAY_BUF_LEN;
    inst->buf_l = (float*)calloc(inst->buf_len, sizeof(float));
    inst->buf_r = (float*)calloc(inst->buf_len, sizeof(float));
    if (!inst->buf_l || !inst->buf_r) {
        free(inst->buf_l);
        free(inst->buf_r);
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    sdelay_reset_state(inst, SDELAY_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void sdelay_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    sdelay_inst_t* inst = (sdelay_inst_t*)instance;
    free(inst->buf_l);
    free(inst->buf_r);
    free(inst);
}

static synaps_dsp_status_t sdelay_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sdelay_reset_state((sdelay_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sdelay_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdelay_inst_t* inst = (sdelay_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void sdelay_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const sdelay_inst_t* inst = (const sdelay_inst_t*)instance;
    out_spec->audio_inputs = 2u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t sdelay_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t sdelay_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sdelay_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdelay_inst_t* inst = (sdelay_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float sdelay_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const sdelay_inst_t* inst = (const sdelay_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t sdelay_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                sdelay_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                sdelay_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                sdelay_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    sdelay_inst_t* inst = (sdelay_inst_t*)instance;
    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    float inv_sr = (float)(1.0 / sr);
    float smooth_coeff = 1.0f - expf(-inv_sr / 0.02f);

    const float* in_l = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* in_r = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : in_l;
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

        float mod_hz    = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_hz), 28.0f, 420.0f);
        float rate_n = clampf(inst->smooth[PARAM_RATE] + 0.30f * mod_rate, 0.0f, 1.0f);
        float timb_n = clampf(inst->smooth[PARAM_TIMBRE] + 0.30f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.30f * mod_space, 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(level_norm, 0.72f) * 1.20f;

        float x_l = in_l ? clampf(in_l[i], -4.0f, 4.0f) : 0.0f;
        float x_r = in_r ? clampf(in_r[i], -4.0f, 4.0f) : x_l;

        inst->lfo_phase = wrap01f(inst->lfo_phase + (0.08f + 1.60f * rate_n) * inv_sr);
        float lfo_s = sinf(inst->lfo_phase * SDELAY_TWO_PI);
        float lfo_c = cosf(inst->lfo_phase * SDELAY_TWO_PI);

        float base_delay_sec = clampf(0.045f + 0.420f * (1.0f - rate_n) + (65.0f - hz) * 0.0005f, 0.015f, 0.850f);
        float ratio_r = 1.0f + 0.35f * space_n + 0.02f * lfo_c;

        double d_samp_l = (double)base_delay_sec * sr * (1.0 + 0.015 * (double)lfo_s);
        double d_samp_r = (double)(base_delay_sec * ratio_r) * sr * (1.0 - 0.015 * (double)lfo_c);

        float tap_l = tap_read_linear(inst->buf_l, inst->buf_len, inst->write_idx, d_samp_l);
        float tap_r = tap_read_linear(inst->buf_r, inst->buf_len, inst->write_idx, d_samp_r);

        float lp_cutoff = 1600.0f + 7400.0f * timb_n;
        float hp_cutoff = 60.0f + 420.0f * (1.0f - timb_n);
        float lp_a = 1.0f - expf(-SDELAY_TWO_PI * lp_cutoff * inv_sr);
        float hp_a = 1.0f - expf(-SDELAY_TWO_PI * hp_cutoff * inv_sr);

        inst->lp_l += (tap_l - inst->lp_l) * lp_a;
        inst->lp_r += (tap_r - inst->lp_r) * lp_a;
        inst->hp_l += (inst->lp_l - inst->hp_l) * hp_a;
        inst->hp_r += (inst->lp_r - inst->hp_r) * hp_a;

        float filt_l = inst->lp_l - inst->hp_l;
        float filt_r = inst->lp_r - inst->hp_r;

        float fb_amt = 0.18f + 0.54f * timb_n;
        float cross_amt = 0.12f + 0.48f * space_n;

        float next_fb_l = tanhf(filt_l * fb_amt + filt_r * cross_amt * 0.5f);
        float next_fb_r = tanhf(filt_r * fb_amt + filt_l * cross_amt * 0.5f);

        inst->buf_l[inst->write_idx] = tanhf(x_l + next_fb_l);
        inst->buf_r[inst->write_idx] = tanhf(x_r + next_fb_r);

        inst->write_idx += 1u;
        if (inst->write_idx >= inst->buf_len) {
            inst->write_idx = 0u;
        }

        float wet_l = filt_l * (1.0f - 0.25f * cross_amt) + filt_r * (0.25f * cross_amt);
        float wet_r = filt_r * (1.0f - 0.25f * cross_amt) + filt_l * (0.25f * cross_amt);

        float mix_l = x_l * (1.0f - 0.45f * space_n) + wet_l * (0.35f + 0.55f * space_n);
        float mix_r = x_r * (1.0f - 0.45f * space_n) + wet_r * (0.35f + 0.55f * space_n);

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.50f + 1.10f * space_n);

        float pre_l = mid + side;
        float pre_r = mid - side;

        float dc_r = expf(-SDELAY_TWO_PI * 20.0f * inv_sr);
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
    sdelay_create,
    sdelay_destroy,
    sdelay_reset,
    sdelay_set_sample_rate,
    sdelay_get_io_spec,
    sdelay_get_param_count,
    sdelay_get_param_info,
    sdelay_set_param,
    sdelay_get_param,
    sdelay_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
