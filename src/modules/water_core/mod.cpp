#include "synaps_dsp_core.hpp"
#include "synaps_dsp.h"
#ifndef SYNAPS_DSP_ABI_MAJOR
#define SYNAPS_DSP_ABI_MAJOR 1u
#endif
#ifndef SYNAPS_DSP_ABI_MINOR
#define SYNAPS_DSP_ABI_MINOR 0u
#endif
#include <cmath>
#include <cstdint>
#include <new>

extern "C" {
#define synaps_dsp_get_api synaps_c_core_get_api_water_core
#include "water_core_mod.c"
#undef synaps_dsp_get_api
}

namespace {

struct CppCoreInstance {
    synaps_dsp_instance_t* inner = nullptr;
    const synaps_dsp_api_t* api = nullptr;
    double sr = 48000.0;
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
        float lp_l = 0.0f;
    float lp_r = 0.0f;
float out_lp_l = 0.0f;
    float out_lp_r = 0.0f;
};

synaps_dsp_status_t cpp_create(double sample_rate, uint32_t max_block_frames, synaps_dsp_instance_t** out_instance) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_api_t* c_api = synaps_c_core_get_api_water_core();
    if (!c_api || !c_api->create) return SYNAPS_DSP_ERR_UNSUPPORTED;
    auto* inst = new (std::nothrow) CppCoreInstance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->api = c_api;
    inst->sr = sample_rate;
    inst->dc_l.set_cutoff_hz(40.0f, sample_rate);
    inst->dc_r.set_cutoff_hz(40.0f, sample_rate);
    synaps_dsp_status_t st = c_api->create(sample_rate, max_block_frames, &inst->inner);
    if (st != SYNAPS_DSP_OK || !inst->inner) {
        delete inst;
        return st != SYNAPS_DSP_OK ? st : SYNAPS_DSP_ERR_UNSUPPORTED;
    }
    *out_instance = reinterpret_cast<synaps_dsp_instance_t*>(inst);
    return SYNAPS_DSP_OK;
}

void cpp_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    auto* inst = reinterpret_cast<CppCoreInstance*>(instance);
    if (inst->api && inst->api->destroy && inst->inner) inst->api->destroy(inst->inner);
    delete inst;
}

synaps_dsp_status_t cpp_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<CppCoreInstance*>(instance);
    inst->dc_l.reset();
    inst->dc_r.reset();
    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;
    if (inst->api && inst->api->reset && inst->inner) return inst->api->reset(inst->inner, seed);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t cpp_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_frames) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<CppCoreInstance*>(instance);
    inst->sr = sample_rate;
    inst->dc_l.set_cutoff_hz(40.0f, sample_rate);
    inst->dc_r.set_cutoff_hz(40.0f, sample_rate);
    inst->dc_l.reset();
    inst->dc_r.reset();
    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;
    if (inst->api && inst->api->set_sample_rate && inst->inner) {
        return inst->api->set_sample_rate(inst->inner, sample_rate, max_block_frames);
    }
    return SYNAPS_DSP_OK;
}

void cpp_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!instance || !out_spec) return;
    auto* inst = reinterpret_cast<const CppCoreInstance*>(instance);
    if (inst->api && inst->api->get_io_spec) inst->api->get_io_spec(inst->inner, out_spec);
}

uint32_t cpp_get_param_count(const synaps_dsp_instance_t* instance) {
    if (!instance) return 0u;
    auto* inst = reinterpret_cast<const CppCoreInstance*>(instance);
    return (inst->api && inst->api->get_param_count) ? inst->api->get_param_count(inst->inner) : 0u;
}

synaps_dsp_status_t cpp_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    if (!instance || !out_info) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<const CppCoreInstance*>(instance);
    return (inst->api && inst->api->get_param_info) ? inst->api->get_param_info(inst->inner, index, out_info) : SYNAPS_DSP_ERR_INVALID_ARG;
}

synaps_dsp_status_t cpp_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<CppCoreInstance*>(instance);
    return (inst->api && inst->api->set_param) ? inst->api->set_param(inst->inner, index, value) : SYNAPS_DSP_ERR_INVALID_ARG;
}

float cpp_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance) return 0.0f;
    auto* inst = reinterpret_cast<const CppCoreInstance*>(instance);
    return (inst->api && inst->api->get_param) ? inst->api->get_param(inst->inner, index) : 0.0f;
}

synaps_dsp_status_t cpp_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance || !ctx) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<CppCoreInstance*>(instance);
    synaps_dsp_status_t st = SYNAPS_DSP_ERR_UNSUPPORTED;
    if (inst->api && inst->api->process && inst->inner) st = inst->api->process(inst->inner, ctx);
    if (st == SYNAPS_DSP_OK && ctx->audio_out && ctx->num_frames > 0u) {
        float* l = ctx->audio_out[0];
        float* r = ctx->audio_out[1] ? ctx->audio_out[1] : nullptr;
        const double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : 48000.0;
        const float lp_a = std::clamp(static_cast<float>(2.0 * 3.14159265358979323846 * 9500.0 / sr), 0.05f, 0.95f);
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            float vl = l ? inst->dc_l.process(l[i]) : 0.0f;
            float vr = r ? inst->dc_r.process(r[i]) : vl;
            inst->lp_l += lp_a * (vl - inst->lp_l);
            inst->lp_r += lp_a * (vr - inst->lp_r);
            vl = inst->lp_l;
            vr = inst->lp_r;
            if (vl > 0.98f || vl < -0.98f) vl = 0.98f * std::tanh(vl);
            if (vr > 0.98f || vr < -0.98f) vr = 0.98f * std::tanh(vr);
            if (l) l[i] = vl;
            if (r) r[i] = vr;
        }
    }
    return st;
}

synaps_dsp_api_t g_cpp_api = {
    SYNAPS_DSP_ABI_MAJOR,
    SYNAPS_DSP_ABI_MINOR,
    cpp_create,
    cpp_destroy,
    cpp_reset,
    cpp_set_sample_rate,
    cpp_get_io_spec,
    cpp_get_param_count,
    cpp_get_param_info,
    cpp_set_param,
    cpp_get_param,
    cpp_process,
};

} // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_cpp_api;
}
