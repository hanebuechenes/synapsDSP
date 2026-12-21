#include "synaps_dsp.h"
#include "plaits/dsp/voice.h"
#include "plaits/resources.h"
#include "stmlib/utils/buffer_allocator.h"

#include <algorithm>
#include <array>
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
constexpr size_t kAllocatorBytes = 65536u;
constexpr size_t kMaxPlaitsBlock = 24u;
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    float params[kNumParams] = {0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    float mins[kNumParams] = {0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f};
    float maxs[kNumParams] = {1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 127.0000f, 1.0000f, 1.0000f, 1.0000f};
    float note_midi = 60.0f;
    float velocity = 0.8f;
    bool gate_on = false;
    bool trig_pending = false;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    alignas(16) uint8_t allocator_mem[kAllocatorBytes]{};
    stmlib::BufferAllocator allocator{};
    plaits::Voice voice{};
    bool voice_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static void ensure_voice_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->voice_inited) return;
    std::memset(inst->allocator_mem, 0, sizeof(inst->allocator_mem));
    inst->allocator.Init(inst->allocator_mem, sizeof(inst->allocator_mem));
    inst->voice.Init(&inst->allocator);
    inst->voice_inited = true;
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
        inst->trig_pending = true;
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
        inst->trig_pending = true;
        inst->params[kIdxTrig] = 1.0f;
    }
}

static synaps_dsp_status_t mi_plaits_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_voice_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_plaits_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_plaits_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->trig_pending = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->voice_inited = false;
    ensure_voice_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_plaits_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_plaits_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_plaits_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_plaits_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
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

static synaps_dsp_status_t mi_plaits_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->trig_pending = true;
    if (idx == static_cast<uint32_t>(kIdxAccent)) inst->velocity = std::clamp(v, 0.0f, 1.0f);
    return SYNAPS_DSP_OK;
}

static float mi_plaits_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_plaits_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_voice_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 1.6f;

    uint32_t ev_idx = 0;
    uint32_t offset = 0;
    while (offset < ctx->num_frames) {
        const uint32_t chunk = std::min<uint32_t>(ctx->num_frames - offset, static_cast<uint32_t>(kMaxPlaitsBlock));
        bool trig_now = false;
        for (uint32_t i = 0; i < chunk; ++i) {
            const uint32_t abs_frame = offset + i;
            while (ctx->events && ev_idx < ctx->num_events && static_cast<uint32_t>(ctx->events[ev_idx].sample_offset) <= abs_frame) {
                apply_event(inst, ctx->events[ev_idx]);
                ++ev_idx;
            }
            if (inst->trig_pending) {
                trig_now = true;
                inst->trig_pending = false;
            }
        }

        plaits::Patch patch{};
        patch.note = inst->note_midi + (inst->params[1] - 0.5f) * 24.0f;
        patch.harmonics = std::clamp(inst->params[5], 0.0f, 1.0f);
        patch.timbre = std::clamp(inst->params[2], 0.0f, 1.0f);
        patch.morph = std::clamp(inst->params[3], 0.0f, 1.0f);
        patch.frequency_modulation_amount = 0.0f;
        patch.timbre_modulation_amount = 0.0f;
        patch.morph_modulation_amount = 0.0f;
        patch.engine = static_cast<int>(std::clamp(inst->params[4] * 23.0f, 0.0f, 23.0f));
        patch.decay = std::clamp(inst->params[6], 0.0f, 1.0f);
        patch.lpg_colour = 0.5f;

        plaits::Modulations mod{};
        mod.engine = 0.0f;
        mod.note = patch.note;
        mod.frequency = patch.note;
        mod.harmonics = patch.harmonics;
        mod.timbre = patch.timbre;
        mod.morph = patch.morph;
        mod.trigger = trig_now ? 1.0f : 0.0f;
        mod.level = inst->velocity;
        mod.frequency_patched = false;
        mod.timbre_patched = false;
        mod.morph_patched = false;
        mod.trigger_patched = trig_now;
        mod.level_patched = false;

        plaits::Voice::Frame frames[kMaxPlaitsBlock]{};
        inst->voice.Render(patch, mod, frames, chunk);

        for (uint32_t i = 0; i < chunk; ++i) {
            const float l_raw = (static_cast<float>(frames[i].out) / 32768.0f) * gain;
            const float r_raw = (static_cast<float>(frames[i].aux) / 32768.0f) * gain;
            out_l[offset + i] = dc_block(std::tanh(l_raw), inst->dc_x1_l, inst->dc_y1_l, inst->sample_rate);
            out_r[offset + i] = dc_block(std::tanh(r_raw), inst->dc_x1_r, inst->dc_y1_r, inst->sample_rate);
        }
        offset += chunk;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_plaits_create, mi_plaits_destroy, mi_plaits_reset, mi_plaits_set_sample_rate,
    mi_plaits_get_io_spec, mi_plaits_get_param_count, mi_plaits_get_param_info,
    mi_plaits_set_param, mi_plaits_get_param, mi_plaits_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
