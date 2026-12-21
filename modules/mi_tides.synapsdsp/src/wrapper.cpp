#include "synaps_dsp.h"
#include "tides/generator.h"
#include "tides/resources.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace {
constexpr int kAudioInputs = 0;
constexpr int kAudioOutputs = 2;
constexpr uint32_t kNumParams = 11u;
constexpr int kIdxNote = 7;
constexpr int kIdxGate = 8;
constexpr int kIdxTrig = 9;
constexpr int kIdxAccent = 10;
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    float params[kNumParams] = {0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    float mins[kNumParams] = {0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f};
    float maxs[kNumParams] = {1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 127.0000f, 1.0000f, 1.0000f, 1.0000f};
    float note_midi = 60.0f;
    float velocity = 0.8f;
    bool gate_on = false;
    bool prev_gate = false;
    bool trig_pending = false;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    tides::Generator gen{};
    bool gen_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static void ensure_gen_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->gen_inited) return;
    inst->gen.Init();
    inst->gen.set_range(tides::GENERATOR_RANGE_HIGH);
    inst->gen.set_mode(tides::GENERATOR_MODE_LOOPING);
    inst->gen.set_pitch(60 << 7);
    inst->gen.set_shape(0);
    inst->gen.set_slope(0);
    inst->gen.set_smoothness(0);
    inst->gen_inited = true;
}

static void apply_event(synaps_dsp_instance_t *inst, const synaps_dsp_event_t &ev) {
    if (!inst) return;
    const auto t = ev.type;
    if (t == SYNAPS_DSP_EVENT_NOTE_ON) {
        inst->note_midi = std::clamp(static_cast<float>(ev.data1), 0.0f, 127.0f);
        inst->gate_on = true;
        inst->trig_pending = true;
        inst->params[kIdxNote] = inst->note_midi;
        inst->params[kIdxGate] = 1.0f;
        inst->params[kIdxTrig] = 1.0f;
    } else if (t == SYNAPS_DSP_EVENT_NOTE_OFF) {
        inst->gate_on = false;
        inst->params[kIdxGate] = 0.0f;
    } else if (t == SYNAPS_DSP_EVENT_GATE) {
        inst->trig_pending = true;
        inst->params[kIdxTrig] = 1.0f;
    }
}

static synaps_dsp_status_t mi_tides_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_gen_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_tides_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_tides_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->prev_gate = false;
    inst->trig_pending = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->gen_inited = false;
    ensure_gen_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_tides_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_tides_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_tides_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_tides_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
    static const char *names[kNumParams] = {"gain", "pitch", "timbre", "morph", "engine", "harmonics", "decay", "note_midi", "gate", "trig", "accent"};
    static const float defs[kNumParams] = {0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    if (!out || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    out->min_val = inst ? inst->mins[idx] : 0.0f;
    out->max_val = inst ? inst->maxs[idx] : 1.0f;
    out->default_val = defs[idx];
    std::snprintf(out->name, sizeof(out->name), "%s", names[idx]);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_tides_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->trig_pending = true;
    return SYNAPS_DSP_OK;
}

static float mi_tides_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_tides_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_gen_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 1.4f;

    const int mode_idx = static_cast<int>(std::clamp(inst->params[4] * 2.0f, 0.0f, 2.0f));
    inst->gen.set_mode(static_cast<tides::GeneratorMode>(mode_idx));
    inst->gen.set_range(tides::GENERATOR_RANGE_HIGH);

    const float note = inst->note_midi + (inst->params[1] - 0.5f) * 24.0f;
    const int16_t pitch = static_cast<int16_t>(std::clamp(note * 128.0f, 0.0f, 16383.0f));
    inst->gen.set_pitch(pitch);
    inst->gen.set_shape(static_cast<int16_t>((inst->params[2] * 2.0f - 1.0f) * 32767.0f));
    inst->gen.set_slope(static_cast<int16_t>((inst->params[3] * 2.0f - 1.0f) * 32767.0f));
    inst->gen.set_smoothness(static_cast<int16_t>((inst->params[6] * 2.0f - 1.0f) * 32767.0f));

    uint32_t ev_idx = 0;
    for (uint32_t i = 0; i < ctx->num_frames; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && static_cast<uint32_t>(ctx->events[ev_idx].sample_offset) <= i) {
            apply_event(inst, ctx->events[ev_idx]);
            ++ev_idx;
        }
        uint8_t control = 0;
        if (inst->trig_pending) {
            control |= tides::CONTROL_CLOCK | tides::CONTROL_CLOCK_RISING;
            inst->trig_pending = false;
        }
        if (inst->gate_on) {
            control |= tides::CONTROL_GATE;
            if (!inst->prev_gate) control |= tides::CONTROL_GATE_RISING;
        } else if (inst->prev_gate) {
            control |= tides::CONTROL_GATE_FALLING;
        }
        inst->prev_gate = inst->gate_on;

        const tides::GeneratorSample &sample = inst->gen.Process(control);
        if (inst->gen.writable_block()) {
            inst->gen.Process();
        }
        const float s = (static_cast<float>(sample.bipolar) / 32768.0f) * gain;
        out_l[i] = dc_block(std::tanh(s), inst->dc_x1_l, inst->dc_y1_l, inst->sample_rate);
        out_r[i] = dc_block(std::tanh(s), inst->dc_x1_r, inst->dc_y1_r, inst->sample_rate);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_tides_create, mi_tides_destroy, mi_tides_reset, mi_tides_set_sample_rate,
    mi_tides_get_io_spec, mi_tides_get_param_count, mi_tides_get_param_info,
    mi_tides_set_param, mi_tides_get_param, mi_tides_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
