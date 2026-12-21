#include "synaps_dsp.h"
#include "peaks/drums/fm_drum.h"
#include "peaks/gate_processor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace {

constexpr size_t kMaxChunk = 256;
constexpr float kInvInt16Max = 1.0f / 32768.0f;

inline float sanitize(float x) {
    if (!std::isfinite(x)) return 0.0f;
    if (std::fabs(x) < 1e-18f) return 0.0f;
    if (x > 4.0f) return 4.0f;
    if (x < -4.0f) return -4.0f;
    return x;
}

inline uint16_t clamp_u16(int v) {
    if (v < 0) return 0u;
    if (v > 65535) return 65535u;
    return static_cast<uint16_t>(v);
}

inline float dc_block(float x, float &x1, float &y1, double sample_rate, float cutoff_hz = 18.0f) {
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

    /* gain, frequency, fm_frequency, decay, fm_amount */
    float params[5] = {0.85f, 0.35f, 0.50f, 0.45f, 0.55f};

    bool gate_target = false;
    bool prev_gate_high = false;
    bool rising_pending = false;
    bool falling_pending = false;
    float accent = 0.75f;

    float dc_x1_l = 0.0f;
    float dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f;
    float dc_y1_r = 0.0f;

    peaks::FmDrum drum;
};

namespace {

void apply_drum_params(synaps_dsp_instance_t *inst) {
    const uint16_t freq = clamp_u16(static_cast<int>(std::clamp(inst->params[1], 0.0f, 1.0f) * 65535.0f));
    const uint16_t noise = clamp_u16(static_cast<int>(std::clamp(inst->params[2], 0.0f, 1.0f) * 65535.0f));
    const uint16_t decay = clamp_u16(static_cast<int>(std::clamp(inst->params[3], 0.0f, 1.0f) * 65535.0f));
    const uint16_t fm_amt = clamp_u16(static_cast<int>(std::clamp(inst->params[4], 0.0f, 1.0f) * 65535.0f));

    inst->drum.set_frequency(freq);
    inst->drum.set_noise(noise);
    inst->drum.set_decay(decay);
    inst->drum.set_fm_amount(fm_amt);
}

peaks::GateFlags step_gate_flags(synaps_dsp_instance_t *inst, bool &first_sub_flag) {
    uint8_t flags = peaks::GATE_FLAG_LOW;
    const bool high = inst->gate_target;

    if (first_sub_flag && inst->rising_pending) {
        flags = peaks::GATE_FLAG_RISING | peaks::GATE_FLAG_HIGH;
        inst->rising_pending = false;
        inst->prev_gate_high = true;
    } else if (first_sub_flag && inst->falling_pending) {
        flags = peaks::GATE_FLAG_FALLING;
        inst->falling_pending = false;
        inst->prev_gate_high = false;
    } else if (high) {
        flags = inst->prev_gate_high ? peaks::GATE_FLAG_HIGH : (peaks::GATE_FLAG_RISING | peaks::GATE_FLAG_HIGH);
        inst->prev_gate_high = true;
    } else {
        flags = inst->prev_gate_high ? peaks::GATE_FLAG_FALLING : peaks::GATE_FLAG_LOW;
        inst->prev_gate_high = false;
    }
    first_sub_flag = false;
    return static_cast<peaks::GateFlags>(flags);
}

synaps_dsp_status_t peaks_fm_create(
    double sample_rate,
    uint32_t max_block_size,
    synaps_dsp_instance_t **out_instance
) {
    if (!out_instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance_t();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    inst->max_block   = (max_block_size > 0) ? max_block_size : 256;
    inst->drum.Init();
    apply_drum_params(inst);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

void peaks_fm_destroy(synaps_dsp_instance_t *instance) {
    delete instance;
}

synaps_dsp_status_t peaks_fm_reset(synaps_dsp_instance_t *instance, uint64_t seed) {
    (void)seed;
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->gate_target = false;
    instance->prev_gate_high = false;
    instance->rising_pending = false;
    instance->falling_pending = false;
    instance->dc_x1_l = instance->dc_y1_l = 0.0f;
    instance->dc_x1_r = instance->dc_y1_r = 0.0f;
    instance->drum.Init();
    apply_drum_params(instance);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t peaks_fm_set_sample_rate(
    synaps_dsp_instance_t *instance,
    double sample_rate,
    uint32_t max_block_size
) {
    if (!instance || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->sample_rate = sample_rate;
    if (max_block_size > 0) instance->max_block = max_block_size;
    instance->dc_x1_l = instance->dc_y1_l = 0.0f;
    instance->dc_x1_r = instance->dc_y1_r = 0.0f;
    return SYNAPS_DSP_OK;
}

void peaks_fm_get_io_spec(const synaps_dsp_instance_t *instance, synaps_dsp_io_spec_t *out_spec) {
    (void)instance;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->max_block_size = kMaxChunk;
}

uint32_t peaks_fm_get_param_count(const synaps_dsp_instance_t *instance) {
    (void)instance;
    return 5u;
}

synaps_dsp_status_t peaks_fm_get_param_info(
    const synaps_dsp_instance_t *instance,
    uint32_t index,
    synaps_dsp_param_info_t *out_info
) {
    (void)instance;
    if (!out_info || index >= 5u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char *names[5] = {"gain", "frequency", "fm_frequency", "decay", "fm_amount"};
    static const float defs[5]  = {0.85f, 0.35f, 0.50f, 0.45f, 0.55f};
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->min_val = 0.0f;
    out_info->max_val = 1.0f;
    out_info->default_val = defs[index];
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", names[index]);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t peaks_fm_set_param(synaps_dsp_instance_t *instance, uint32_t index, float value) {
    if (!instance || index >= 5u) return SYNAPS_DSP_ERR_INVALID_ARG;
    instance->params[index] = sanitize(value);
    apply_drum_params(instance);
    return SYNAPS_DSP_OK;
}

float peaks_fm_get_param(const synaps_dsp_instance_t *instance, uint32_t index) {
    if (!instance || index >= 5u) return 0.0f;
    return instance->params[index];
}

synaps_dsp_status_t peaks_fm_process(synaps_dsp_instance_t *instance, const synaps_dsp_process_ctx_t *ctx) {
    if (!instance || !ctx || !ctx->audio_out || ctx->num_frames == 0) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    const uint32_t n = ctx->num_frames;
    float *out_l = ctx->audio_out[0];
    float *out_r = ctx->audio_out[1] ? ctx->audio_out[1] : ctx->audio_out[0];

    for (uint32_t ev_idx = 0; ctx->events && ev_idx < ctx->num_events; ++ev_idx) {
        const auto &ev = ctx->events[ev_idx];
        if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
            if (ev.data1 > 0 && ev.data1 < 128) {
                const float norm_pitch = std::clamp((static_cast<float>(ev.data1) - 24.0f) / 72.0f, 0.0f, 1.0f);
                instance->params[1] = norm_pitch;
            }
            instance->accent = (ev.data2 > 0) ? (static_cast<float>(ev.data2) / 127.0f) : 0.75f;
            instance->gate_target = true;
            instance->rising_pending = true;
        } else if (ev.type == SYNAPS_DSP_EVENT_NOTE_OFF) {
            instance->gate_target = false;
            instance->falling_pending = true;
        } else if (ev.type == SYNAPS_DSP_EVENT_GATE) {
            const bool next_high = (ev.value > 0.5f) || (ev.data1 != 0);
            if (next_high && !instance->gate_target) instance->rising_pending = true;
            if (!next_high && instance->gate_target) instance->falling_pending = true;
            instance->gate_target = next_high;
        }
    }

    apply_drum_params(instance);

    const float gain = std::clamp(instance->params[0], 0.0f, 2.0f) * (0.4f + 0.6f * instance->accent);
    std::array<peaks::GateFlags, kMaxChunk> gate_flags{};
    std::array<int16_t, kMaxChunk> pcm_buf{};

    uint32_t offset = 0;
    while (offset < n) {
        const uint32_t chunk = std::min(n - offset, static_cast<uint32_t>(kMaxChunk));
        bool first_sub_flag = true;
        for (uint32_t i = 0; i < chunk; ++i) {
            gate_flags[i] = step_gate_flags(instance, first_sub_flag);
        }
        pcm_buf.fill(0);
        instance->drum.Process(gate_flags.data(), pcm_buf.data(), chunk);

        for (uint32_t i = 0; i < chunk; ++i) {
            const float sample = sanitize(static_cast<float>(pcm_buf[i]) * kInvInt16Max * gain);
            const float l = dc_block(sample, instance->dc_x1_l, instance->dc_y1_l, instance->sample_rate);
            const float r = dc_block(sample, instance->dc_x1_r, instance->dc_y1_r, instance->sample_rate);
            out_l[offset + i] = sanitize(std::tanh(l));
            out_r[offset + i] = sanitize(std::tanh(r));
        }
        offset += chunk;
    }

    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t PEAKS_FM_DRUM_API = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    peaks_fm_create,
    peaks_fm_destroy,
    peaks_fm_reset,
    peaks_fm_set_sample_rate,
    peaks_fm_get_io_spec,
    peaks_fm_get_param_count,
    peaks_fm_get_param_info,
    peaks_fm_set_param,
    peaks_fm_get_param,
    peaks_fm_process,
};

} // namespace

extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t *synaps_dsp_get_api(void) {
    return &PEAKS_FM_DRUM_API;
}
