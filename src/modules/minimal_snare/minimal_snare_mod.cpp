#include "synaps_dsp.h"
#include "minimal_drum_common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using namespace synaps_minimal;

constexpr ParamSpec kParams[4] = {
    {"tune", "Shell Hz", 140.0f, 290.0f, 195.0f},
    {"decay", "Decay ms", 45.0f, 260.0f, 115.0f},
    {"wire", "Snare Wire", 0.0f, 1.0f, 0.52f},
    {"snap", "Transient", 0.0f, 1.0f, 0.45f},
};

struct Instance {
    double sr = 48000.0;
    float params[4] = { 195.0f, 115.0f, 0.52f, 0.45f };
    XorShift32 rng;
    OnePole dc_hp;
    SvFilter svf;
    bool active = false;
    double phase = 0.0;
    float env_amp = 0.0f;
    float env_pit = 0.0f;
    float env_noi = 0.0f;
    double ph2 = 0.0;
};

static synaps_dsp_status_t mod_init(synaps_dsp_handle_t* out_handle, double sample_rate, const char* /*module_dir*/) {
    if (!out_handle || sample_rate <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) Instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->rng.seed(0x51A90001u);
    *out_handle = inst;
    return SYNAPS_DSP_OK;
}

static void mod_destroy(synaps_dsp_handle_t handle) {
    delete static_cast<Instance*>(handle);
}

static synaps_dsp_status_t mod_reset(synaps_dsp_handle_t handle) {
    auto* inst = static_cast<Instance*>(handle);
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->dc_hp.reset();
    inst->svf.reset();
    inst->active = false;
    inst->phase = 0.0;
    inst->env_amp = inst->env_pit = inst->env_noi = 0.0f;
    return SYNAPS_DSP_OK;
}

static uint32_t mod_param_count(synaps_dsp_handle_t) { return 4u; }

static synaps_dsp_status_t mod_param_info(synaps_dsp_handle_t, uint32_t index, synaps_dsp_param_info_t* out_info) {
    if (index >= 4u || !out_info) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out_info, 0, sizeof(*out_info));
    std::snprintf(out_info->key, sizeof(out_info->key), "%s", kParams[index].key);
    std::snprintf(out_info->label, sizeof(out_info->label), "%s", kParams[index].label);
    out_info->min_value = kParams[index].min_v;
    out_info->max_value = kParams[index].max_v;
    out_info->default_value = kParams[index].def_v;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mod_set_param(synaps_dsp_handle_t handle, uint32_t index, float value) {
    auto* inst = static_cast<Instance*>(handle);
    if (!inst || index >= 4u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[index] = std::clamp(value, kParams[index].min_v, kParams[index].max_v);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mod_get_param(synaps_dsp_handle_t handle, uint32_t index, float* out_value) {
    auto* inst = static_cast<Instance*>(handle);
    if (!inst || index >= 4u || !out_value) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_value = inst->params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mod_process(synaps_dsp_handle_t handle, const synaps_dsp_process_ctx_t* ctx) {
    auto* inst = static_cast<Instance*>(handle);
    if (!inst || !ctx || !ctx->out_l || ctx->frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float sr = static_cast<float>(inst->sr > 1000.0 ? inst->sr : 48000.0);

    if (ctx->trigger && *ctx->trigger > 0.5f) {
        inst->active = true;
        inst->phase = 0.0;
        inst->env_amp = 1.0f;
        inst->env_pit = 1.0f;
        inst->env_noi = 1.0f;
        inst->ph2 = 0.0;
    }

    for (uint32_t i = 0; i < ctx->frames; ++i) {
        float y = 0.0f;
        if (inst->active) {
            
        const float f0 = inst->params[0];
        const float dec_s = std::max(0.025f, inst->params[1] * 0.001f);
        const float wire_amt = inst->params[2];
        const float snap = inst->params[3];
        inst->phase += (f0 + 65.0f * inst->env_pit) / sr;
        inst->ph2 += (f0 * 1.84f) / sr;
        if (inst->phase >= 1.0) inst->phase -= std::floor(inst->phase);
        if (inst->ph2 >= 1.0) inst->ph2 -= std::floor(inst->ph2);
        const float shell = 0.72f * std::sin(static_cast<float>(kTwoPi * inst->phase))
                          + 0.28f * std::sin(static_cast<float>(kTwoPi * inst->ph2));
        const float wire = inst->svf.process(inst->rng.next_bipolar(), 3400.0f, 1.15f, sr).hp * inst->env_noi;
        y = (shell * inst->env_amp * 0.75f + wire * wire_amt * 0.85f) * (0.75f + 0.5f * snap * inst->env_pit);
        inst->env_amp *= std::exp(-1.0f / (dec_s * sr));
        inst->env_pit *= std::exp(-1.0f / (0.015f * sr));
        inst->env_noi *= std::exp(-1.0f / (dec_s * 0.72f * sr));
        
            y = inst->dc_hp.hp(y, 26.0f, sr);
            y = fast_tanh(y);
            if (inst->env_amp < 1e-5f && inst->env_noi < 1e-5f) inst->active = false;
        }
        ctx->out_l[i] = y;
        if (ctx->out_r) ctx->out_r[i] = y;
    }
    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t kApi = {
    SYNAPS_DSP_API_VERSION,
    "synaps.minimal.snare",
    "Minimal Snare",
    1u, 0u,
    mod_init, mod_destroy, mod_reset,
    mod_param_count, mod_param_info, mod_set_param, mod_get_param,
    mod_process,
};

} // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &kApi;
}
