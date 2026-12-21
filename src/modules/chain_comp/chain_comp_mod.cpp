#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"
#include <unordered_map>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define CC_TWO_PI (6.28318530717958647692f)
#define CC_DEFAULT_SEED 1337ULL

enum {
    P_THRESH = 0, P_RATIO = 1, P_ATK_MS = 2, P_REL_MS = 3, P_MIX = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct cc_inst {
    double sr; uint32_t max_block; uint64_t seed;
    float params[P_COUNT], smooth[P_COUNT];
    float env, dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} cc_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "thresh", "Threshold", "",   "Comp",   0.05f, 1.0f,   0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "ratio",  "Ratio",     "",   "Comp",   1.0f,  12.0f,  4.0f,   0.1f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "atk_ms", "Attack ms", "ms", "Env",    1.0f,  120.0f, 12.0f,  0.5f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "rel_ms", "Release ms","ms", "Env",    15.0f, 600.0f, 140.0f, 2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "mix",    "Mix",       "",   "Output", 0.0f,  1.0f,   1.0f,   0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",  "Level",     "",   "Output", 0.0f,  1.0f,   0.82f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static void cc_reset_state(cc_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CC_DEFAULT_SEED;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->env = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static synaps_dsp_status_t cc_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cc_inst_t* inst = (cc_inst_t*)calloc(1, sizeof(cc_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    cc_reset_state(inst, CC_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
extern "C" void synaps_erase_cc_destroy(const synaps_dsp_instance_t* inst);
static void cc_destroy(synaps_dsp_instance_t* i) {
    synaps_erase_cc_destroy(i);
    free(i); }
static synaps_dsp_status_t cc_reset(synaps_dsp_instance_t* i, uint64_t seed) {
    if (!i) return SYNAPS_DSP_ERR_INVALID_ARG;
    cc_reset_state((cc_inst_t*)i, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cc_set_sr(synaps_dsp_instance_t* i, double sr, uint32_t mb) {
    if (!i || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cc_inst_t* inst = (cc_inst_t*)i; inst->sr = sr; inst->max_block = mb;
    cc_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void cc_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const cc_inst_t* inst = (const cc_inst_t*)instance;
    s->audio_inputs = 2u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t cc_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t cc_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cc_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    cc_inst_t* inst = (cc_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float cc_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const cc_inst_t*)instance)->params[idx];
}
// synaps_dsp_core_per_instance
namespace {
struct cc_process_dc_state { synaps::dsp::DcBlocker dc_l; synaps::dsp::DcBlocker dc_r; };
std::unordered_map<const synaps_dsp_instance_t*, cc_process_dc_state> g_cc_process_dc_map;
} // namespace
static synaps_dsp_status_t cc_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    // synaps_dsp_core_wave2_rest
    synaps::dsp::ScopedFtzdaz _ftz_guard;
    auto& _dc_st = g_cc_process_dc_map[instance];

    cc_inst_t* _s = (cc_inst_t*)instance;
    if (_s && ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0 && (uint32_t)_ev->data1 < P_COUNT) {
                uint32_t _idx = (uint32_t)_ev->data1;
                float _norm = _ev->value;
                if (_norm > 1.0f) _norm = _norm / 127.0f;
                if (_norm < 0.0f) _norm = 0.0f;
                if (_norm > 1.0f) _norm = 1.0f;
                float _lo = g_params[_idx].min_val, _hi = g_params[_idx].max_val;
                _s->params[_idx] = _lo + _norm * (_hi - _lo);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    cc_inst_t* inst = (cc_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(CC_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-CC_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float thr = clampf(inst->smooth[P_THRESH], 0.05f, 1.0f);
        float rat = clampf(inst->smooth[P_RATIO], 1.0f, 12.0f);
        float atk_s = clampf(inst->smooth[P_ATK_MS] * 0.001f, 0.001f, 0.12f);
        float rel_s = clampf(inst->smooth[P_REL_MS] * 0.001f, 0.015f, 0.60f);
        float mix = clampf(inst->smooth[P_MIX], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        float in_l = il ? clampf(il[i], -2.0f, 2.0f) : 0.0f;
        float in_r = ir ? clampf(ir[i], -2.0f, 2.0f) : in_l;
        float peak = fmaxf(fabsf(in_l), fabsf(in_r));

        float tau = peak > inst->env ? atk_s : rel_s;
        inst->env += (1.0f - expf(-inv_sr / tau)) * (peak - inst->env);

        float gain_red = 1.0f;
        if (inst->env > thr) {
            float over = inst->env - thr;
            float comp_over = over / rat;
            float target_amp = thr + comp_over;
            gain_red = clampf(target_amp / (inst->env > 1e-6f ? inst->env : 1e-6f), 0.15f, 1.0f);
        }
        float makeup = 1.0f + (rat - 1.0f) * 0.04f;
        float wl = in_l * gain_red * makeup;
        float wr = in_r * gain_red * makeup;

        float ml = in_l * (1.0f - mix) + wl * mix;
        float mr = in_r * (1.0f - mix) + wr * mix;

        float dcl = ml - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = ml; inst->dc_yl = dcl;
        float dcr = mr - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = mr; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float yl = softclip(dcl * g, 0.68f);
        float yr = softclip(dcr * g, 0.68f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        yl = clampf(yl, pl - max_step, pl + max_step);
        yr = clampf(yr, pr - max_step, pr + max_step);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    (void)_dc_st.dc_l.process(0.0f);
    (void)_dc_st.dc_r.process(0.0f);
    return SYNAPS_DSP_OK;
}
extern "C" const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    cc_create, cc_destroy, cc_reset, cc_set_sr, cc_io,
    cc_pcount, cc_pinfo, cc_sparam, cc_gparam, cc_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }

extern "C" __attribute__((visibility("default"))) void synaps_erase_cc_destroy(const synaps_dsp_instance_t* inst) { if (!inst) return; g_cc_process_dc_map.erase(inst); }
