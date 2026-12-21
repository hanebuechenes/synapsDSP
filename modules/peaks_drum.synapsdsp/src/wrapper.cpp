#include "synaps_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    uint32_t max_block = 256;
    float params[4] = {0.80f, 0.35f, 0.50f, 0.40f}; /* gain, pitch, decay, snap */
    float phase = 0.0f;
    float pitch_env = 0.0f;
    float amp_env = 0.0f;
    float noise_env = 0.0f;
    float accent = 0.8f;
    uint32_t rng = 0x9E3779B9u;
};

namespace {

inline float sanitize(float x) {
    if (!std::isfinite(x)) return 0.0f;
    if (x > 4.0f) return 4.0f;
    if (x < -4.0f) return -4.0f;
    return x;
}

inline float next_noise(synaps_dsp_instance_t *inst) {
    uint32_t x = inst->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    inst->rng = x;
    return (static_cast<float>(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

synaps_dsp_status_t peaks_create(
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
    inst->params[1] = 0.35f;
    inst->params[2] = 0.50f;
    inst->params[3] = 0.40f;
    inst->rng = 0x13572468u;
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

void peaks_destroy(synaps_dsp_instance_t *instance) {
    std::free(instance);
}

synaps_dsp_status_t peaks_reset(synaps_dsp_instance_t *instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->phase = 0.0f;
    instance->pitch_env = 0.0f;
    instance->amp_env = 0.0f;
    instance->noise_env = 0.0f;
    instance->rng = static_cast<uint32_t>(seed ? seed : 0x13572468u);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t peaks_set_sample_rate(
    synaps_dsp_instance_t *instance,
    double sample_rate,
    uint32_t max_block_size
) {
    if (!instance || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->sample_rate = sample_rate;
    if (max_block_size > 0) instance->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

void peaks_get_io_spec(const synaps_dsp_instance_t *instance, synaps_dsp_io_spec_t *out_spec) {
    (void)instance;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
}

uint32_t peaks_get_param_count(const synaps_dsp_instance_t *instance) {
    (void)instance;
    return 4u;
}

synaps_dsp_status_t peaks_get_param_info(
    const synaps_dsp_instance_t *instance,
    uint32_t index,
    synaps_dsp_param_info_t *out_info
) {
    (void)instance;
    if (!out_info || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char *names[4] = {"gain", "pitch", "decay", "snap"};
    static const float defs[4]  = {0.80f, 0.35f, 0.50f, 0.40f};
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->min_val = 0.0f;
    out_info->max_val = 1.0f;
    out_info->default_val = defs[index];
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", names[index]);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t peaks_set_param(synaps_dsp_instance_t *instance, uint32_t index, float value) {
    if (!instance || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->params[index] = sanitize(value);
    return SYNAPS_DSP_OK;
}

float peaks_get_param(const synaps_dsp_instance_t *instance, uint32_t index) {
    if (!instance || index >= 4u) return 0.0f;
    return instance->params[index];
}

synaps_dsp_status_t peaks_process(synaps_dsp_instance_t *instance, const synaps_dsp_process_ctx_t *ctx) {
    if (!instance || !ctx || !ctx->audio_out || ctx->num_frames == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    const uint32_t n = ctx->num_frames;
    float *out_l = ctx->audio_out[0];
    float *out_r = ctx->audio_out[1] ? ctx->audio_out[1] : ctx->audio_out[0];

    const float sr = static_cast<float>(instance->sample_rate);
    const float gain = instance->params[0];
    const float base_freq = 45.0f + instance->params[1] * 320.0f;
    const float decay_sec = 0.04f + instance->params[2] * 0.90f;
    const float snap = instance->params[3];

    const float amp_coeff = std::exp(-1.0f / (decay_sec * sr));
    const float pitch_coeff = std::exp(-1.0f / (0.018f * sr));
    const float noise_coeff = std::exp(-1.0f / (0.012f * sr));

    uint32_t ev_idx = 0;
    for (uint32_t i = 0; i < n; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset == i) {
            const auto &ev = ctx->events[ev_idx];
            if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
                float vel = (ev.data2 > 0) ? (static_cast<float>(ev.data2) / 127.0f) : 0.8f;
                instance->accent = vel;
                instance->amp_env = vel;
                instance->pitch_env = 1.0f;
                instance->noise_env = vel * snap;
            }
            ++ev_idx;
        }

        const float freq = base_freq * (1.0f + instance->pitch_env * (1.5f + snap * 2.5f));
        instance->phase += freq / sr;
        if (instance->phase >= 1.0f) instance->phase -= std::floor(instance->phase);

        const float body = std::sin(2.0f * 3.14159265f * instance->phase) * instance->amp_env;
        const float click = next_noise(instance) * instance->noise_env;

        instance->amp_env *= amp_coeff;
        instance->pitch_env *= pitch_coeff;
        instance->noise_env *= noise_coeff;

        float s = std::tanh((body + click * 0.6f) * gain * 0.90f);
        s = sanitize(s);
        out_l[i] = s;
        out_r[i] = s;
    }

    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t PEAKS_API = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    peaks_create,
    peaks_destroy,
    peaks_reset,
    peaks_set_sample_rate,
    peaks_get_io_spec,
    peaks_get_param_count,
    peaks_get_param_info,
    peaks_set_param,
    peaks_get_param,
    peaks_process,
};

} // namespace

extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t *synaps_dsp_get_api(void) {
    return &PEAKS_API;
}
