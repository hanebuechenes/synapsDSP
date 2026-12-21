#include "synaps_dsp.h"
#include "grids/pattern_generator.h"
#include "grids/resources.h"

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
    bool trig_pending = false;
    double tick_accum = 0.0;
    uint8_t prev_mask = 0;
    float env_bd = 0.0f, phase_bd = 0.0f;
    float env_sd = 0.0f, env_hh = 0.0f;
    uint32_t rng = 0x9e3779b9u;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    grids::PatternGenerator pg{};
    bool pg_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static void ensure_pg_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->pg_inited) return;
    inst->pg.Init();
    auto *s = inst->pg.mutable_settings();
    s->options.drums.x = 128;
    s->options.drums.y = 128;
    s->options.drums.randomness = 16;
    s->density[0] = 190;
    s->density[1] = 140;
    s->density[2] = 170;
    inst->pg.set_output_mode(grids::OUTPUT_MODE_DRUMS);
    inst->pg.Reset();
    inst->pg_inited = true;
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

static synaps_dsp_status_t mi_grids_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_pg_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_grids_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_grids_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->trig_pending = false;
    inst->tick_accum = 0.0;
    inst->prev_mask = 0;
    inst->env_bd = inst->phase_bd = inst->env_sd = inst->env_hh = 0.0f;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->pg_inited = false;
    ensure_pg_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_grids_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_grids_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_grids_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_grids_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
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

static synaps_dsp_status_t mi_grids_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->trig_pending = true;
    return SYNAPS_DSP_OK;
}

static float mi_grids_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_grids_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_pg_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float sr = static_cast<float>(inst->sample_rate > 0.0 ? inst->sample_rate : 48000.0);
    const float gain = inst->params[0] * 1.4f;

    auto *s = inst->pg.mutable_settings();
    s->options.drums.x = static_cast<uint8_t>(std::clamp(inst->params[2], 0.0f, 1.0f) * 255.0f);
    s->options.drums.y = static_cast<uint8_t>(std::clamp(inst->params[3], 0.0f, 1.0f) * 255.0f);
    s->options.drums.randomness = static_cast<uint8_t>(std::clamp(inst->params[5], 0.0f, 1.0f) * 255.0f);
    s->density[0] = static_cast<uint8_t>(std::clamp(inst->params[1] * 1.4f, 0.0f, 1.0f) * 255.0f);
    s->density[1] = static_cast<uint8_t>(std::clamp(inst->params[4], 0.0f, 1.0f) * 255.0f);
    s->density[2] = static_cast<uint8_t>(std::clamp(inst->params[6], 0.0f, 1.0f) * 255.0f);

    const double samples_per_tick = sr / 96.0; // ~24 ppqn @ 120 BPM
    uint32_t ev_idx = 0;

    for (uint32_t i = 0; i < ctx->num_frames; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && static_cast<uint32_t>(ctx->events[ev_idx].sample_offset) <= i) {
            apply_event(inst, ctx->events[ev_idx]);
            ++ev_idx;
        }
        if (inst->trig_pending) {
            inst->tick_accum = samples_per_tick;
            inst->trig_pending = false;
        }
        inst->tick_accum += 1.0;
        if (inst->tick_accum >= samples_per_tick) {
            inst->tick_accum -= samples_per_tick;
            inst->pg.TickClock(1);
            const uint8_t mask = inst->pg.state();
            const uint8_t rising = static_cast<uint8_t>(mask & ~inst->prev_mask);
            inst->prev_mask = mask;
            if (rising & 0x01u) { inst->env_bd = 1.0f; inst->phase_bd = 0.0f; }
            if (rising & 0x02u) { inst->env_sd = 0.8f; }
            if (rising & 0x04u) { inst->env_hh = 0.6f; }
        }

        inst->rng = inst->rng * 1664525u + 1013904223u;
        const float noise = (static_cast<float>(inst->rng >> 24) / 127.5f) - 1.0f;

        const float bd_freq = 55.0f + inst->env_bd * 130.0f;
        inst->phase_bd += bd_freq / sr;
        if (inst->phase_bd >= 1.0f) inst->phase_bd -= 1.0f;
        const float bd = std::sin(6.28318530718f * inst->phase_bd) * inst->env_bd;
        inst->env_bd *= std::exp(-1.0f / (0.14f * sr));

        const float sd = (noise * 0.7f + std::sin(6.28318530718f * 185.0f * (static_cast<float>(i) / sr)) * 0.3f) * inst->env_sd;
        inst->env_sd *= std::exp(-1.0f / (0.07f * sr));

        const float hh = noise * inst->env_hh;
        inst->env_hh *= std::exp(-1.0f / (0.025f * sr));

        const float mix = (bd * 0.8f + sd * 0.5f + hh * 0.35f) * gain;
        const float y = dc_block(std::tanh(mix), inst->dc_x1_l, inst->dc_y1_l, sr);
        out_l[i] = y;
        out_r[i] = dc_block(std::tanh(mix), inst->dc_x1_r, inst->dc_y1_r, sr);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_grids_create, mi_grids_destroy, mi_grids_reset, mi_grids_set_sample_rate,
    mi_grids_get_io_spec, mi_grids_get_param_count, mi_grids_get_param_info,
    mi_grids_set_param, mi_grids_get_param, mi_grids_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
