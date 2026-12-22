#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CS_TWO_PI (6.28318530717958647692f)
#define CS_VOICES 4u
#define CS_DLY_SEC 1.50f
#define CS_DEFAULT_SEED 1337ULL

enum {
    P_ROOT_HZ = 0, P_CHORD_TYPE = 1, P_VOICING = 2, P_DELAY_MS = 3,
    P_FEEDBACK = 4, P_LP_CUTOFF = 5, P_WET_DRY = 6, P_LEVEL = 7, P_COUNT = 8
};

typedef struct cs_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float ph[CS_VOICES], env, declick, trig_acc, lp_l, lp_r;
    float* dl; float* dr; uint32_t cap, widx;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} cs_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "root_hz",    "Root Hz",    "Hz", "Chord",  45.0f,  260.0f,  82.0f,  1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "chord_type", "Chord Type", "",   "Chord",  0.0f,   2.0f,    0.0f,   1.0f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    { 2u, "voicing",    "Voicing",    "",   "Chord",  0.0f,   2.0f,    1.0f,   1.0f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    { 3u, "delay_ms",   "Delay ms",   "ms", "Echo",   40.0f,  1200.0f, 340.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "feedback",   "Feedback",   "",   "Echo",   0.0f,   0.85f,   0.48f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_cutoff",  "LP Cutoff",  "Hz", "Filter", 160.0f, 6800.0f, 1650.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "wet_dry",    "Wet/Dry",    "",   "Echo",   0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, CS_TWO_PI);
    return x < 0.0f ? x + CS_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static inline uint64_t sm64(uint64_t* st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static inline float rnd01(cs_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static synaps_dsp_status_t cs_realloc(cs_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)CS_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl); free(inst->dr);
    inst->dl = l; inst->dr = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void cs_reset_state(cs_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CS_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    for (uint32_t v = 0u; v < CS_VOICES; ++v) inst->ph[v] = wrap2pi(rnd01(inst) * CS_TWO_PI);
    inst->env = 0.65f; inst->declick = 1.0f; inst->trig_acc = 0.0f;
    inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->dl && inst->cap > 0u) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr && inst->cap > 0u) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
}
static void cs_trig(cs_inst_t* inst, float vel) {
    inst->env = 0.4f * inst->env + 0.6f * clampf(0.55f + 0.45f * vel, 0.25f, 1.0f);
    inst->declick = 0.02f;
    inst->lp_l *= 0.6f; inst->lp_r *= 0.6f;
}
static synaps_dsp_status_t cs_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cs_inst_t* inst = (cs_inst_t*)calloc(1, sizeof(cs_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (cs_realloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    cs_reset_state(inst, CS_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void cs_destroy(synaps_dsp_instance_t* instance) {
    cs_inst_t* inst = (cs_inst_t*)instance;
    if (!inst) return;
    free(inst->dl); free(inst->dr); free(inst);
}
static synaps_dsp_status_t cs_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    cs_reset_state((cs_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cs_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cs_inst_t* inst = (cs_inst_t*)instance;
    if (cs_realloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; cs_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void cs_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const cs_inst_t* inst = (const cs_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t cs_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t cs_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cs_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    cs_inst_t* inst = (cs_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float cs_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const cs_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t cs_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    cs_inst_t* inst = (cs_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float f = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (f > 260.0f) f *= 0.5f;
                while (f < 45.0f) f *= 2.0f;
                inst->params[P_ROOT_HZ] = clampf(f, 45.0f, 260.0f);
            }
            cs_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.8f);
        }
    }

    static const float chords[3][4] = {
        { 1.0f, 1.18921f, 1.49831f, 1.78180f }, /* m7 */
        { 1.0f, 1.18921f, 1.49831f, 2.24492f }, /* m9 */
        { 1.0f, 1.33484f, 1.49831f, 2.00000f }  /* sus4/oct */
    };
    float sc = clampf(CS_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-CS_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-CS_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float root = clampf(inst->smooth[P_ROOT_HZ] * powf(2.0f, cv0 * 0.25f), 45.0f, 260.0f);
        int ctype = (int)lroundf(clampf(inst->smooth[P_CHORD_TYPE], 0.0f, 2.0f));
        int voic = (int)lroundf(clampf(inst->smooth[P_VOICING], 0.0f, 2.0f));
        float d_ms = clampf(inst->smooth[P_DELAY_MS], 40.0f, 1200.0f);
        float fb = clampf(inst->smooth[P_FEEDBACK], 0.0f, 0.76f);
        float lp_hz = clampf(inst->smooth[P_LP_CUTOFF], 160.0f, 6800.0f);
        float wd = clampf(inst->smooth[P_WET_DRY], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 1.5f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; cs_trig(inst, 0.75f + 0.2f * rnd01(inst)); }
        inst->env *= expf(-inv_sr / 0.22f);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float sl = 0.0f, sr_v = 0.0f;
        for (uint32_t v = 0u; v < CS_VOICES; ++v) {
            float ratio = chords[ctype][v];
            if (voic == 1 && v == 0u) ratio *= 2.0f;
            else if (voic == 2 && v == 3u) ratio *= 0.5f;
            float fv = clampf(root * ratio * (1.0f + ((float)v - 1.5f) * 0.0025f), 28.0f, 4500.0f);
            inst->ph[v] = wrap2pi(inst->ph[v] + CS_TWO_PI * fv * inv_sr);
            float w = sinf(inst->ph[v]) + 0.35f * sinf(inst->ph[v] * 2.0f);
            float pan = (float)v / (float)(CS_VOICES - 1u);
            sl += w * (0.16f * (1.0f - 0.3f * pan));
            sr_v += w * (0.16f * (1.0f - 0.3f * (1.0f - pan)));
        }

        float amp = (0.16f + 0.84f * inst->env) * (0.35f + 0.65f * dcs);
        float fa = clampf(CS_TWO_PI * lp_hz * (0.6f + 0.8f * inst->env) * inv_sr, 0.004f, 0.70f);
        inst->lp_l += fa * (sl * amp - inst->lp_l);
        inst->lp_r += fa * (sr_v * amp - inst->lp_r);

        uint32_t ds_l = (uint32_t)clampf((float)sr * d_ms * 0.001f, 32.0f, (float)(cap - 8u));
        uint32_t ds_r = (uint32_t)clampf((float)sr * d_ms * 0.00125f, 32.0f, (float)(cap - 8u));
        float el = inst->dl[(inst->widx + cap - ds_l) % cap];
        float er = inst->dr[(inst->widx + cap - ds_r) % cap];
        inst->dl[inst->widx] = softclip(inst->lp_l * 0.55f + er * fb, 0.78f);
        inst->dr[inst->widx] = softclip(inst->lp_r * (0.55f + 0.04f * inst->env) + el * fb, 0.78f);
        inst->widx = (inst->widx + 1u) % cap;

        float dry_l = inst->lp_l * (1.0f - 0.5f * wd) + el * (0.35f + 0.45f * wd);
        float dry_r = inst->lp_r * (1.0f - 0.5f * wd) + er * (0.35f + 0.45f * wd);

        float dcl = dry_l - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = dry_l; inst->dc_yl = dcl;
        float dcr = dry_r - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = dry_r; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.88f, 0.0f, 0.92f);
        float yl = softclip(dcl * g, 0.65f);
        float yr = softclip(dcr * g, 0.65f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        yl = clampf(yl, pl - max_step, pl + max_step);
        yr = clampf(yr, pr - max_step, pr + max_step);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    cs_create, cs_destroy, cs_reset, cs_set_sr, cs_io,
    cs_pcount, cs_pinfo, cs_sparam, cs_gparam, cs_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
