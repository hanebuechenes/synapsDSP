#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include "synaps_dsp.h"

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    float phase;
    float dc_x1;
    float dc_y1;
    float gain;
};

static inline float sanitize_f(float x) {
    return isfinite(x) ? x : 0.0f;
}

static synaps_dsp_status_t port_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t** out_inst
) {
    if (!out_inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* st = (synaps_dsp_instance_t*)calloc(1, sizeof(*st));
    if (!st) return SYNAPS_DSP_ERR_ALLOC;
    st->sr = sample_rate > 0.0 ? sample_rate : 48000.0;
    st->max_block_size = max_block_size > 0u ? max_block_size : 256u;
    st->seed = 1ULL;
    st->gain = 0.5f;
    *out_inst = st;
    return SYNAPS_DSP_OK;
}

static void port_destroy(synaps_dsp_instance_t* st) {
    free(st);
}

static synaps_dsp_status_t port_reset(synaps_dsp_instance_t* st, uint64_t seed) {
    if (!st) return SYNAPS_DSP_ERR_INVALID_ARG;
    st->seed = seed ? seed : st->seed;
    st->phase = 0.0f;
    st->dc_x1 = 0.0f;
    st->dc_y1 = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t port_set_param(synaps_dsp_instance_t* st, uint32_t index, float value) {
    if (!st) return SYNAPS_DSP_ERR_INVALID_ARG;
    value = sanitize_f(value);
    if (index == 0) {
        st->gain = fmaxf(0.0f, fminf(1.0f, value));
    }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t port_process(synaps_dsp_instance_t* st, const synaps_dsp_process_ctx_t* ctx) {
    if (!st || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;

    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : st->sr;
    float* out_l = ctx->audio_out[0];
    float* out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : out_l;

    for (uint32_t i = 0; i < ctx->num_frames; ++i) {
        float s = sinf(st->phase * 6.2831853f) * st->gain;
        st->phase += (float)(110.0 / sr);
        if (st->phase >= 1.0f) st->phase -= 1.0f;

        float hp = s - st->dc_x1 + 0.995f * st->dc_y1;
        st->dc_x1 = s;
        st->dc_y1 = hp;
        hp = sanitize_f(hp);

        if (out_l) out_l[i] = hp;
        if (out_r && out_r != out_l) out_r[i] = hp;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    .create = port_create,
    .destroy = port_destroy,
    .reset = port_reset,
    .set_param = port_set_param,
    .process = port_process,
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
