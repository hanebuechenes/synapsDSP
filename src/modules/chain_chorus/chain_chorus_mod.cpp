#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"
#include <unordered_map>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CCH_TWO_PI (6.28318530717958647692f)
#define CCH_BUF_SEC 0.12f
#define CCH_DEFAULT_SEED 1337ULL

enum {
    P_RATE_HZ = 0, P_DEPTH = 1, P_DELAY_MS = 2, P_SPREAD = 3, P_MIX = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct cch_inst {
    double sr; uint32_t max_block; uint64_t seed;
    float params[P_COUNT], smooth[P_COUNT];
    float lfo_ph;
    float* dl; float* dr; uint32_t cap, widx;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} cch_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "rate_hz",  "Rate Hz",  "Hz", "LFO",    0.10f, 6.0f, 0.85f, 0.01f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "depth",    "Depth",    "",   "LFO",    0.0f,  1.0f, 0.55f, 0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "delay_ms", "Delay ms", "ms", "Chorus", 4.0f,  35.0f,14.0f, 0.2f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "spread",   "Spread",   "",   "Chorus", 0.0f,  1.0f, 0.70f, 0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "mix",      "Mix",      "",   "Output", 0.0f,  1.0f, 0.45f, 0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",    "Level",    "",   "Output", 0.0f,  1.0f, 0.80f, 0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, CCH_TWO_PI);
    return x < 0.0f ? x + CCH_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static synaps_dsp_status_t cch_alloc(cch_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)CCH_BUF_SEC) + 64u;
    if (cap < 4096u) cap = 4096u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl); free(inst->dr);
    inst->dl = l; inst->dr = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void cch_reset_state(cch_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CCH_DEFAULT_SEED;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->lfo_ph = 0.0f; inst->widx = 0u;
    if (inst->dl) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static synaps_dsp_status_t cch_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cch_inst_t* inst = (cch_inst_t*)calloc(1, sizeof(cch_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (cch_alloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    cch_reset_state(inst, CCH_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
extern "C" void synaps_erase_cch_destroy(const synaps_dsp_instance_t* inst);
static void cch_destroy(synaps_dsp_instance_t* instance) {
    cch_inst_t* inst = (cch_inst_t*)instance;
    if (!inst) return;
    synaps_erase_cch_destroy(instance);
    free(inst->dl); free(inst->dr); free(inst);
}
static synaps_dsp_status_t cch_reset(synaps_dsp_instance_t* i, uint64_t seed) {
    if (!i) return SYNAPS_DSP_ERR_INVALID_ARG;
    cch_reset_state((cch_inst_t*)i, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cch_set_sr(synaps_dsp_instance_t* i, double sr, uint32_t mb) {
    if (!i || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cch_inst_t* inst = (cch_inst_t*)i;
    if (cch_alloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; cch_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void cch_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const cch_inst_t* inst = (const cch_inst_t*)instance;
    s->audio_inputs = 2u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t cch_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t cch_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cch_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    cch_inst_t* inst = (cch_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float cch_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const cch_inst_t*)instance)->params[idx];
}
// synaps_dsp_core_wave3_dc
namespace {
struct cch_process_dc_state { synaps::dsp::DcBlocker dc_l; synaps::dsp::DcBlocker dc_r; };
std::unordered_map<const synaps_dsp_instance_t*, cch_process_dc_state> g_cch_process_dc_map;
} // namespace
static synaps_dsp_status_t cch_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    synaps::dsp::ScopedFtzdaz _ftz_guard;
    auto& _dc_st = g_cch_process_dc_map[instance];

    cch_inst_t* _s = (cch_inst_t*)instance;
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
    cch_inst_t* inst = (cch_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(CCH_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-CCH_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float rate = clampf(inst->smooth[P_RATE_HZ], 0.10f, 6.0f);
        float dep = clampf(inst->smooth[P_DEPTH], 0.0f, 1.0f);
        float d_ms = clampf(inst->smooth[P_DELAY_MS], 4.0f, 35.0f);
        float spr = clampf(inst->smooth[P_SPREAD], 0.0f, 1.0f);
        float mix = clampf(inst->smooth[P_MIX], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        float in_l = il ? clampf(il[i], -2.0f, 2.0f) : 0.0f;
        float in_r = ir ? clampf(ir[i], -2.0f, 2.0f) : in_l;

        inst->dl[inst->widx] = in_l;
        inst->dr[inst->widx] = in_r;

        inst->lfo_ph = wrap2pi(inst->lfo_ph + CCH_TWO_PI * rate * inv_sr);
        float mod_l = sinf(inst->lfo_ph) * dep * 4.5f;
        float mod_r = sinf(inst->lfo_ph + spr * 3.14159f) * dep * 4.5f;

        float sl = clampf((float)sr * (d_ms + mod_l) * 0.001f, 16.0f, (float)(cap - 8u));
        float sr_d = clampf((float)sr * (d_ms + mod_r) * 0.001f, 16.0f, (float)(cap - 8u));
        uint32_t il0 = (uint32_t)sl;
        uint32_t ir0 = (uint32_t)sr_d;
        float fl = sl - (float)il0;
        float fr = sr_d - (float)ir0;
        uint32_t idx_l0 = (inst->widx + cap - il0) % cap;
        uint32_t idx_l1 = (idx_l0 + cap - 1u) % cap;
        uint32_t idx_r0 = (inst->widx + cap - ir0) % cap;
        uint32_t idx_r1 = (idx_r0 + cap - 1u) % cap;
        float cl = inst->dl[idx_l0] + fl * (inst->dl[idx_l1] - inst->dl[idx_l0]);
        float cr = inst->dr[idx_r0] + fr * (inst->dr[idx_r1] - inst->dr[idx_r0]);
        inst->widx = (inst->widx + 1u) % cap;

        float ml = in_l * (1.0f - mix) + (in_l * 0.6f + cl * 0.5f) * mix;
        float mr = in_r * (1.0f - mix) + (in_r * 0.6f + cr * 0.5f) * mix;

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
    cch_create, cch_destroy, cch_reset, cch_set_sr, cch_io,
    cch_pcount, cch_pinfo, cch_sparam, cch_gparam, cch_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }

extern "C" __attribute__((visibility("default"))) void synaps_erase_cch_destroy(const synaps_dsp_instance_t* inst) { if (!inst) return; g_cch_process_dc_map.erase(inst); }
