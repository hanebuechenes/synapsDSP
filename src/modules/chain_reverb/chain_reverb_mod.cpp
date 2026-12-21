#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"
#include <unordered_map>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CR_TWO_PI (6.28318530717958647692f)
#define CR_COMBS 4u
#define CR_DEFAULT_SEED 1337ULL

enum {
    P_ROOM = 0, P_DAMP = 1, P_PREDELAY_MS = 2, P_WIDTH = 3, P_WET = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct cr_inst {
    double sr; uint32_t max_block; uint64_t seed;
    float params[P_COUNT], smooth[P_COUNT];
    float* comb_l[CR_COMBS]; float* comb_r[CR_COMBS];
    uint32_t comb_len[CR_COMBS]; uint32_t comb_idx[CR_COMBS];
    float comb_lp_l[CR_COMBS]; float comb_lp_r[CR_COMBS];
    float* ap_l; float* ap_r; uint32_t ap_len; uint32_t ap_idx;
    float* pre_l; float* pre_r; uint32_t pre_cap; uint32_t pre_idx;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} cr_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "room",        "Room Size",   "",   "Space",  0.10f, 0.92f,  0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "damp",        "Damping",     "",   "Space",  0.05f, 0.90f,  0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "predelay_ms", "Pre-Delay",   "ms", "Space",  0.0f,  150.0f, 18.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "width",       "Stereo Width","",   "Space",  0.0f,  1.0f,   0.78f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "wet",         "Wet Mix",     "",   "Output", 0.0f,  1.0f,   0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",       "Level",       "",   "Output", 0.0f,  1.0f,   0.80f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
static void cr_free_bufs(cr_inst_t* inst) {
    for (uint32_t c = 0u; c < CR_COMBS; ++c) {
        free(inst->comb_l[c]); free(inst->comb_r[c]);
        inst->comb_l[c] = inst->comb_r[c] = NULL;
    }
    free(inst->ap_l); free(inst->ap_r); inst->ap_l = inst->ap_r = NULL;
    free(inst->pre_l); free(inst->pre_r); inst->pre_l = inst->pre_r = NULL;
}
static synaps_dsp_status_t cr_alloc(cr_inst_t* inst, double sr) {
    cr_free_bufs(inst);
    static const float base_ms[CR_COMBS] = { 29.7f, 37.1f, 41.1f, 43.7f };
    float scale = (float)(sr / 48000.0);
    for (uint32_t c = 0u; c < CR_COMBS; ++c) {
        uint32_t len = (uint32_t)(base_ms[c] * 0.001f * (float)sr) + 16u;
        if (len < 64u) len = 64u;
        inst->comb_len[c] = len;
        inst->comb_idx[c] = 0u;
        inst->comb_lp_l[c] = inst->comb_lp_r[c] = 0.0f;
        inst->comb_l[c] = (float*)calloc((size_t)len, sizeof(float));
        inst->comb_r[c] = (float*)calloc((size_t)(len + 23u), sizeof(float));
        if (!inst->comb_l[c] || !inst->comb_r[c]) { cr_free_bufs(inst); return SYNAPS_DSP_ERR_ALLOC; }
    }
    inst->ap_len = (uint32_t)(12.6f * 0.001f * (float)sr) + 16u;
    if (inst->ap_len < 64u) inst->ap_len = 64u;
    inst->ap_idx = 0u;
    inst->ap_l = (float*)calloc((size_t)inst->ap_len, sizeof(float));
    inst->ap_r = (float*)calloc((size_t)inst->ap_len, sizeof(float));
    inst->pre_cap = (uint32_t)(0.20f * (float)sr) + 32u;
    inst->pre_idx = 0u;
    inst->pre_l = (float*)calloc((size_t)inst->pre_cap, sizeof(float));
    inst->pre_r = (float*)calloc((size_t)inst->pre_cap, sizeof(float));
    if (!inst->ap_l || !inst->ap_r || !inst->pre_l || !inst->pre_r) {
        cr_free_bufs(inst); return SYNAPS_DSP_ERR_ALLOC;
    }
    (void)scale;
    return SYNAPS_DSP_OK;
}
static void cr_reset_state(cr_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CR_DEFAULT_SEED;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    for (uint32_t c = 0u; c < CR_COMBS; ++c) {
        inst->comb_idx[c] = 0u; inst->comb_lp_l[c] = inst->comb_lp_r[c] = 0.0f;
        if (inst->comb_l[c]) memset(inst->comb_l[c], 0, (size_t)inst->comb_len[c] * sizeof(float));
        if (inst->comb_r[c]) memset(inst->comb_r[c], 0, (size_t)(inst->comb_len[c] + 23u) * sizeof(float));
    }
    inst->ap_idx = inst->pre_idx = 0u;
    if (inst->ap_l) memset(inst->ap_l, 0, (size_t)inst->ap_len * sizeof(float));
    if (inst->ap_r) memset(inst->ap_r, 0, (size_t)inst->ap_len * sizeof(float));
    if (inst->pre_l) memset(inst->pre_l, 0, (size_t)inst->pre_cap * sizeof(float));
    if (inst->pre_r) memset(inst->pre_r, 0, (size_t)inst->pre_cap * sizeof(float));
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static synaps_dsp_status_t cr_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cr_inst_t* inst = (cr_inst_t*)calloc(1, sizeof(cr_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (cr_alloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    cr_reset_state(inst, CR_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
extern "C" void synaps_erase_cr_destroy(const synaps_dsp_instance_t* inst);
static void cr_destroy(synaps_dsp_instance_t* instance) {
    cr_inst_t* inst = (cr_inst_t*)instance;
    if (!inst) return;
    cr_free_bufs(inst);
    synaps_erase_cr_destroy(instance);
    free(inst);
}
static synaps_dsp_status_t cr_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    cr_reset_state((cr_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cr_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cr_inst_t* inst = (cr_inst_t*)instance;
    if (cr_alloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; cr_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void cr_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const cr_inst_t* inst = (const cr_inst_t*)instance;
    s->audio_inputs = 2u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t cr_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t cr_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cr_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    cr_inst_t* inst = (cr_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float cr_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const cr_inst_t*)instance)->params[idx];
}
// synaps_dsp_core_per_instance

namespace {
struct cr_process_core_state {
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
    synaps::dsp::TanhAdaa adaa_l;
    synaps::dsp::TanhAdaa adaa_r;
};
std::unordered_map<const synaps_dsp_instance_t*, cr_process_core_state> g_cr_process_core_map;
} // namespace

static synaps_dsp_status_t cr_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    // synaps_dsp_core_wave2_rest
    synaps::dsp::ScopedFtzdaz _ftz_guard;
    auto& _core_st = g_cr_process_core_map[instance];

    cr_inst_t* _s = (cr_inst_t*)instance;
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
    cr_inst_t* inst = (cr_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(CR_TWO_PI * 22.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-CR_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float room = clampf(inst->smooth[P_ROOM], 0.10f, 0.90f);
        float damp = clampf(inst->smooth[P_DAMP], 0.05f, 0.90f);
        float pre_ms = clampf(inst->smooth[P_PREDELAY_MS], 0.0f, 150.0f);
        float width = clampf(inst->smooth[P_WIDTH], 0.0f, 1.0f);
        float wet = clampf(inst->smooth[P_WET], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        float in_l = il ? clampf(il[i], -2.0f, 2.0f) : 0.0f;
        float in_r = ir ? clampf(ir[i], -2.0f, 2.0f) : in_l;

        uint32_t pd = (uint32_t)clampf((float)sr * pre_ms * 0.001f, 0.0f, (float)(inst->pre_cap - 4u));
        inst->pre_l[inst->pre_idx] = in_l;
        inst->pre_r[inst->pre_idx] = in_r;
        float xl = inst->pre_l[(inst->pre_idx + inst->pre_cap - pd) % inst->pre_cap];
        float xr = inst->pre_r[(inst->pre_idx + inst->pre_cap - pd) % inst->pre_cap];
        inst->pre_idx = (inst->pre_idx + 1u) % inst->pre_cap;

        float sum_l = 0.0f, sum_r = 0.0f;
        float lp_a = clampf(1.0f - damp * 0.85f, 0.05f, 0.95f);
        for (uint32_t c = 0u; c < CR_COMBS; ++c) {
            uint32_t l_len = inst->comb_len[c];
            uint32_t r_len = l_len + 23u;
            float dl = inst->comb_l[c][inst->comb_idx[c]];
            float dr = inst->comb_r[c][inst->comb_idx[c] % r_len];
            inst->comb_lp_l[c] += lp_a * (dl - inst->comb_lp_l[c]);
            inst->comb_lp_r[c] += lp_a * (dr - inst->comb_lp_r[c]);
            inst->comb_l[c][inst->comb_idx[c]] = softclip(xl * 0.35f + inst->comb_lp_l[c] * room, 0.75f);
            inst->comb_r[c][inst->comb_idx[c] % r_len] = softclip(xr * 0.35f + inst->comb_lp_r[c] * room, 0.75f);
            inst->comb_idx[c] = (inst->comb_idx[c] + 1u) % l_len;
            sum_l += inst->comb_lp_l[c] * 0.35f;
            sum_r += inst->comb_lp_r[c] * 0.35f;
        }

        float ap_dl = inst->ap_l[inst->ap_idx];
        float ap_dr = inst->ap_r[inst->ap_idx];
        float g_ap = 0.5f;
        float y_apl = -g_ap * sum_l + ap_dl;
        inst->ap_l[inst->ap_idx] = softclip(sum_l + g_ap * y_apl, 0.78f);
        float y_apr = -g_ap * sum_r + ap_dr;
        inst->ap_r[inst->ap_idx] = softclip(sum_r + g_ap * y_apr, 0.78f);
        inst->ap_idx = (inst->ap_idx + 1u) % inst->ap_len;

        float mid = 0.5f * (y_apl + y_apr);
        float side = 0.5f * (y_apl - y_apr) * (0.3f + 1.3f * width);
        float vl = mid + side;
        float vr = mid - side;

        float ml = in_l * (1.0f - wet) + vl * wet;
        float mr = in_r * (1.0f - wet) + vr * wet;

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
        yl = _core_st.adaa_l.process(yl, 1.08f);
        yr = _core_st.adaa_r.process(yr, 1.08f);
        yl = _core_st.dc_l.process(yl);
        yr = _core_st.dc_r.process(yr);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}
extern "C" const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    cr_create, cr_destroy, cr_reset, cr_set_sr, cr_io,
    cr_pcount, cr_pinfo, cr_sparam, cr_gparam, cr_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }

extern "C" __attribute__((visibility("default"))) void synaps_erase_cr_destroy(const synaps_dsp_instance_t* inst) { if (!inst) return; g_cr_process_core_map.erase(inst); }
