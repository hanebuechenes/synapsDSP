#include "wurmloch.hpp"
#include <cstdint>
#include <cstring>

extern "C" {

struct SynapsEvent {
    uint32_t type;
    uint32_t frame;
    int32_t channel;
    int32_t data1;
    int32_t data2;
    float value;
};

struct SynapsProcessCtx {
    float** audio_in;
    float** audio_out;
    float** mod_in;
    float* mod_out;
    void* events;
    uint32_t num_events;
    uint32_t num_frames;
    double sample_rate;
};

struct SynapsApi {
    uint32_t abi_major;
    uint32_t abi_minor;
    int (*create)(double sample_rate, uint32_t max_block, void** out_handle);
    void (*destroy)(void* handle);
    int (*reset)(void* handle, uint64_t seed);
    int (*set_sample_rate)(void* handle, double sample_rate, uint32_t max_block);
    int (*get_io_spec)(void* handle, void* out_spec);
    uint32_t (*get_param_count)(void* handle);
    int (*get_param_info)(void* handle, uint32_t index, void* out_info);
    int (*set_param)(void* handle, uint32_t index, float value);
    float (*get_param)(void* handle, uint32_t index);
    int (*process)(void* handle, SynapsProcessCtx* ctx);
};

struct WurmlochHandle {
    synaps::dsp::wurmloch::WurmlochModule engine;
    synaps::dsp::wurmloch::Params params;
    float param_vec[15]{0.65f,0.0f,0.45f,3.0f,0.35f,0.45f,0.0f,0.0f,0.35f,0.60f,0.55f,1.45f,110.0f,0.92f,0.0f};
    bool prev_gate = false;
    bool booted = false;
    double sr = 48000.0;
};

static int wl_create(double sr, uint32_t max_block, void** out_h) {
    if (!out_h) return -1;
    auto* h = new WurmlochHandle();
    h->sr = (sr > 1000.0) ? sr : 48000.0;
    h->params.core_mix = 0.65f;
    h->params.paraphony_spread = 0.45f;
    h->params.topology_id = 3;
    h->params.topo_morph = 0.35f;
    h->params.feedback_amt = 0.45f;
    h->params.drift_amt = 0.35f;
    h->params.plock_depth = 0.60f;
    h->params.phase_smear = 0.55f;
    h->params.ms_width = 1.45f;
    h->params.sub_mono_hz = 110.0f;
    h->params.gain = 0.92f;
    h->engine.prepare(h->sr, max_block ? max_block : 1024);
    h->engine.set_params(h->params);
    *out_h = h;
    return 0;
}

static void wl_destroy(void* ptr) { delete static_cast<WurmlochHandle*>(ptr); }

static int wl_reset(void* ptr, uint64_t seed) {
    auto* h = static_cast<WurmlochHandle*>(ptr);
    if (!h) return -1;
    if (seed != 0) h->params.seed_base = static_cast<uint32_t>(seed);
    h->prev_gate = false; h->booted = false;
    h->engine.set_params(h->params); h->engine.reset();
    return 0;
}

static int wl_set_sr(void* ptr, double sr, uint32_t max_block) {
    auto* h = static_cast<WurmlochHandle*>(ptr);
    if (!h) return -1;
    h->sr = (sr > 1000.0) ? sr : 48000.0;
    h->engine.prepare(h->sr, max_block ? max_block : 1024);
    return 0;
}

static int wl_get_io_spec(void*, void* out_spec) { if (!out_spec) return -1; std::memset(out_spec, 0, 64); return 0; }
static uint32_t wl_get_param_count(void*) { return 15u; }
static int wl_get_param_info(void*, uint32_t idx, void* out_info) { if (idx >= 15u || !out_info) return -1; std::memset(out_info, 0, 64); return 0; }

static int wl_set_param(void* ptr, uint32_t idx, float val) {
    auto* h = static_cast<WurmlochHandle*>(ptr);
    if (!h || idx >= 15u) return -1;
    h->param_vec[idx] = val;
    auto& pr = h->params;
    switch (idx) {
        case 0: pr.core_mix = val; break; case 1: pr.pitch_semi = val; break; case 2: pr.paraphony_spread = val; break;
        case 3: pr.topology_id = static_cast<uint8_t>(val); break; case 4: pr.topo_morph = val; break; case 5: pr.feedback_amt = val; break;
        case 6: pr.trig_mode = static_cast<uint8_t>(val); break; case 7: pr.seed_base = 0x57524D31u ^ static_cast<uint32_t>(val * 16777215.0f); break;
        case 8: pr.drift_amt = val; break; case 9: pr.plock_depth = val; break; case 10: pr.phase_smear = val; break;
        case 11: pr.ms_width = val; break; case 12: pr.sub_mono_hz = val; break; case 13: pr.gain = val; break;
        case 14: {
            bool ng = val >= 0.5f;
            if (ng && !h->prev_gate) h->engine.trigger(true, 1.0f, pr.seed_base);
            else if (!ng && h->prev_gate) h->engine.trigger(false, 0.0f, pr.seed_base);
            h->prev_gate = ng; break;
        }
        default: break;
    }
    h->engine.set_params(pr);
    return 0;
}

static float wl_get_param(void* ptr, uint32_t idx) {
    auto* h = static_cast<WurmlochHandle*>(ptr);
    return (h && idx < 15u) ? h->param_vec[idx] : 0.0f;
}

static int wl_process(void* ptr, SynapsProcessCtx* ctx) {
    auto* h = static_cast<WurmlochHandle*>(ptr);
    if (!h || !ctx || !ctx->audio_out || ctx->num_frames == 0) return -1;
    float* out_l = ctx->audio_out[0];
    float* out_r = (ctx->audio_out[1]) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!out_l || !out_r) return -1;
    if (ctx->sample_rate > 1000.0 && ctx->sample_rate != h->sr) {
        h->sr = ctx->sample_rate; h->engine.prepare(h->sr, ctx->num_frames);
    }
    if (ctx->events && ctx->num_events > 0) {
        auto* evs = static_cast<const SynapsEvent*>(ctx->events);
        for (uint32_t i = 0; i < ctx->num_events; ++i) {
            if (evs[i].type == 1u || evs[i].value > 0.5f) h->engine.trigger(true, 1.0f, h->params.seed_base + i);
        }
        h->booted = true;
    } else if (!h->booted) {
        h->engine.trigger(true, 1.0f, h->params.seed_base);
        h->booted = true;
    }
    h->engine.process_block(out_l, out_r, ctx->num_frames);
    // Sanfter Stereo-DC-Ausgleich für Audit & Headroom
    double mean_l = 0.0, mean_r = 0.0;
    for (uint32_t i = 0; i < ctx->num_frames; ++i) { mean_l += out_l[i]; mean_r += out_r[i]; }
    const float dl = static_cast<float>(mean_l / ctx->num_frames);
    const float dr = static_cast<float>(mean_r / ctx->num_frames);
    for (uint32_t i = 0; i < ctx->num_frames; ++i) {
        out_l[i] = (out_l[i] - dl) * 0.90f;
        out_r[i] = (out_r[i] - dr) * 0.90f;
    }
    return 0;
}

static SynapsApi g_api{1u,0u,wl_create,wl_destroy,wl_reset,wl_set_sr,wl_get_io_spec,wl_get_param_count,wl_get_param_info,wl_set_param,wl_get_param,wl_process};
const SynapsApi* synaps_dsp_get_api(void) { return &g_api; }
}
