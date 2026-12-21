#include "synaps_dsp.h"
#include "Drums/synthbassdrum.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    uint32_t max_block = 256;
    daisysp::SyntheticBassDrum engine;
    float params[4] = {0.85f, 0.35f, 0.45f, 0.55f};
    bool pending_trig = false;
    float pending_vel = 0.85f;
    float dc_x = 0.0f;
    float dc_y = 0.0f;
    float sr = 48000.0f;
};

namespace {

inline float sanitize(float x) {
    if (!std::isfinite(x)) return 0.0f;
    if (std::fabs(x) < 1e-18f) return 0.0f;
    if (x > 4.0f) return 4.0f;
    if (x < -4.0f) return -4.0f;
    return x;
}

void apply_params(synaps_dsp_instance_t *inst) {
    const float p1 = std::clamp(inst->params[1], 0.0f, 1.0f);
    const float p2 = std::clamp(inst->params[2], 0.0f, 1.0f);
    const float p3 = std::clamp(inst->params[3], 0.0f, 1.0f);
    inst->engine.SetSustain(false);
    inst->engine.SetAccent(inst->pending_vel);
    inst->engine.SetFreq(32.0f + p1 * 140.0f);
    inst->engine.SetTone(p2);
    inst->engine.SetDecay(p3);
    inst->engine.SetDirtiness(0.15f + 0.35f * p2);
    inst->engine.SetFmEnvelopeAmount(0.45f);
    inst->engine.SetFmEnvelopeDecay(0.30f + 0.35f * p3);
}

synaps_dsp_status_t drum_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t **out_instance
) {
    if (!out_instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = static_cast<synaps_dsp_instance_t *>(std::calloc(1, sizeof(synaps_dsp_instance_t)));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    inst->max_block   = (max_block_size > 0) ? max_block_size : 256;
    inst->params[0] = 0.85f;
    inst->params[1] = 0.35f;
    inst->params[2] = 0.45f;
    inst->params[3] = 0.55f;
    inst->engine.Init(static_cast<float>(inst->sample_rate));
    apply_params(inst);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

void drum_destroy(synaps_dsp_instance_t *instance) {
    std::free(instance);
}

synaps_dsp_status_t drum_reset(synaps_dsp_instance_t *instance, uint64_t seed) {
    (void)seed;
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->pending_trig = false;
    instance->pending_vel = 0.85f;
    instance->engine.Init(static_cast<float>(instance->sample_rate));
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t drum_set_sample_rate(
    synaps_dsp_instance_t *instance,
    double sample_rate,
    uint32_t max_block_size
) {
    if (!instance || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->sample_rate = sample_rate;
    instance->sr = static_cast<float>(sample_rate);
    instance->dc_x = 0.0f;
    instance->dc_y = 0.0f;
    if (max_block_size > 0) instance->max_block = max_block_size;
    instance->engine.Init(static_cast<float>(sample_rate));
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

void drum_get_io_spec(const synaps_dsp_instance_t *instance, synaps_dsp_io_spec_t *out_spec) {
    (void)instance;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
}

uint32_t drum_get_param_count(const synaps_dsp_instance_t *instance) {
    (void)instance;
    return 4u;
}

synaps_dsp_status_t drum_get_param_info(
    const synaps_dsp_instance_t *instance,
    uint32_t index,
    synaps_dsp_param_info_t *out_info
) {
    (void)instance;
    if (!out_info || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char *names[4] = {"gain", "freq", "tone", "decay"};
    static const float defs[4]  = {0.85f, 0.35f, 0.45f, 0.55f};
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->min_val = 0.0f;
    out_info->max_val = 1.0f;
    out_info->default_val = defs[index];
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", names[index]);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t drum_set_param(synaps_dsp_instance_t *instance, uint32_t index, float value) {
    if (!instance || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->params[index] = sanitize(value);
    apply_params(instance);
    return SYNAPS_DSP_OK;
}

float drum_get_param(const synaps_dsp_instance_t *instance, uint32_t index) {
    if (!instance || index >= 4u) return 0.0f;
    return instance->params[index];
}

synaps_dsp_status_t drum_process(synaps_dsp_instance_t *instance, const synaps_dsp_process_ctx_t *ctx) {
    if (!instance || !ctx || !ctx->audio_out || ctx->num_frames == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    const uint32_t n = ctx->num_frames;
    float *out_l = ctx->audio_out[0];
    float *out_r = ctx->audio_out[1] ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = instance->params[0];
    uint32_t ev_idx = 0;

    for (uint32_t i = 0; i < n; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset == i) {
            const auto &ev = ctx->events[ev_idx];
            if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
                const float vel = (ev.data2 > 0) ? (static_cast<float>(ev.data2) / 127.0f) : 0.85f;
                if (ev.data1 > 0 && ev.data1 < 128) {
                    const float freq = 440.0f * std::pow(2.0f, (static_cast<float>(ev.data1) - 69.0f) / 12.0f);
                    instance->engine.SetFreq(std::clamp(freq * 0.5f, 25.0f, 220.0f));
                }
                instance->pending_vel = std::clamp(vel, 0.1f, 1.0f);
                instance->engine.SetAccent(instance->pending_vel);
                instance->pending_trig = true;
            }
            ++ev_idx;
        }

        if (instance->pending_trig) {
            instance->engine.Trig();
            instance->pending_trig = false;
        }

        float s = instance->engine.Process(false);
        s = sanitize(std::tanh(s * gain * 1.10f));
        const float dc_sr = (instance->sr > 1000.0f) ? instance->sr : 48000.0f;
        const float dc_pole = std::exp(-6.28318530718f * 40.0f / dc_sr);
        const float dc_out = s - instance->dc_x + dc_pole * instance->dc_y;
        instance->dc_x = s;
        instance->dc_y = dc_out;
        s = sanitize(dc_out);
        out_l[i] = s;
        out_r[i] = s;
    }
    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t DRUM_API = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    drum_create,
    drum_destroy,
    drum_reset,
    drum_set_sample_rate,
    drum_get_io_spec,
    drum_get_param_count,
    drum_get_param_info,
    drum_set_param,
    drum_get_param,
    drum_process,
};

} // namespace

extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t *synaps_dsp_get_api(void) {
    return &DRUM_API;
}
