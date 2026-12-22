#include "synaps_dsp.h"
#include "synaps_adda.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SV_TWO_PI (6.28318530717958647692f)
#define SV_DEFAULT_SEED 1337ULL

enum {
    P_FREQ_HZ = 0,
    P_WAVEFORM = 1,
    P_DRIVE = 2,
    P_DECAY_MS = 3,
    P_SUB_OCTAVE = 4,
    P_LP_HZ = 5,
    P_LEVEL = 6,
    P_COUNT = 7
};

typedef struct sv_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng;
    float params[P_COUNT];
    float smooth[P_COUNT];
    float ph_main;
    float ph_sub;
    float env;
    float declick;
    float trig_acc;
    float lp;
    float dc_x, dc_y;
    float last_l, last_r;
    synaps_adda_state_t adda_l;
    synaps_adda_state_t adda_r;
} sv_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "freq_hz",    "Freq Hz",    "Hz", "Sub",    28.0f,  180.0f,  55.0f,  0.5f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "waveform",   "Waveform",   "",   "Sub",    0.0f,   2.0f,    0.0f,   1.0f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    { 2u, "drive",      "Drive",      "",   "Sub",    0.0f,   1.0f,    0.28f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "decay_ms",   "Decay ms",   "ms", "Env",    40.0f,  1500.0f, 380.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "sub_octave", "Sub Octave", "",   "Sub",    0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "lp_hz",      "LP Hz",      "Hz", "Filter", 90.0f,  2400.0f, 460.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.75f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, SV_TWO_PI);
    return x < 0.0f ? x + SV_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x);
    float k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f;
    float over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static inline uint64_t sm64(uint64_t* st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static inline float rnd01(sv_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static void sv_reset_state(sv_inst_t* inst, uint64_t seed) {
    double sr = (inst && inst->sr > 1.0) ? inst->sr : 48000.0;
    synaps_adda_reset(&inst->adda_l, sr);
    synaps_adda_reset(&inst->adda_r, sr);
    inst->seed = seed ? seed : SV_DEFAULT_SEED;
    inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->ph_main = wrap2pi(rnd01(inst) * SV_TWO_PI);
    inst->ph_sub = wrap2pi(rnd01(inst) * SV_TWO_PI);
    inst->env = 0.65f;
    inst->declick = 1.0f;
    inst->trig_acc = 0.0f;
    inst->lp = 0.0f;
    inst->dc_x = inst->dc_y = 0.0f;
    inst->last_l = inst->last_r = 0.0f;
}
static void sv_trig(sv_inst_t* inst, float vel) {
    inst->env = 0.4f * inst->env + 0.6f * clampf(0.55f + 0.45f * vel, 0.25f, 1.0f);
    inst->declick = 0.02f;
    inst->lp *= 0.6f;
}
static synaps_dsp_status_t sv_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    sv_inst_t* inst = (sv_inst_t*)calloc(1, sizeof(sv_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    sv_reset_state(inst, SV_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}
static void sv_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t sv_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    sv_reset_state((sv_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t sv_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    sv_inst_t* inst = (sv_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb;
    sv_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}
static void sv_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const sv_inst_t* inst = (const sv_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t sv_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t sv_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t sv_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    sv_inst_t* inst = (sv_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float sv_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const sv_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t sv_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    sv_inst_t* inst = (sv_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float f = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (f > 180.0f) f *= 0.5f;
                while (f < 28.0f) f *= 2.0f;
                inst->params[P_FREQ_HZ] = clampf(f, 28.0f, 180.0f);
            }
            sv_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.8f);
        }
    }

    float sc = clampf(SV_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-SV_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-SV_TWO_PI * 18.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;

        float f0 = clampf(inst->smooth[P_FREQ_HZ] * powf(2.0f, cv0 * 0.25f), 28.0f, 220.0f);
        int wave = (int)lroundf(clampf(inst->smooth[P_WAVEFORM], 0.0f, 2.0f));
        float drv = clampf(inst->smooth[P_DRIVE] + cv1 * 0.15f, 0.0f, 1.0f);
        float dec_s = clampf(inst->smooth[P_DECAY_MS] * 0.001f, 0.04f, 1.5f);
        float sub_oct = clampf(inst->smooth[P_SUB_OCTAVE], 0.0f, 1.0f);
        float lp_hz = clampf(inst->smooth[P_LP_HZ], 90.0f, 2400.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 1.25f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; sv_trig(inst, 0.78f); }
        inst->env *= expf(-inv_sr / dec_s);
        if (inst->env < 1e-6f) inst->env = 0.0f;
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        inst->ph_main = wrap2pi(inst->ph_main + SV_TWO_PI * f0 * inv_sr);
        inst->ph_sub = wrap2pi(inst->ph_sub + SV_TWO_PI * (f0 * 0.5f) * inv_sr);

        float norm = inst->ph_main / SV_TWO_PI;
        float main_sig = sinf(inst->ph_main);
        if (wave == 1) main_sig = 4.0f * fabsf(norm - 0.5f) - 1.0f;
        else if (wave == 2) main_sig = sinf(main_sig * (1.2f + 2.6f * drv));

        float sub_q = sinf(inst->ph_sub * 0.5f + 0.12f * sinf(inst->ph_sub));
        float sub_sig = (0.88f * sinf(inst->ph_sub) + 0.12f * sub_q) * sub_oct * 0.50f;
        float raw = softclip((main_sig * 0.72f + sub_sig) * (1.0f + drv * 1.8f), 0.78f);

        float fa = clampf(SV_TWO_PI * lp_hz * inv_sr, 0.003f, 0.65f);
        inst->lp += fa * (raw - inst->lp);

        float e_gain = (0.18f + 0.82f * inst->env) * (0.35f + 0.65f * dcs);
        float s = inst->lp * e_gain;

        float dc = s - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = s; inst->dc_y = dc;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float y = softclip(dc * g, 0.68f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        y = clampf(y, pl - max_step, pl + max_step);
        ol[i] = y;
        orr[i] = clampf(y, pr - max_step, pr + max_step);
        inst->last_l = ol[i];
        inst->last_r = orr[i];
    }
        {
        sv_inst_t* inst = (sv_inst_t*)instance;
        synaps_adda_cfg_t cfg = { 1.0f, 20.0f, 0.0f, 1.0f };
        double sr = (ctx->sample_rate > 1.0) ? ctx->sample_rate : ((inst->sr > 1.0) ? inst->sr : 48000.0);
        if (inst->adda_l.sr <= 1.0) synaps_adda_reset(&inst->adda_l, sr);
        if (inst->adda_r.sr <= 1.0) synaps_adda_reset(&inst->adda_r, sr);
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            float sp = 0.04f * sinf(inst->ph_sub);
            float xl = ol[i] + sp * orr[i];
            float xr = orr[i] - sp * ol[i];
            float al = synaps_adda_process_sample(&inst->adda_l, &cfg, xl, 1.0f);
            float ar = synaps_adda_process_sample(&inst->adda_r, &cfg, xr, 1.0f);
            float sv_dc_r = dc_r * 0.988f;
            float dl = al - inst->dc_x + sv_dc_r * inst->dc_y; inst->dc_x = al; inst->dc_y = dl;
            ol[i] = softclip(dl, 0.72f);
            orr[i] = softclip(ar - 0.15f * (al - dl), 0.72f);
        }
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    sv_create, sv_destroy, sv_reset, sv_set_sr, sv_io,
    sv_pcount, sv_pinfo, sv_sparam, sv_gparam, sv_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
