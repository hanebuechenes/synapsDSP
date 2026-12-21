#include "synaps_dsp.h"
#include "clouds/dsp/frame.h"
#include "clouds/dsp/granular_processor.h"
#include "clouds/resources.h"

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
constexpr size_t kLargeBufferBytes = 1024u * 1024u;
constexpr size_t kSmallBufferBytes = 128u * 1024u;
} // namespace

struct synaps_dsp_instance {
    double sample_rate = 48000.0;
    float params[kNumParams] = {0.7500f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    float mins[kNumParams] = {0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f, 0.0000f};
    float maxs[kNumParams] = {1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 1.0000f, 127.0000f, 1.0000f, 1.0000f, 1.0000f};
    float note_midi = 60.0f;
    float velocity = 0.8f;
    bool gate_on = false;
    bool trig_pending = false;
    float dc_x1_l = 0.0f, dc_y1_l = 0.0f;
    float dc_x1_r = 0.0f, dc_y1_r = 0.0f;

    alignas(16) uint8_t large_buffer[kLargeBufferBytes]{};
    alignas(16) uint8_t small_buffer[kSmallBufferBytes]{};
    clouds::GranularProcessor processor{};
    bool proc_inited = false;
};

static inline float dc_block(float x, float &x1, float &y1, double sr) {
    const float r = std::exp(-6.28318530718f * 18.0f / static_cast<float>(sr > 0.0 ? sr : 48000.0));
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return std::isfinite(y) ? y : 0.0f;
}

static inline short float_to_short(float x) {
    const float clamped = std::clamp(x, -1.0f, 1.0f);
    return static_cast<short>(clamped * 32767.0f);
}

static inline float short_to_float(short s) {
    return static_cast<float>(s) / 32768.0f;
}

static void ensure_proc_init(synaps_dsp_instance_t *inst) {
    if (!inst || inst->proc_inited) return;
    std::memset(inst->large_buffer, 0, sizeof(inst->large_buffer));
    std::memset(inst->small_buffer, 0, sizeof(inst->small_buffer));
    inst->processor.Init(
        inst->large_buffer, sizeof(inst->large_buffer),
        inst->small_buffer, sizeof(inst->small_buffer));
    inst->processor.set_playback_mode(clouds::PLAYBACK_MODE_GRANULAR);
    inst->processor.set_quality(0);
    inst->proc_inited = true;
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

static synaps_dsp_status_t mi_clouds_create(double sample_rate, uint32_t, synaps_dsp_instance_t **out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto *inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    ensure_proc_init(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void mi_clouds_destroy(synaps_dsp_instance_t *inst) { delete inst; }

static synaps_dsp_status_t mi_clouds_reset(synaps_dsp_instance_t *inst, unsigned long) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->gate_on = false;
    inst->trig_pending = false;
    inst->dc_x1_l = inst->dc_y1_l = inst->dc_x1_r = inst->dc_y1_r = 0.0f;
    inst->proc_inited = false;
    ensure_proc_init(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_clouds_set_sample_rate(synaps_dsp_instance_t *inst, double sample_rate, uint32_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sample_rate = (sample_rate > 0.0) ? sample_rate : 48000.0;
    return SYNAPS_DSP_OK;
}

static void mi_clouds_get_io_spec(const synaps_dsp_instance_t *, synaps_dsp_io_spec_t *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = kAudioInputs;
    out->audio_outputs = kAudioOutputs;
}

static uint32_t mi_clouds_get_param_count(const synaps_dsp_instance_t *) { return kNumParams; }

static synaps_dsp_status_t mi_clouds_get_param_info(const synaps_dsp_instance_t *inst, uint32_t idx, synaps_dsp_param_info_t *out) {
    static const char *names[kNumParams] = {"gain", "pitch", "timbre", "morph", "engine", "harmonics", "decay", "note_midi", "gate", "trig", "accent"};
    static const float defs[kNumParams] = {0.7500f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 0.5000f, 60.0000f, 0.0000f, 0.0000f, 0.5000f};
    if (!out || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    out->min_val = inst ? inst->mins[idx] : 0.0f;
    out->max_val = inst ? inst->maxs[idx] : 1.0f;
    out->default_val = defs[idx];
    std::snprintf(out->name, sizeof(out->name), "%s", names[idx]);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mi_clouds_set_param(synaps_dsp_instance_t *inst, uint32_t idx, float val) {
    if (!inst || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float v = std::clamp(val, inst->mins[idx], inst->maxs[idx]);
    inst->params[idx] = v;
    if (idx == static_cast<uint32_t>(kIdxNote)) inst->note_midi = v;
    if (idx == static_cast<uint32_t>(kIdxGate)) inst->gate_on = (v > 0.5f);
    if (idx == static_cast<uint32_t>(kIdxTrig) && v > 0.5f) inst->trig_pending = true;
    return SYNAPS_DSP_OK;
}

static float mi_clouds_get_param(const synaps_dsp_instance_t *inst, uint32_t idx) {
    return (inst && idx < kNumParams) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t mi_clouds_process(synaps_dsp_instance_t *inst, const synaps_dsp_process_ctx_t *ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    ensure_proc_init(inst);

    float *out_l = ctx->audio_out[0];
    float *out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    const float gain = inst->params[0] * 1.4f;

    const int mode_idx = static_cast<int>(std::clamp(inst->params[4] * 3.0f, 0.0f, 3.0f));
    inst->processor.set_playback_mode(static_cast<clouds::PlaybackMode>(mode_idx));

    uint32_t ev_idx = 0;
    uint32_t offset = 0;
    while (offset < ctx->num_frames) {
        const uint32_t chunk = std::min<uint32_t>(ctx->num_frames - offset, static_cast<uint32_t>(clouds::kMaxBlockSize));
        bool trig_now = false;
        clouds::ShortFrame in_frames[clouds::kMaxBlockSize]{};
        clouds::ShortFrame out_frames[clouds::kMaxBlockSize]{};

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
            const float l_in = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0][abs_frame] : 0.0f;
            const float r_in = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1][abs_frame] : l_in;
            in_frames[i].l = float_to_short(l_in);
            in_frames[i].r = float_to_short(r_in);
        }

        clouds::Parameters *p = inst->processor.mutable_parameters();
        p->position = std::clamp(inst->params[5], 0.0f, 1.0f);
        p->size = std::clamp(inst->params[3], 0.0f, 1.0f);
        p->pitch = (inst->params[1] - 0.5f) * 48.0f;
        p->density = std::clamp(inst->params[2], 0.0f, 1.0f);
        p->texture = std::clamp(inst->params[6], 0.0f, 1.0f);
        p->dry_wet = 0.8f;
        p->stereo_spread = 0.5f;
        p->feedback = 0.35f;
        p->reverb = 0.4f;
        p->freeze = false;
        p->trigger = trig_now;
        p->gate = inst->gate_on;
        p->granular.overlap = 0.5f;
        p->granular.window_shape = 0.5f;
        p->granular.stereo_spread = 0.5f;
        p->granular.use_deterministic_seed = false;
        p->spectral.quantization = 0.0f;
        p->spectral.refresh_rate = 0.5f;
        p->spectral.phase_randomization = 0.0f;
        p->spectral.warp = 0.0f;

        inst->processor.Prepare();
        inst->processor.Process(in_frames, out_frames, chunk);

        for (uint32_t i = 0; i < chunk; ++i) {
            const float l_raw = short_to_float(out_frames[i].l) * gain;
            const float r_raw = short_to_float(out_frames[i].r) * gain;
            out_l[offset + i] = dc_block(std::tanh(l_raw), inst->dc_x1_l, inst->dc_y1_l, inst->sample_rate);
            out_r[offset + i] = dc_block(std::tanh(r_raw), inst->dc_x1_r, inst->dc_y1_r, inst->sample_rate);
        }
        offset += chunk;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    1u, 0u,
    mi_clouds_create, mi_clouds_destroy, mi_clouds_reset, mi_clouds_set_sample_rate,
    mi_clouds_get_io_spec, mi_clouds_get_param_count, mi_clouds_get_param_info,
    mi_clouds_set_param, mi_clouds_get_param, mi_clouds_process
};

extern "C" const synaps_dsp_api_t *synaps_dsp_get_api(void) { return &g_api; }
