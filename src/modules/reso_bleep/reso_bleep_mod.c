#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RB_TWO_PI (6.28318530717958647692f)
#define RB_DEFAULT_SEED 1337ULL

enum {
    P_PING_HZ = 0, P_RESO = 1, P_DECAY_MS = 2, P_PULSE_W = 3, P_DRIVE = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct rb_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float imp_env, ping_env, declick, trig_acc, lp, bp;
    float dc_x, dc_y, last_l, last_r;
} rb_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "ping_hz",     "Ping Hz",     "Hz", "Ping",   50.0f,  2600.0f, 440.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "resonance",   "Resonance",   "",   "Ping",   0.1f,   0.94f,   0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "decay_ms",    "Decay ms",    "ms", "Env",    12.0f,  750.0f,  110.0f, 2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "pulse_width", "Pulse Width", "",   "Pulse",  0.05f,  0.90f,   0.35f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "drive",       "Drive",       "",   "Ping",   0.0f,   1.0f,    0.30f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",       "Level",       "",   "Output", 0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
static inline uint64_t sm64(uint64_t* st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static inline float rnd01(rb_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static void rb_reset_state(rb_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : RB_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->imp_env = 0.55f; inst->ping_env = 0.72f; inst->declick = 1.0f;
    inst->trig_acc = 0.0f; inst->lp = inst->bp = 0.0f;
    inst->dc_x = inst->dc_y = inst->last_l = inst->last_r = 0.0f;
}
static void rb_trig(rb_inst_t* inst, float vel) {
    inst->imp_env = clampf(0.5f + 0.5f * vel, 0.25f, 1.0f);
    inst->ping_env = 0.4f * inst->ping_env + 0.6f * clampf(0.55f + 0.45f * vel, 0.25f, 1.0f);
    inst->declick = 0.02f;
}
static synaps_dsp_status_t rb_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_inst_t* inst = (rb_inst_t*)calloc(1, sizeof(rb_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    rb_reset_state(inst, RB_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void rb_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t rb_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_reset_state((rb_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t rb_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_inst_t* inst = (rb_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb; rb_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void rb_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const rb_inst_t* inst = (const rb_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t rb_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t rb_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t rb_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_inst_t* inst = (rb_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float rb_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const rb_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t rb_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    rb_inst_t* inst = (rb_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float f = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (f > 2600.0f) f *= 0.5f;
                while (f < 50.0f) f *= 2.0f;
                inst->params[P_PING_HZ] = clampf(f, 50.0f, 2600.0f);
            }
            rb_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.8f);
        }
    }

    float sc = clampf(RB_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-RB_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-RB_TWO_PI * 40.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float phz = clampf(inst->smooth[P_PING_HZ], 50.0f, 2600.0f);
        float res = clampf(inst->smooth[P_RESO], 0.1f, 0.94f);
        float dec_s = clampf(inst->smooth[P_DECAY_MS] * 0.001f, 0.012f, 0.75f);
        float pw = clampf(inst->smooth[P_PULSE_W], 0.05f, 0.90f);
        float drv = clampf(inst->smooth[P_DRIVE], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 3.5f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; rb_trig(inst, 0.70f + 0.25f * rnd01(inst)); }

        inst->imp_env *= expf(-inv_sr / (0.004f + 0.025f * pw));
        inst->ping_env *= expf(-inv_sr / dec_s);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float exc = inst->imp_env * (0.25f + 0.75f * dcs);
        float fa = clampf(RB_TWO_PI * phz * inv_sr, 0.004f, 0.72f);
        float damp = clampf((1.0f - res) * 0.9f + 0.05f, 0.05f, 0.95f);

        float fb_coupling = 0.06f * res * inst->bp;
        inst->lp += fa * ((exc - damp * inst->bp + fb_coupling) - inst->lp);
        inst->bp += fa * (inst->lp - inst->bp - 0.03f * inst->lp * inst->lp * inst->bp);

        float ping_sig = softclip((inst->lp + inst->bp * (0.4f + 0.8f * res)) * (1.0f + drv * 2.0f), 0.75f);
        float s = ping_sig * (0.15f + 0.85f * inst->ping_env) * (0.35f + 0.65f * dcs);

        float dc = s - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = s; inst->dc_y = dc;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float y = softclip(dc * g, 0.65f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        y = clampf(y, pl - max_step, pl + max_step);
        ol[i] = y;
        orr[i] = clampf(y * 0.97f, pr - max_step, pr + max_step);
        inst->last_l = ol[i]; inst->last_r = orr[i];
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    rb_create, rb_destroy, rb_reset, rb_set_sr, rb_io,
    rb_pcount, rb_pinfo, rb_sparam, rb_gparam, rb_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
