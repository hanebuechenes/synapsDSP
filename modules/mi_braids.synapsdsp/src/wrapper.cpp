#include "synaps_dsp.h"
#include "braids/macro_oscillator.h"
#include "braids/resources.h"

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
constexpr size_t kMaxBraidsBlock = 24u;
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    float params[kNumParams] = {0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    float mins[kNumParams] = {0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f};
    float maxs[kNumParams] = {1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 127.0000f, 1.0000f, 1.0000f, 1.0000f};
    float note_midi = 60.0f;
    float velocity = 0.8f;
    bool gate_on = false;
    bool strike_pending = false;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    braids::MacroOscillator osc{};
    bool osc_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static void ensure_osc_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->osc_inited) return;
    inst->osc.Init();
    inst->osc.set_shape(braids::MACRO_OSC_SHAPE_CSAW);
    inst->osc.set_pitch(60 * 128);
    inst->osc.set_parameters(16384, 16384);
    inst->osc_inited = true;
}

static void apply_event(synaps_dsp_instance_t *inst, const synaps_dsp_event_t &ev) {
    if (!inst) return;
    const auto t = ev.type;
    if (t == SYNAPS_DSP_EVENT_NOTE_ON) {
        inst->note_midi = std::clamp(static_cast<float>(ev.data1), 0.0f, 127.0f);
        const float vel = (static_cast<float>(ev.data2) > 1.0f)
            ? std::clamp(static_cast<float>(ev.data2) / 127.0f, 0.0f, 1.0f)
            : std::clamp(static_cast<float>(ev.data2), 0.0f, 1.0f);
        inst->velocity = (vel > 0.0f) ? vel : 0.8f;
        inst->gate_on = true;
        inst->strike_pending = true;
        inst->params[kIdxNote] = inst->note_midi;
        inst->params[kIdxGate] = 1.0f;
        inst->params[kIdxTrig] = 1.0f;
        inst->params[kIdxAccent] = inst->velocity;
    } else if (t == SYNAPS_DSP_EVENT_NOTE_OFF) {
        inst->gate_on = false;
        inst->params[kIdxGate] = 0.0f;
    } else if (t == SYNAPS_DSP_EVENT_GATE) {
        const float vel = (static_cast<float>(ev.data2) > 1.0f)
            ? std::clamp(static_cast<float>(ev.data2) / 127.0f, 0.0f, 1.0f)
            : (static_cast<float>(ev.data2) > 0.0f ? std::clamp(static_cast<float>(ev.data2), 0.0f, 1.0f) : 0.8f);
        inst->velocity = vel;
        inst->strike_pending = true;
        inst->params[kIdxTrig] = 1.0f;
    }
}

static synaps_dsp_status_t mi_braids_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_osc_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_braids_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_braids_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->strike_pending = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->osc_inited = false;
    ensure_osc_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_braids_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_braids_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_braids_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_braids_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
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

static synaps_dsp_status_t mi_braids_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->strike_pending = true;
    if (idx == static_cast<uint32_t>(kIdxAccent)) inst->velocity = std::clamp(v, 0.0f, 1.0f);
    return SYNAPS_DSP_OK;
}

static float mi_braids_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_braids_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_osc_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 1.4f;

    const int shape_idx = static_cast<int>(std::clamp(inst->params[4] * static_cast<float>(braids::MACRO_OSC_SHAPE_LAST - 1), 0.0f, static_cast<float>(braids::MACRO_OSC_SHAPE_LAST - 1)));
    inst->osc.set_shape(static_cast<braids::MacroOscillatorShape>(shape_idx));

    const float note = inst->note_midi + (inst->params[1] - 0.5f) * 24.0f;
    const int16_t pitch = static_cast<int16_t>(std::clamp(note * 128.0f, 0.0f, 16383.0f));
    inst->osc.set_pitch(pitch);

    const int16_t p1 = static_cast<int16_t>(std::clamp(inst->params[2], 0.0f, 1.0f) * 32767.0f);
    const int16_t p2 = static_cast<int16_t>(std::clamp(inst->params[3], 0.0f, 1.0f) * 32767.0f);
    inst->osc.set_parameters(p1, p2);

    uint32_t ev_idx = 0;
    uint32_t offset = 0;
    while (offset < ctx->num_frames) {
        const uint32_t chunk = std::min<uint32_t>(ctx->num_frames - offset, static_cast<uint32_t>(kMaxBraidsBlock));
        bool strike_now = false;
        for (uint32_t i = 0; i < chunk; ++i) {
            const uint32_t abs_frame = offset + i;
            while (ctx->events && ev_idx < ctx->num_events && static_cast<uint32_t>(ctx->events[ev_idx].sample_offset) <= abs_frame) {
                apply_event(inst, ctx->events[ev_idx]);
                ++ev_idx;
            }
            if (inst->strike_pending) {
                strike_now = true;
                inst->strike_pending = false;
            }
        }
        if (strike_now) {
            inst->osc.Strike();
        }

        uint8_t sync_buf[kMaxBraidsBlock]{};
        int16_t out_buf[kMaxBraidsBlock]{};
        inst->osc.Render(sync_buf, out_buf, chunk);

        for (uint32_t i = 0; i < chunk; ++i) {
            const float s = (static_cast<float>(out_buf[i]) / 32768.0f) * gain;
            const float y = dc_block(std::tanh(s), inst->dc_x1_l, inst->dc_y1_l, inst->sample_rate);
            out_l[offset + i] = y;
            out_r[offset + i] = dc_block(std::tanh(s), inst->dc_x1_r, inst->dc_y1_r, inst->sample_rate);
        }
        offset += chunk;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_braids_create, mi_braids_destroy, mi_braids_reset, mi_braids_set_sample_rate,
    mi_braids_get_io_spec, mi_braids_get_param_count, mi_braids_get_param_info,
    mi_braids_set_param, mi_braids_get_param, mi_braids_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
