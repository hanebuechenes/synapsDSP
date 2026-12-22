#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <unordered_map>
#include <vector>

namespace {
struct MinPercStereoDelay {
    std::vector<double> buf_l;
    std::vector<double> buf_r;
    size_t idx = 0;
};
std::unordered_map<const void*, MinPercStereoDelay> g_min_perc_dly;
}

extern "C" {

struct minimal_perc_engine_state {
    double sr = 48000.0;
    double phase = 0.0;
    double env = 0.0;
    double lp = 0.0;
    float pitch = 980.0f;
    float decay = 0.14f;
    float drive = 0.06f;
    float mix = 0.24f;
    uint32_t rng = 0x13579BDFu;
    uint32_t sample_counter = 0;
    double phase_m = 0.0;
    double hp_z = 0.0;
};

static inline float fast_noise(minimal_perc_engine_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new minimal_perc_engine_state();
    s->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<minimal_perc_engine_state*>(handle);
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<minimal_perc_engine_state*>(handle);
    if (!s || !key) return;
    if (!std::isfinite(value)) return;
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    if (std::strcmp(key, "pitch") == 0 || std::strcmp(key, "cutoff") == 0 || std::strcmp(key, "freq") == 0) {
        s->pitch = 40.0f + value * 14000.0f;
    } else if (std::strcmp(key, "decay") == 0 || std::strcmp(key, "rate") == 0) {
        s->decay = 0.02f + value * 0.95f;
    } else if (std::strcmp(key, "drive") == 0 || std::strcmp(key, "coupling") == 0) {
        s->drive = value;
    } else if (std::strcmp(key, "mix") == 0 || std::strcmp(key, "space") == 0) {
        s->mix = value;
    }
}

void synaps_mod_process_stereo(void* handle, float* left, float* right, int num_frames) {
    auto* s = static_cast<minimal_perc_engine_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double decay_s = ((static_cast<double>(s->decay)) < (0.015) ? (0.015) : ((static_cast<double>(s->decay)) > (1.2) ? (1.2) : (static_cast<double>(s->decay))));
    if (s->sample_counter == 0u) {
        s->env = 1.0;
        s->phase = 0.0;
        s->phase_m = 0.0;
    }
    for (int i = 0; i < num_frames; ++i) {
        s->sample_counter++;
        const double p_dec_s = (decay_s * 0.55 < 0.012 ? 0.012 : (decay_s * 0.55 > 0.26 ? 0.26 : decay_s * 0.55));
        s->env *= std::exp(-1.0 / (p_dec_s * sr));
        const double f_raw = (double)s->pitch * 4.5;
        const double f0 = (f_raw < 220.0 ? 220.0 : (f_raw > 1450.0 ? 1450.0 : f_raw));
        const double mix_n = (s->mix < 0.0f ? 0.0 : (s->mix > 1.0f ? 1.0 : (double)s->mix));
        const double drv_n = (s->drive < 0.0f ? 0.0 : (s->drive > 1.0f ? 1.0 : (double)s->drive));
        const double ratio = 1.38 + 1.15 * mix_n;
        s->phase += f0 / sr;
        s->phase_m += (f0 * ratio) / sr;
        if (s->phase >= 1.0) s->phase -= std::floor(s->phase);
        if (s->phase_m >= 1.0) s->phase_m -= std::floor(s->phase_m);
        double raw = (0.68 * std::sin(6.283185307179586 * s->phase)
                    + 0.42 * std::sin(6.283185307179586 * s->phase_m)) * s->env;
        raw = std::sin(raw * (1.0 + 3.2 * drv_n));
        s->hp_z += (1.0 - std::exp(-6.283185307179586 * 190.0 / sr)) * (raw - s->hp_z);
        const double out = std::tanh((raw - s->hp_z) * 1.25) * 0.85;
        const float yf = (float)(std::isfinite(out) ? out : 0.0);
        // SYNAPS_DRUM_LP_GUARD
        double _raw_l = static_cast<double>(yf);
        double _raw_r = static_cast<double>(yf);
        s->lp += 0.32 * (0.5 * (_raw_l + _raw_r) - s->lp);
        double _mix_l = 0.60 * _raw_l + 0.40 * s->lp;
        double _mix_r = 0.60 * _raw_r + 0.40 * s->lp;
        auto& dly = g_min_perc_dly[handle];
        if (dly.buf_l.size() != 1024u) { dly.buf_l.assign(1024u, 0.0); dly.buf_r.assign(1024u, 0.0); dly.idx = 0; }
        const size_t tap_l = (dly.idx + 1024u - 193u) & 1023u;
        const size_t tap_r = (dly.idx + 1024u - 677u) & 1023u;
        const double dl = dly.buf_l[tap_l];
        const double dr = dly.buf_r[tap_r];
        dly.buf_l[dly.idx] = _mix_l;
        dly.buf_r[dly.idx] = _mix_r;
        dly.idx = (dly.idx + 1u) & 1023u;
        const double sp = 0.24 + 0.36 * static_cast<double>(s->mix);
        const double dry_l = _mix_l * (1.0 - 0.35 * sp);
        const double dry_r = _mix_r * (1.0 - 0.35 * sp);
        const double wet_l = dl * sp;
        const double wet_r = dr * sp;
        const double mid_d = 0.5 * (dry_l + dry_r);
        const double side_d = 0.5 * (dry_l - dry_r);
        const double mid_w = 0.5 * (wet_l + wet_r);
        const double side_w = 0.5 * (wet_l - wet_r) * 1.25;
        const double out_l = mid_d + side_d + mid_w + side_w;
        const double out_r = mid_d - side_d + mid_w - side_w;
        left[i] = static_cast<float>(std::isfinite(out_l) ? std::clamp(out_l, -0.98, 0.98) : 0.0);
        right[i] = static_cast<float>(std::isfinite(out_r) ? std::clamp(out_r, -0.98, 0.98) : 0.0);
    }

}

struct synaps_dsp_api_v1 {
    uint32_t abi_version;
    const char* name;
    void* (*create)(double);
    void (*destroy)(void*);
    void (*set_param)(void*, const char*, float);
    void (*process_stereo)(void*, float*, float*, int);
};

const void* legacy_synaps_dsp_get_api(void) {
    static const synaps_dsp_api_v1 api = {
        1u, "minimal_perc_engine",
        &synaps_mod_create, &synaps_mod_destroy,
        &synaps_mod_set_param, &synaps_mod_process_stereo
    };
    return &api;
}

void* synaps_dsp_entry(void) {
    return const_cast<void*>(legacy_synaps_dsp_get_api());
}

}

/* W5_ABI_ADAPTER */

#include "synaps_dsp.h"

struct synaps_dsp_instance {
    void* handle;
    double sr;
    uint32_t max_block;
    float params[3];
};

extern "C" {

static synaps_dsp_status_t w5_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new synaps_dsp_instance();
    inst->sr = (sr > 1000.0) ? sr : 48000.0;
    inst->max_block = max_block ? max_block : 4096;
    inst->params[0] = 0.35f; inst->params[1] = 0.50f; inst->params[2] = 0.40f;
    inst->handle = synaps_mod_create(inst->sr);
    if (!inst->handle) { delete inst; return SYNAPS_DSP_ERR_ALLOC; }
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void w5_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    if (inst->handle) synaps_mod_destroy(inst->handle);
    delete inst;
}

static synaps_dsp_status_t w5_reset(synaps_dsp_instance_t* inst, uint64_t) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    if (inst->handle) synaps_mod_destroy(inst->handle);
    inst->handle = synaps_mod_create(inst->sr);
    return inst->handle ? SYNAPS_DSP_OK : SYNAPS_DSP_ERR_ALLOC;
}

static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = (sr > 1000.0) ? sr : 48000.0;
    if (max_block) inst->max_block = max_block;
    return w5_reset(inst, 0);
}

static void w5_get_io(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0; out->audio_outputs = 2; out->mod_inputs = 0; out->mod_outputs = 0;
    out->max_block_size = inst ? inst->max_block : 4096;
}

static uint32_t w5_param_count(const synaps_dsp_instance_t*) { return 9u; }

[[maybe_unused]] static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* info) {
    if (!info || idx >= 3u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char* ids[3] = {"freq", "coupling", "space"};
    static const char* names[3] = {"Freq", "Coupling", "Space"};
    info->index = idx;
    info->curve = SYNAPS_DSP_CURVE_LINEAR;
    info->min_val = 0.0f; info->max_val = 1.0f; info->step_val = 0.01f;
    info->default_val = (idx == 0u) ? 0.35f : ((idx == 1u) ? 0.5f : 0.4f);
    info->flags = SYNAPS_DSP_PARAM_NONE;
    info->id[0] = info->name[0] = info->unit[0] = info->group[0] = '\0';
    for (int i = 0; ids[idx][i] && i < SYNAPS_DSP_MAX_NAME_LEN - 1; ++i) info->id[i] = ids[idx][i];
    for (int i = 0; names[idx][i] && i < SYNAPS_DSP_MAX_NAME_LEN - 1; ++i) info->name[i] = names[idx][i];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float v) {
    static const char* k_names[9] = { "freq", "coupling", "space", "pitch", "cutoff", "decay", "drive", "mix", "rate" };
    if (!inst || idx >= 9u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx < 3u ? idx : 2u] = v;
    if (inst->handle) synaps_mod_set_param(inst->handle, k_names[idx], v);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (inst && idx < 3u) ? inst->params[idx] : 0.0f;
}


static void w5_apply_events(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->handle || !ctx || !ctx->events || ctx->num_events == 0) return;
    for (uint32_t e = 0; e < ctx->num_events; ++e) {
        const auto& ev = ctx->events[e];
        if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON && (ev.data2 > 0 || ev.value > 0.0f)) {
            const float norm_pitch = (ev.data1 > 0 && ev.data1 < 128)
                ? (static_cast<float>(ev.data1) / 127.0f) : 0.35f;
            inst->params[0] = norm_pitch;
            synaps_mod_set_param(inst->handle, "pitch", norm_pitch);
            synaps_mod_set_param(inst->handle, "freq", norm_pitch);
        } else if (ev.type == SYNAPS_DSP_EVENT_PITCH_CV) {
            const float v = ev.value;
            inst->params[0] = v;
            synaps_mod_set_param(inst->handle, "freq", v);
        } else if (ev.type == SYNAPS_DSP_EVENT_CC) {
            const uint32_t slot = (ev.data1 >= 0 && ev.data1 < 3) ? static_cast<uint32_t>(ev.data1) : 2u;
            inst->params[slot] = ev.value;
            const char* keys[3] = {"freq", "coupling", "space"};
            synaps_mod_set_param(inst->handle, keys[slot], ev.value);
        }
    }
}

static synaps_dsp_status_t w5_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->handle || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    w5_apply_events(inst, ctx);
    synaps_mod_process_stereo(inst->handle, l, r, static_cast<int>(ctx->num_frames));
    return SYNAPS_DSP_OK;
}


static synaps_dsp_status_t w5_param_info_ext(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    static const char* k_names[9] = { "freq", "coupling", "space", "pitch", "cutoff", "decay", "drive", "mix", "rate" };
    if (!out || idx >= 9u) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", k_names[idx]);
    std::snprintf(out->name, sizeof(out->name), "%s", k_names[idx]);
    out->min_val = 0.0f; out->max_val = 1.0f; out->default_val = 0.5f; out->step_val = 0.01f;
    return SYNAPS_DSP_OK;
}

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_t api = {
        SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
        &w5_create, &w5_destroy, &w5_reset, &w5_set_sr, &w5_get_io,
        &w5_param_count, &w5_param_info_ext, &w5_set_param, &w5_get_param, &w5_process,
    };
    return &api;
}

} // extern "C"
