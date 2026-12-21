#include "synaps_dsp.h"
#include "Filters/ladder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>


namespace {
inline float dc_block_sample(float x, float &x1, float &y1, double sample_rate, float cutoff_hz = 18.0f) {
    const float sr = (sample_rate > 0.0) ? static_cast<float>(sample_rate) : 48000.0f;
    const float r = std::exp(-6.28318530718f * cutoff_hz / sr);
    const float y = x - x1 + r * y1;
    x1 = x;
    y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    uint32_t max_block = 256;
    daisysp::LadderFilter filter;
    float params[4] = {0.80f, 0.30f, 0.55f, 0.45f}; /* gain, cutoff, res, env */
    float phase = 0.0f;
    float env = 0.0f;
    float note_freq = 55.0f;
    float dc_x1_l = 0.0f;
    float dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f;
    float dc_y1_r = 0.0f;
};

namespace {

inline float sanitize(float x) {
    if (!std::isfinite(x)) return 0.0f;
    if (x > 4.0f) return 4.0f;
    if (x < -4.0f) return -4.0f;
    return x;
}

void apply_params(synaps_dsp_instance_t *inst) {
    inst->filter.SetRes(0.05f + inst->params[2] * 0.90f);
    inst->filter.SetFilterMode(daisysp::LadderFilter::FilterMode::LP24);
}

synaps_dsp_status_t ladder_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t **out_instance
) {
    if (!out_instance) return SYNAPS_DSP_ERR_INVALID_ARG;

    auto *inst = static_cast<synaps_dsp_instance_t *>(std::calloc(1, sizeof(synaps_dsp_instance_t)));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    inst->max_block   = (max_block_size > 0) ? max_block_size : 256;
    inst->params[0] = 0.80f;
    inst->params[1] = 0.30f;
    inst->params[2] = 0.55f;
    inst->params[3] = 0.45f;
    inst->note_freq = 55.0f;

    inst->filter.Init(static_cast<float>(inst->sample_rate));
    apply_params(inst);

    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

void ladder_destroy(synaps_dsp_instance_t *instance) {
    std::free(instance);
}

synaps_dsp_status_t ladder_reset(synaps_dsp_instance_t *instance, uint64_t seed) {
    (void)seed;
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->phase = 0.0f;
    instance->env = 0.0f;
    instance->filter.Init(static_cast<float>(instance->sample_rate));
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t ladder_set_sample_rate(
    synaps_dsp_instance_t *instance,
    double sample_rate,
    uint32_t max_block_size
) {
    if (!instance || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->sample_rate = sample_rate;
    if (max_block_size > 0) instance->max_block = max_block_size;
    instance->filter.Init(static_cast<float>(sample_rate));
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

void ladder_get_io_spec(const synaps_dsp_instance_t *instance, synaps_dsp_io_spec_t *out_spec) {
    (void)instance;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 1;
    out_spec->audio_outputs = 2;
}

uint32_t ladder_get_param_count(const synaps_dsp_instance_t *instance) {
    (void)instance;
    return 4u;
}

synaps_dsp_status_t ladder_get_param_info(
    const synaps_dsp_instance_t *instance,
    uint32_t index,
    synaps_dsp_param_info_t *out_info
) {
    (void)instance;
    if (!out_info || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char *names[4] = {"gain", "cutoff", "res", "env"};
    static const float defs[4]  = {0.80f, 0.30f, 0.55f, 0.45f};
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->min_val = 0.0f;
    out_info->max_val = 1.0f;
    out_info->default_val = defs[index];
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", names[index]);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t ladder_set_param(synaps_dsp_instance_t *instance, uint32_t index, float value) {
    if (!instance || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->params[index] = sanitize(value);
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

float ladder_get_param(const synaps_dsp_instance_t *instance, uint32_t index) {
    if (!instance || index >= 4u) return 0.0f;
    return instance->params[index];
}

synaps_dsp_status_t ladder_process(synaps_dsp_instance_t *instance, const synaps_dsp_process_ctx_t *ctx) {
    if (!instance || !ctx || !ctx->audio_out || ctx->num_frames == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    const uint32_t n = ctx->num_frames;
    const float *in_l = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : nullptr;
    float *out_l = ctx->audio_out[0];
    float *out_r = ctx->audio_out[1] ? ctx->audio_out[1] : ctx->audio_out[0];

    const float sr = static_cast<float>(instance->sample_rate);
    const float gain = instance->params[0];
    const float base_cut = 80.0f + instance->params[1] * 4200.0f;
    const float env_amt = instance->params[3];
    const float env_decay = std::exp(-1.0f / (0.22f * sr));

    uint32_t ev_idx = 0;
    for (uint32_t i = 0; i < n; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset == i) {
            const auto &ev = ctx->events[ev_idx];
            if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
                float vel = (ev.data2 > 0) ? (static_cast<float>(ev.data2) / 127.0f) : 0.8f;
                if (ev.data1 > 0 && ev.data1 < 128) {
                    instance->note_freq = 440.0f * std::pow(2.0f, (static_cast<float>(ev.data1) - 69.0f) / 12.0f);
                }
                instance->env = vel;
            }
            ++ev_idx;
        }

        instance->phase += instance->note_freq / sr;
        if (instance->phase >= 1.0f) instance->phase -= std::floor(instance->phase);
        const float saw = 2.0f * instance->phase - 1.0f;
        const float sub = std::sin(2.0f * 3.14159265f * instance->phase * 0.5f) * 0.5f;
        const float src = in_l ? (sanitize(in_l[i]) + saw * 0.35f) : (saw * 0.7f + sub);

        const float cutoff = std::clamp(base_cut * (1.0f + instance->env * env_amt * 3.0f), 30.0f, sr * 0.45f);
        instance->filter.SetFreq(cutoff);
        instance->env *= env_decay;

        float s = instance->filter.Process(src);
        s = std::tanh(s * gain * 0.90f);
        s = sanitize(s);
        out_l[i] = dc_block_sample(s, instance->dc_x1_l, instance->dc_y1_l, instance->sample_rate);
        out_r[i] = dc_block_sample(s, instance->dc_x1_r, instance->dc_y1_r, instance->sample_rate);
    }

    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t LADDER_API = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ladder_create,
    ladder_destroy,
    ladder_reset,
    ladder_set_sample_rate,
    ladder_get_io_spec,
    ladder_get_param_count,
    ladder_get_param_info,
    ladder_set_param,
    ladder_get_param,
    ladder_process,
};

} // namespace

extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t *synaps_dsp_get_api(void) {
    return &LADDER_API;
}
