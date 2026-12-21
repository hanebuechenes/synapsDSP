#include "synaps_dsp.h"
#include "elements/dsp/part.h"
#include "elements/dsp/dsp.h"
#include "elements/resources.h"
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
    double phase = 0.0;
    float env = 0.0f;
    bool gate_on = false;
    float note_midi = 60.0f;
    float velocity = 0.8f;
    elements::Part *part = nullptr;
    uint16_t *reverb_buffer = nullptr;
    bool part_ready = false;
    alignas(16) float aux_out[1024]{};
    alignas(16) float main_out[1024]{};
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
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
        inst->env = std::max(inst->env, inst->velocity);
        if (kIdxNote >= 0) inst->params[kIdxNote] = inst->note_midi;
        if (kIdxGate >= 0) inst->params[kIdxGate] = 1.0f;
        if (kIdxTrig >= 0) inst->params[kIdxTrig] = 1.0f;
        if (kIdxAccent >= 0) inst->params[kIdxAccent] = inst->velocity;
    } else if (t == SYNAPS_DSP_EVENT_NOTE_OFF) {
        inst->gate_on = false;
        if (kIdxGate >= 0) inst->params[kIdxGate] = 0.0f;
    } else if (t == SYNAPS_DSP_EVENT_GATE) {
        const float vel = (static_cast<float>(ev.data2) > 1.0f)
            ? std::clamp(static_cast<float>(ev.data2) / 127.0f, 0.0f, 1.0f)
            : (static_cast<float>(ev.data2) > 0.0f ? std::clamp(static_cast<float>(ev.data2), 0.0f, 1.0f) : 0.8f);
        inst->velocity = vel;
        inst->env = std::max(inst->env, vel);
        if (kIdxTrig >= 0) inst->params[kIdxTrig] = 1.0f;
    }
}


static void ensure_part_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->part_ready) return;
    if (!inst->part) {
        inst->part = new (std::nothrow) elements::Part();
        if (!inst->part) return;
    }
    if (!inst->reverb_buffer) {
        inst->reverb_buffer = static_cast<uint16_t*>(std::aligned_alloc(64, 65536u * sizeof(uint16_t)));
    }
    if (!inst->reverb_buffer) return;
    std::memset(inst->reverb_buffer, 0, 65536u * sizeof(uint16_t));
    inst->part->Init(inst->reverb_buffer);
    inst->part_ready = true;
}

static synaps_dsp_status_t mi_elements_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->reverb_buffer = nullptr;
    inst->part_ready = false;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_part_init(inst);
    if (reinterpret_cast<uintptr_t>(inst->reverb_buffer) < 0x10000ULL ||
        (reinterpret_cast<uintptr_t>(inst->reverb_buffer) & 0x7ULL) != 0) {
        inst->part_ready = false;
        inst->reverb_buffer = nullptr;
        ensure_part_init(inst);
    }
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_elements_destroy(synaps_dsp_instance_t *inst) { if (inst && inst->reverb_buffer) { std::free(inst->reverb_buffer); inst->reverb_buffer = nullptr; }
    delete inst; }

static synaps_dsp_status_t mi_elements_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->phase = 0.0;
    inst->env = 0.0f;
    inst->gate_on = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_elements_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_elements_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_elements_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_elements_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
    static const char *names[kNumParams] = {"gain", "pitch", "structure", "brightness", "damping", "position", "space", "note_midi", "gate", "trig", "accent"};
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

static synaps_dsp_status_t mi_elements_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->env = std::max(inst->env, inst->velocity);
    if (idx == static_cast<uint32_t>(kIdxAccent)) inst->velocity = std::clamp(v, 0.0f, 1.0f);
    return SYNAPS_DSP_OK;
}

static float mi_elements_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_elements_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_part_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 0.977237f;
    const float sr = (ctx->sample_rate > 0.0) ? static_cast<float>(ctx->sample_rate)
                     : static_cast<float>(inst->sample_rate > 0.0 ? inst->sample_rate : 48000.0);

    elements::Patch *patch = inst->part->mutable_patch();
    patch->exciter_bow_level = 0.0f;
    patch->exciter_blow_level = 0.0f;
    patch->exciter_strike_level = std::clamp(inst->params[10], 0.0f, 1.0f);
    patch->exciter_bow_timbre = 0.5f;
    patch->exciter_blow_meta = 0.5f;
    patch->exciter_strike_meta = std::clamp(inst->params[3], 0.0f, 1.0f);
    patch->resonator_geometry = std::clamp(inst->params[2], 0.0f, 1.0f);
    patch->resonator_brightness = std::clamp(inst->params[3], 0.0f, 1.0f);
    patch->resonator_damping = std::clamp(inst->params[4], 0.0f, 1.0f);
    patch->resonator_position = std::clamp(inst->params[5], 0.0f, 1.0f);
    patch->space = std::clamp(inst->params[6], 0.0f, 1.0f);

    uint32_t ev_idx = 0;
    uint32_t offset = 0;
    while (offset < ctx->num_frames) {
        const size_t chunk = std::min<size_t>(elements::kMaxBlockSize, static_cast<size_t>(ctx->num_frames - offset));
        elements::PerformanceState perf;
        perf.note = std::clamp(inst->note_midi, 12.0f, 120.0f) + (inst->params[1] - 0.5f) * 24.0f;
        perf.modulation = 0.0f;
        perf.strength = std::clamp(inst->velocity, 0.05f, 1.0f);
        perf.gate = false;

        for (uint32_t i = 0; i < chunk; ++i) {
            const uint32_t abs_frame = offset + i;
            while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= abs_frame) {
                const auto &ev = ctx->events[ev_idx];
                apply_event(inst, ev);
                if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON || (ev.type == SYNAPS_DSP_EVENT_GATE && ev.value > 0.5f)) {
                }
                ++ev_idx;
            }
            perf.gate = inst->gate_on;
            perf.note = std::clamp(inst->note_midi, 12.0f, 120.0f) + (inst->params[1] - 0.5f) * 24.0f;
            perf.strength = std::clamp(inst->velocity, 0.05f, 1.0f);
            inst->aux_out[i] = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0][abs_frame] : 0.0f;
            inst->main_out[i] = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1][abs_frame] : inst->aux_out[i];
        }

        float part_main[1024]{};
        float part_aux[1024]{};
        inst->part->Process(perf, inst->aux_out, inst->main_out, part_main, part_aux, chunk);
        std::memcpy(out_l + offset, part_main, chunk * sizeof(float));
        std::memcpy(out_r + offset, part_aux, chunk * sizeof(float));
        for (uint32_t i = 0; i < chunk; ++i) {
            const float l = std::tanh(out_l[offset + i] * gain);
            const float r = std::tanh(out_r[offset + i] * gain);
            out_l[offset + i] = dc_block(l, inst->dc_x1_l, inst->dc_y1_l, sr);
            out_r[offset + i] = dc_block(r, inst->dc_x1_r, inst->dc_y1_r, sr);
        }
        offset += chunk;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_elements_create, mi_elements_destroy, mi_elements_reset, mi_elements_set_sample_rate,
    mi_elements_get_io_spec, mi_elements_get_param_count, mi_elements_get_param_info,
    mi_elements_set_param, mi_elements_get_param, mi_elements_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
