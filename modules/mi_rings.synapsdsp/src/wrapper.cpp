#include "synaps_dsp.h"
#include "rings/dsp/dsp.h"
#include "rings/dsp/part.h"
#include "rings/resources.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace {
constexpr int kAudioInputs = 2;
constexpr int kAudioOutputs = 2;
constexpr uint32_t kNumParams = 11u;
constexpr int kIdxNote = 7;
constexpr int kIdxGate = 8;
constexpr int kIdxTrig = 9;
constexpr int kIdxAccent = 10;
constexpr size_t kReverbBufferLen = 32768u;
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    float params[kNumParams] = {0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    float mins[kNumParams] = {0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f};
    float maxs[kNumParams] = {1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 127.0000f, 1.0000f, 1.0000f, 1.0000f};
    float note_midi = 60.0f;
    float velocity = 0.8f;
    bool gate_on = false;
    bool strum_pending = false;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    alignas(16) uint16_t reverb_buffer[kReverbBufferLen]{};
    rings::Part part{};
    bool part_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static void ensure_part_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->part_inited) return;
    std::memset(inst->reverb_buffer, 0, sizeof(inst->reverb_buffer));
    inst->part.Init(inst->reverb_buffer);
    inst->part.set_polyphony(2);
    inst->part.set_model(rings::RESONATOR_MODEL_MODAL);
    inst->part_inited = true;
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
        inst->strum_pending = true;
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
        inst->strum_pending = true;
        inst->params[kIdxTrig] = 1.0f;
    }
}

static synaps_dsp_status_t mi_rings_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_part_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_rings_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_rings_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->strum_pending = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->part_inited = false;
    ensure_part_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_rings_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_rings_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_rings_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_rings_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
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

static synaps_dsp_status_t mi_rings_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->strum_pending = true;
    if (idx == static_cast<uint32_t>(kIdxAccent)) inst->velocity = std::clamp(v, 0.0f, 1.0f);
    return SYNAPS_DSP_OK;
}

static float mi_rings_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_rings_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_part_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 1.4f;

    const int model_idx = static_cast<int>(std::clamp(inst->params[4] * 5.0f, 0.0f, 5.0f));
    inst->part.set_model(static_cast<rings::ResonatorModel>(model_idx));

    rings::Patch patch{};
    patch.structure = std::clamp(inst->params[5], 0.0f, 1.0f);
    patch.brightness = std::clamp(inst->params[2], 0.0f, 1.0f);
    patch.damping = std::clamp(inst->params[6], 0.0f, 1.0f);
    patch.position = std::clamp(inst->params[3], 0.0f, 1.0f);

    uint32_t ev_idx = 0;
    uint32_t offset = 0;
    while (offset < ctx->num_frames) {
        const uint32_t chunk = std::min<uint32_t>(ctx->num_frames - offset, static_cast<uint32_t>(rings::kMaxBlockSize));
        bool strum_now = false;
        float in_buf[rings::kMaxBlockSize]{};
        for (uint32_t i = 0; i < chunk; ++i) {
            const uint32_t abs_frame = offset + i;
            while (ctx->events && ev_idx < ctx->num_events && static_cast<uint32_t>(ctx->events[ev_idx].sample_offset) <= abs_frame) {
                apply_event(inst, ctx->events[ev_idx]);
                ++ev_idx;
            }
            if (inst->strum_pending) {
                strum_now = true;
                inst->strum_pending = false;
            }
            const float l_in = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0][abs_frame] : 0.0f;
            const float r_in = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1][abs_frame] : l_in;
            in_buf[i] = 0.5f * (l_in + r_in);
        }

        rings::PerformanceState perf{};
        perf.strum = strum_now;
        perf.internal_exciter = true;
        perf.internal_strum = strum_now;
        perf.internal_note = true;
        perf.tonic = 48.0f;
        perf.note = inst->note_midi + (inst->params[1] - 0.5f) * 24.0f;
        perf.fm = 0.0f;
        perf.chord = 0;

        float odd_out[rings::kMaxBlockSize]{};
        float even_out[rings::kMaxBlockSize]{};
        inst->part.Process(perf, patch, in_buf, odd_out, even_out, chunk);

        for (uint32_t i = 0; i < chunk; ++i) {
            const float l_raw = odd_out[i] * gain;
            const float r_raw = even_out[i] * gain;
            out_l[offset + i] = dc_block(std::tanh(l_raw), inst->dc_x1_l, inst->dc_y1_l, inst->sample_rate);
            out_r[offset + i] = dc_block(std::tanh(r_raw), inst->dc_x1_r, inst->dc_y1_r, inst->sample_rate);
        }
        offset += chunk;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_rings_create, mi_rings_destroy, mi_rings_reset, mi_rings_set_sample_rate,
    mi_rings_get_io_spec, mi_rings_get_param_count, mi_rings_get_param_info,
    mi_rings_set_param, mi_rings_get_param, mi_rings_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
