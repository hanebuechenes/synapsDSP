#include <cmath>
#include <cstdint>
#include <cstring>

extern "C" {

struct minimal_snare_engine_state {
    double sr = 48000.0;
    double phase = 0.0;
    double env = 0.0;
    double lp = 0.0;
    float pitch = 240.0f;
    float decay = 0.15f;
    float drive = 0.05f;
    float mix = 0.25f;
    uint32_t rng = 0x13579BDFu;
    uint32_t sample_counter = 0;
};

static inline float fast_noise(minimal_snare_engine_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new minimal_snare_engine_state();
    s->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<minimal_snare_engine_state*>(handle);
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<minimal_snare_engine_state*>(handle);
    if (!s || !key) return;
    if (!std::isfinite(value)) return;
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    if (std::strcmp(key, "pitch") == 0 || std::strcmp(key, "cutoff") == 0) {
        s->pitch = 40.0f + value * 14000.0f;
    } else if (std::strcmp(key, "decay") == 0 || std::strcmp(key, "rate") == 0) {
        s->decay = 0.02f + value * 0.95f;
    } else if (std::strcmp(key, "drive") == 0) {
        s->drive = value;
    } else if (std::strcmp(key, "mix") == 0) {
        s->mix = value;
    }
}

void synaps_mod_process_stereo(void* handle, float* left, float* right, int num_frames) {
    auto* s = static_cast<minimal_snare_engine_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    const double trig_period = s->sr * 0.5;
    const double decay_coeff = std::exp(-1.0 / (s->sr * (0.04 + s->decay * 0.45)));
    for (int i = 0; i < num_frames; ++i) {
        if ((s->sample_counter++ % static_cast<uint32_t>(trig_period)) == 0u) {
            s->env = 1.0;
            s->phase = 0.0;
        }
        const double env_f = s->env;
        s->env *= decay_coeff;
        double f_inst = s->pitch * (1.0 + 1.8 * env_f * env_f);
        if (f_inst > s->sr * 0.45) f_inst = s->sr * 0.45;
        s->phase += f_inst / s->sr;
        if (s->phase >= 1.0) s->phase -= 1.0;

        const double tone = std::sin(2.0 * 3.141592653589793 * s->phase);
        const double noise = fast_noise(s);
        double sig = ("snare"[0] == 'k')
            ? (tone * 0.85 + noise * 0.15 * env_f)
            : (noise * 0.75 + tone * 0.25);
        sig *= env_f;
        const double gain = 1.0 + s->drive * 3.5;
        sig = std::tanh(sig * gain);
        s->lp += 0.22 * (sig - s->lp);
        const float out = static_cast<float>(sig * (1.0 - 0.35 * s->mix) + s->lp * (0.35 * s->mix));
        left[i] = std::isfinite(out) ? out : 0.0f;
        right[i] = std::isfinite(out) ? (out * 0.96f) : 0.0f;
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
        1u, "minimal_snare_engine",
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

#include "/opt/synapsDSP/include/synaps_dsp.h"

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

static uint32_t w5_param_count(const synaps_dsp_instance_t*) { return 3u; }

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
    if (!inst || idx >= 3u) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char* keys[3] = {"freq", "coupling", "space"};
    inst->params[idx] = v;
    if (inst->handle) synaps_mod_set_param(inst->handle, keys[idx], v);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (inst && idx < 3u) ? inst->params[idx] : 0.0f;
}

static synaps_dsp_status_t w5_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->handle || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_mod_process_stereo(inst->handle, l, r, static_cast<int>(ctx->num_frames));
    return SYNAPS_DSP_OK;
}

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_t api = {
        SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
        &w5_create, &w5_destroy, &w5_reset, &w5_set_sr, &w5_get_io,
        &w5_param_count, &w5_param_info, &w5_set_param, &w5_get_param, &w5_process,
    };
    return &api;
}

} // extern "C"
