#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {

struct minimal_hat_engine_state {
    double sr = 48000.0;
    double phase = 0.0;
    double env = 0.0;
    double lp = 0.0;
    float pitch = 11200.0f;
    float decay = 0.10f;
    float drive = 0.04f;
    float mix = 0.22f;
    uint32_t rng = 0x13579BDFu;
    uint32_t sample_counter = 0;
    double ph[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    double hp_z = 0.0;
    double bp_z = 0.0;
};

static inline float fast_noise(minimal_hat_engine_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new minimal_hat_engine_state();
    s->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<minimal_hat_engine_state*>(handle);
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<minimal_hat_engine_state*>(handle);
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
    auto* s = static_cast<minimal_hat_engine_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double decay_s = ((static_cast<double>(s->decay)) < (0.015) ? (0.015) : ((static_cast<double>(s->decay)) > (1.2) ? (1.2) : (static_cast<double>(s->decay))));
    if (s->sample_counter == 0u) {
        s->env = 1.0;
        s->phase = 0.0;
        for (int k = 0; k < 6; ++k) s->ph[k] = 0.0;
    }
    for (int i = 0; i < num_frames; ++i) {
        s->sample_counter++;
        const double h_dec_s = (decay_s * 0.25 < 0.012 ? 0.012 : (decay_s * 0.25 > 0.35 ? 0.35 : decay_s * 0.25));
        s->env *= std::exp(-1.0 / (h_dec_s * sr));
        constexpr double ratios[6] = {1.0, 1.342, 1.2312, 1.6532, 1.9523, 2.1523};
        const double p_raw = (double)s->pitch * 18.0;
        const double base = (p_raw < 420.0 ? 420.0 : (p_raw > 1600.0 ? 1600.0 : p_raw));
        double metal = 0.0;
        for (int k = 0; k < 6; ++k) {
            s->ph[k] += (base * ratios[k]) / sr;
            if (s->ph[k] >= 1.0) s->ph[k] -= std::floor(s->ph[k]);
            metal += (s->ph[k] < 0.5) ? 1.0 : -1.0;
        }
        metal /= 6.0;
        const double drv_n = (s->drive < 0.0f ? 0.0 : (s->drive > 1.0f ? 1.0 : (double)s->drive));
        const double mix_n = (s->mix < 0.0f ? 0.0 : (s->mix > 1.0f ? 1.0 : (double)s->mix));
        const double nz = (double)fast_noise(s);
        const double mix_sig = (1.0 - 0.65 * drv_n) * nz + (0.65 * drv_n) * metal;
        const double cut_raw = 5200.0 + 6200.0 * mix_n;
        const double cut = (cut_raw < 3800.0 ? 3800.0 : (cut_raw > sr * 0.42 ? sr * 0.42 : cut_raw));
        s->bp_z += (1.0 - std::exp(-6.283185307179586 * cut / sr)) * (mix_sig - s->bp_z);
        const double hp = mix_sig - s->bp_z;
        s->hp_z += (1.0 - std::exp(-6.283185307179586 * 2800.0 / sr)) * (hp - s->hp_z);
        const double out = std::tanh((hp - s->hp_z) * s->env * 2.1) * 0.80;
        const float yf = (float)(std::isfinite(out) ? out : 0.0);
        // SYNAPS_DRUM_LP_GUARD
        double _raw_l = static_cast<double>(yf);
        double _raw_r = static_cast<double>(yf);
        s->lp += 0.45 * (0.5 * (_raw_l + _raw_r) - s->lp);
        double _mix_l = 0.60 * _raw_l + 0.40 * s->lp;
        double _mix_r = 0.60 * _raw_r + 0.40 * s->lp;
        left[i] = static_cast<float>(std::isfinite(_mix_l) ? std::clamp(_mix_l, -0.98, 0.98) : 0.0);
        right[i] = static_cast<float>(std::isfinite(_mix_r) ? std::clamp(_mix_r, -0.98, 0.98) : 0.0);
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
        1u, "minimal_hat_engine",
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

static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* info) {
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
