#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define JG_TWO_PI 6.28318530717958647692f
#define JG_DEFAULT_SEED 1337ULL
#define JG_MAX_ROOM_SEC 3.20f
#define JG_WOOD_MODES 4u
#define JG_FAUNA_VOICES 4u
#define JG_DROP_MODES 3u

typedef enum jg_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_MORPH,
    PARAM_EVOLUTION,
    PARAM_CANOPY_WIND,
    PARAM_WOOD_RES,
    PARAM_FAUNA_AMT,
    PARAM_HUMIDITY,
    PARAM_FROST_LP,
    PARAM_ECHO_FB,
    PARAM_ROOM_DEPTH,
    PARAM_AZIMUTH_3D,
    PARAM_ELEVATION_3D,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} jg_param_idx_t;

typedef struct jg_resonator {
    float y1;
    float y2;
} jg_resonator_t;

typedef struct jg_fauna_voice {
    float ph_car;
    float ph_mod;
    float ph_env;
    float env_smooth;
    float hz_base;
    float pan_pos;
    float pan_target;
    float timer;
    float interval;
} jg_fauna_voice_t;

typedef struct jg_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Langzeit-Morph- & Drift-Phasen */
    float eco_ph_slow;
    float eco_ph_mid;
    float wind_ph_l;
    float wind_ph_r;
    float drop_timer;

    /* Pink/Brown-Rauschfilter (Canopy & Wind) */
    float pink_b0, pink_b1, pink_b2, pink_b3;
    float wind_lp_l, wind_lp_r;
    float wind_hp_l, wind_hp_r;
    float canopy_bp_l, canopy_bp_r;

    /* Holz- & Stammresonatoren */
    jg_resonator_t wood_l[JG_WOOD_MODES];
    jg_resonator_t wood_r[JG_WOOD_MODES];

    /* Weiche Fauna-Stimmen (Vögel & Insekten ohne harte Gates) */
    jg_fauna_voice_t fauna[JG_FAUNA_VOICES];

    /* Feuchte / Tropfen-Resonatoren */
    jg_resonator_t drop_res[JG_DROP_MODES];
    float drop_env[JG_DROP_MODES];
    float drop_freq[JG_DROP_MODES];

    /* Mehrraum-3D-Ringpuffer */
    float* room_l;
    float* room_r;
    uint32_t room_len;
    uint32_t room_idx;

    /* Hall-Dämpfung & DC-Blocker */
    float hall_lp_l;
    float hall_lp_r;
    float out_lp_l;
    float out_lp_r;
    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} jg_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "base_hz",      "Base Hz",      "Hz",  "Core",   45.0f,  420.0f,  110.0f, 0.5f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "morph",        "Morph",        "",    "Eco",     0.0f,    1.0f,    0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "evolution",    "Evolution",    "",    "Eco",     0.0f,    1.0f,    0.25f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "canopy_wind",  "Canopy Wind",  "",    "Nature",  0.0f,    1.0f,    0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "wood_res",     "Wood Res",     "",    "Nature",  0.0f,    1.0f,    0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "fauna_amt",    "Fauna Amt",    "",    "Nature",  0.0f,    1.0f,    0.34f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "humidity",     "Humidity",     "",    "Nature",  0.0f,    1.0f,    0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "frost_lp",     "Frost LP",     "Hz",  "Filter",320.0f, 9000.0f, 3600.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  8u, "echo_fb",      "Echo FB",      "",    "Space",   0.0f,    0.85f,   0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "room_depth",   "Room Depth",   "",    "Space",   0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "azimuth_3d",   "Azimuth 3D",   "",    "3D",     -1.0f,    1.0f,    0.0f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "elevation_3d", "Elevation 3D", "",    "3D",     -1.0f,    1.0f,    0.15f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "stereo_w",     "Stereo W",     "",    "Space",   0.0f,    1.0f,    0.88f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 13u, "level",        "Level",        "",    "Output",  0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap01f(float x) {
    if (!isfinite(x)) return 0.0f;
    float r = fmodf(x, 1.0f);
    return (r < 0.0f) ? (r + 1.0f) : r;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float c = (lim > 0.05f) ? lim : 0.05f;
    return tanhf(x / c) * c;
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(jg_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(jg_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float rng_range(jg_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static inline float tap_read_interp(const float* buf, uint32_t len, uint32_t write_idx, float delay_samples) {
    if (!buf || len < 8u) return 0.0f;
    float max_d = (float)(len - 4u);
    float d = clampf(delay_samples, 1.0f, max_d);
    uint32_t d0 = (uint32_t)d;
    float frac = d - (float)d0;
    uint32_t i0 = (write_idx + len - d0) % len;
    uint32_t i1 = (i0 + len - 1u) % len;
    return buf[i0] + (buf[i1] - buf[i0]) * frac;
}

static inline float resonator_step(jg_resonator_t* r, float in, float freq, float decay, float inv_sr) {
    float f = clampf(freq, 24.0f, 6500.0f);
    float w = JG_TWO_PI * f * inv_sr;
    float radius = clampf(decay, 0.92f, 0.9992f);
    float a1 = -2.0f * radius * cosf(w);
    float a2 = radius * radius;
    float y = in * (1.0f - radius) - a1 * r->y1 - a2 * r->y2;
    if (!isfinite(y)) { r->y1 = r->y2 = 0.0f; return 0.0f; }
    r->y2 = r->y1;
    r->y1 = y;
    return y;
}

static synaps_dsp_status_t jg_realloc_room(jg_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)JG_MAX_ROOM_SEC) + 256u;
    if (len < 65536u) len = 65536u;
    float* rl = (float*)calloc((size_t)len, sizeof(float));
    float* rr = (float*)calloc((size_t)len, sizeof(float));
    if (!rl || !rr) {
        free(rl);
        free(rr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(inst->room_l);
    free(inst->room_r);
    inst->room_l = rl;
    inst->room_r = rr;
    inst->room_len = len;
    inst->room_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void jg_reset_state(jg_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : JG_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->eco_ph_slow = rng01(inst);
    inst->eco_ph_mid  = rng01(inst);
    inst->wind_ph_l   = rng01(inst);
    inst->wind_ph_r   = rng01(inst);
    inst->drop_timer  = rng_range(inst, 0.2f, 1.4f);

    inst->pink_b0 = inst->pink_b1 = inst->pink_b2 = inst->pink_b3 = 0.0f;
    inst->wind_lp_l = inst->wind_lp_r = 0.0f;
    inst->wind_hp_l = inst->wind_hp_r = 0.0f;
    inst->canopy_bp_l = inst->canopy_bp_r = 0.0f;

    memset(inst->wood_l, 0, sizeof(inst->wood_l));
    memset(inst->wood_r, 0, sizeof(inst->wood_r));
    memset(inst->drop_res, 0, sizeof(inst->drop_res));
    memset(inst->drop_env, 0, sizeof(inst->drop_env));

    static const float drop_freqs[JG_DROP_MODES] = { 980.0f, 1640.0f, 2480.0f };
    for (uint32_t d = 0u; d < JG_DROP_MODES; ++d) {
        inst->drop_freq[d] = drop_freqs[d];
    }

    for (uint32_t v = 0u; v < JG_FAUNA_VOICES; ++v) {
        jg_fauna_voice_t* fv = &inst->fauna[v];
        fv->ph_car = rng01(inst);
        fv->ph_mod = rng01(inst);
        fv->ph_env = rng01(inst);
        fv->env_smooth = 0.0f;
        fv->hz_base = 850.0f + (float)v * 420.0f;
        fv->pan_pos = rng_signed(inst) * 0.7f;
        fv->pan_target = fv->pan_pos;
        fv->interval = rng_range(inst, 4.0f, 14.0f);
        fv->timer = rng_range(inst, 0.0f, fv->interval);
    }

    inst->hall_lp_l = inst->hall_lp_r = 0.0f;
    inst->out_lp_l  = inst->out_lp_r  = 0.0f;
    inst->dc_x_l = inst->dc_x_r = inst->dc_y_l = inst->dc_y_r = 0.0f;
    inst->room_idx = 0u;

    if (inst->room_l && inst->room_len > 0u) {
        memset(inst->room_l, 0, (size_t)inst->room_len * sizeof(float));
    }
    if (inst->room_r && inst->room_len > 0u) {
        memset(inst->room_r, 0, (size_t)inst->room_len * sizeof(float));
    }
}

static synaps_dsp_status_t jg_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)calloc(1, sizeof(jg_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (jg_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    jg_reset_state(inst, JG_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void jg_destroy(synaps_dsp_instance_t* instance) {
    jg_inst_t* inst = (jg_inst_t*)instance;
    if (!inst) return;
    free(inst->room_l);
    free(inst->room_r);
    free(inst);
}

static synaps_dsp_status_t jg_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    jg_reset_state((jg_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jg_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)instance;
    if (jg_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    jg_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void jg_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const jg_inst_t* inst = (const jg_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t jg_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t jg_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t jg_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    jg_inst_t* inst = (jg_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float jg_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const jg_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t jg_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    jg_inst_t* inst = (jg_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];

    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_coeff = clampf(JG_TWO_PI * 3.5f * inv_sr, 0.0001f, 0.03f);
    float dc_r = expf(-JG_TWO_PI * 24.0f * inv_sr);
    uint32_t room_len = inst->room_len;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz   = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, cv0 * 0.25f), 45.0f, 420.0f);
        float morph     = clampf(inst->smooth[PARAM_MORPH] + cv1 * 0.20f, 0.0f, 1.0f);
        float evo       = clampf(inst->smooth[PARAM_EVOLUTION] + cv1 * 0.15f, 0.0f, 1.0f);
        float wind_amt  = clampf(inst->smooth[PARAM_CANOPY_WIND] + cv2 * 0.20f, 0.0f, 1.0f);
        float wood_amt  = clampf(inst->smooth[PARAM_WOOD_RES] + cv2 * 0.15f, 0.0f, 1.0f);
        float fauna_amt = clampf(inst->smooth[PARAM_FAUNA_AMT] + cv2 * 0.15f, 0.0f, 1.0f);
        float hum_amt   = clampf(inst->smooth[PARAM_HUMIDITY] + cv3 * 0.15f, 0.0f, 1.0f);
        float frost_lp  = clampf(inst->smooth[PARAM_FROST_LP] * (1.0f + cv3 * 0.25f), 320.0f, 9000.0f);
        float echo_fb   = clampf(inst->smooth[PARAM_ECHO_FB] + cv3 * 0.12f, 0.0f, 0.84f);
        float depth     = clampf(inst->smooth[PARAM_ROOM_DEPTH], 0.0f, 1.0f);
        float az_3d     = clampf(inst->smooth[PARAM_AZIMUTH_3D], -1.0f, 1.0f);
        float el_3d     = clampf(inst->smooth[PARAM_ELEVATION_3D], -1.0f, 1.0f);
        float stereo_w  = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        /* Extrem langsame Ökosystem-Morph-LFOs (Minuten-/Sekunden-Skala) */
        inst->eco_ph_slow = wrap01f(inst->eco_ph_slow + (0.004f + 0.024f * evo) * inv_sr);
        inst->eco_ph_mid  = wrap01f(inst->eco_ph_mid  + (0.013f + 0.065f * evo) * inv_sr);
        float m_slow = 0.5f + 0.5f * sinf(inst->eco_ph_slow * JG_TWO_PI);
        float m_mid  = 0.5f + 0.5f * sinf(inst->eco_ph_mid  * JG_TWO_PI);
        float morph_eff = clampf(morph * 0.65f + m_slow * 0.25f + m_mid * 0.10f, 0.0f, 1.0f);

        /* 1) Blätterdach & Wind (Pink-Noise-Kaskade + M/S-Drift) */
        float w = rng_signed(inst);
        inst->pink_b0 = 0.99765f * inst->pink_b0 + w * 0.0990460f;
        inst->pink_b1 = 0.96300f * inst->pink_b1 + w * 0.2965164f;
        inst->pink_b2 = 0.57000f * inst->pink_b2 + w * 1.0526913f;
        inst->pink_b3 = 0.22000f * inst->pink_b3 + w * 0.1848000f;
        float pink = (inst->pink_b0 + inst->pink_b1 + inst->pink_b2 + inst->pink_b3) * 0.14f;

        inst->wind_ph_l = wrap01f(inst->wind_ph_l + (0.05f + 0.22f * evo + 0.15f * morph_eff) * inv_sr);
        inst->wind_ph_r = wrap01f(inst->wind_ph_r + (0.043f + 0.19f * evo + 0.12f * (1.0f - morph_eff)) * inv_sr);
        float gust_l = 0.5f + 0.5f * sinf(inst->wind_ph_l * JG_TWO_PI);
        float gust_r = 0.5f + 0.5f * sinf(inst->wind_ph_r * JG_TWO_PI);

        float lp_w = clampf(JG_TWO_PI * (260.0f + 1100.0f * gust_l + 600.0f * morph_eff) * inv_sr, 0.002f, 0.25f);
        float hp_w = clampf(JG_TWO_PI * (55.0f + 90.0f * el_3d) * inv_sr, 0.0005f, 0.05f);
        inst->wind_lp_l += lp_w * (pink - inst->wind_lp_l);
        inst->wind_lp_r += lp_w * (pink * (0.75f + 0.25f * gust_r) - inst->wind_lp_r);
        inst->wind_hp_l += hp_w * (inst->wind_lp_l - inst->wind_hp_l);
        inst->wind_hp_r += hp_w * (inst->wind_lp_r - inst->wind_hp_r);

        float wind_l = (inst->wind_lp_l - inst->wind_hp_l) * (0.35f + 0.85f * gust_l) * wind_amt;
        float wind_r = (inst->wind_lp_r - inst->wind_hp_r) * (0.35f + 0.85f * gust_r) * wind_amt;

        /* 2) Holz- & Baumresonanzen (Modal-Bank, weich gespeist) */
        float wood_exc = (pink * 0.45f + (wind_l + wind_r) * 0.25f) * wood_amt * 0.35f;
        float wood_l_sum = 0.0f, wood_r_sum = 0.0f;
        static const float wood_ratios[JG_WOOD_MODES] = { 1.0f, 1.49f, 2.17f, 3.04f };
        for (uint32_t m = 0u; m < JG_WOOD_MODES; ++m) {
            float fm = base_hz * wood_ratios[m] * (0.97f + 0.06f * sinf(inst->eco_ph_slow * JG_TWO_PI * (float)(m + 1u)));
            float dec = 0.9965f + 0.0022f * morph_eff;
            float yl = resonator_step(&inst->wood_l[m], wood_exc, fm, dec, inv_sr);
            float yr = resonator_step(&inst->wood_r[m], wood_exc * 0.92f, fm * 1.008f, dec, inv_sr);
            float w_gain = 0.32f / (float)(m + 1u);
            wood_l_sum += yl * w_gain;
            wood_r_sum += yr * w_gain;
        }

        /* 3) Fauna: Vögel & Insekten (sanfte Crossfades, kein Phase-Reset) */
        float fauna_l = 0.0f, fauna_r = 0.0f;
        for (uint32_t v = 0u; v < JG_FAUNA_VOICES; ++v) {
            jg_fauna_voice_t* fv = &inst->fauna[v];
            fv->timer += inv_sr;
            if (fv->timer >= fv->interval) {
                fv->timer = 0.0f;
                fv->interval = rng_range(inst, 5.5f, 18.0f) * (1.25f - 0.55f * evo);
                fv->hz_base = clampf(base_hz * (5.5f + (float)v * 2.4f) * rng_range(inst, 0.80f, 1.35f), 420.0f, 4400.0f);
                fv->pan_target = rng_signed(inst) * 0.85f;
            }
            fv->pan_pos += (fv->pan_target - fv->pan_pos) * (0.25f * inv_sr);
            fv->ph_env = wrap01f(fv->ph_env + (0.045f + 0.09f * evo) * inv_sr);
            float env_target = powf(0.5f - 0.5f * cosf(fv->ph_env * JG_TWO_PI), 2.4f);
            float env_rate = (env_target > fv->env_smooth) ? (1.2f * inv_sr) : (0.55f * inv_sr);
            fv->env_smooth += (env_target - fv->env_smooth) * clampf(env_rate, 0.00001f, 0.05f);

            float glide = 1.0f + 0.14f * sinf(fv->ph_env * JG_TWO_PI * 2.0f + (float)v);
            float mod_hz = 6.0f + (float)v * 3.5f + 12.0f * morph_eff;
            fv->ph_mod = wrap01f(fv->ph_mod + mod_hz * inv_sr);
            float fm = sinf(fv->ph_mod * JG_TWO_PI) * (0.08f + 0.16f * morph_eff);
            fv->ph_car = wrap01f(fv->ph_car + fv->hz_base * glide * (1.0f + fm) * inv_sr);

            float s = sinf(fv->ph_car * JG_TWO_PI) * fv->env_smooth * fauna_amt * 0.14f;
            float p_eff = clampf(fv->pan_pos + az_3d * 0.35f, -0.95f, 0.95f);
            float gl = cosf((p_eff * 0.5f + 0.5f) * (float)M_PI * 0.5f);
            float gr = sinf((p_eff * 0.5f + 0.5f) * (float)M_PI * 0.5f);
            fauna_l += s * gl;
            fauna_r += s * gr;
        }

        /* 4) Feuchte / Tropfen-Resonanzen (weich angeregt) */
        inst->drop_timer -= inv_sr * (0.35f + 1.8f * hum_amt);
        if (inst->drop_timer <= 0.0f) {
            inst->drop_timer = rng_range(inst, 0.35f, 2.2f);
            uint32_t d = (uint32_t)(rng01(inst) * (float)JG_DROP_MODES) % JG_DROP_MODES;
            inst->drop_freq[d] = rng_range(inst, 750.0f, 3200.0f);
            inst->drop_env[d] = fmaxf(inst->drop_env[d], 0.18f * hum_amt);
        }
        float drop_l = 0.0f, drop_r = 0.0f;
        for (uint32_t d = 0u; d < JG_DROP_MODES; ++d) {
            inst->drop_env[d] *= expf(-inv_sr / 0.12f);
            float exc = pink * inst->drop_env[d] * 0.22f;
            float yd = resonator_step(&inst->drop_res[d], exc, inst->drop_freq[d], 0.9955f, inv_sr);
            float pan_d = (d == 0u) ? -0.55f : ((d == 1u) ? 0.55f : 0.0f);
            drop_l += yd * (0.5f - 0.45f * pan_d) * hum_amt * 0.25f;
            drop_r += yd * (0.5f + 0.45f * pan_d) * hum_amt * 0.25f;
        }

        /* 5) 3D-Azimuth/Elevation-Vorverteilung */
        float dry_l = wind_l + wood_l_sum * 0.55f + fauna_l + drop_l;
        float dry_r = wind_r + wood_r_sum * 0.55f + fauna_r + drop_r;

        float az_gain_l = 0.70710678f * (1.0f - 0.45f * az_3d);
        float az_gain_r = 0.70710678f * (1.0f + 0.45f * az_3d);
        float pre_l = dry_l * az_gain_l;
        float pre_r = dry_r * az_gain_r;

        /* 6) Mehrraum-3D-Hallnetz (Early / Mid / Late mit Interpolation) */
        float d_early = (float)sr * (0.045f + 0.12f * depth + 0.03f * fabsf(el_3d));
        float d_mid_l = (float)sr * (0.38f + 0.55f * depth);
        float d_mid_r = (float)sr * (0.52f + 0.68f * depth);
        float d_late_l = (float)sr * (1.15f + 1.35f * depth);
        float d_late_r = (float)sr * (1.42f + 1.55f * depth);

        float e_l = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_early);
        float e_r = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_early * 1.17f);
        float m_l = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_mid_l);
        float m_r = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_mid_r);
        float l_l = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_late_l);
        float l_r = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_late_r);

        float hall_raw_l = e_l * 0.30f + m_l * 0.40f + l_l * 0.30f;
        float hall_raw_r = e_r * 0.30f + m_r * 0.40f + l_r * 0.30f;

        float h_lp_a = clampf(JG_TWO_PI * (900.0f + 2200.0f * morph_eff) * inv_sr, 0.005f, 0.35f);
        inst->hall_lp_l += h_lp_a * (hall_raw_l - inst->hall_lp_l);
        inst->hall_lp_r += h_lp_a * (hall_raw_r - inst->hall_lp_r);

        float room_in_l = soft_clip(pre_l * 0.65f + inst->hall_lp_r * echo_fb * 0.62f + inst->hall_lp_l * echo_fb * 0.25f, 0.85f);
        float room_in_r = soft_clip(pre_r * 0.65f + inst->hall_lp_l * echo_fb * 0.62f + inst->hall_lp_r * echo_fb * 0.25f, 0.85f);
        inst->room_l[inst->room_idx] = room_in_l;
        inst->room_r[inst->room_idx] = room_in_r;
        inst->room_idx = (inst->room_idx + 1u) % room_len;

        float wet = clampf(0.28f + 0.52f * depth, 0.20f, 0.82f);
        float mix_l = pre_l * (1.0f - 0.25f * wet) + inst->hall_lp_l * wet;
        float mix_r = pre_r * (1.0f - 0.25f * wet) + inst->hall_lp_r * wet;

        /* 7) M/S-Stereo-Breite & Frost-LP */
        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.35f + 1.25f * stereo_w);
        float st_l = mid + side;
        float st_r = mid - side;

        float out_lp_a = clampf(JG_TWO_PI * frost_lp * inv_sr, 0.01f, 0.88f);
        inst->out_lp_l += out_lp_a * (st_l - inst->out_lp_l);
        inst->out_lp_r += out_lp_a * (st_r - inst->out_lp_r);

        /* DC-Blocker & Soft-Ceiling */
        float xl = inst->out_lp_l * (0.55f + 0.85f * level);
        float xr = inst->out_lp_r * (0.55f + 0.85f * level);
        float yl = xl - inst->dc_x_l + dc_r * inst->dc_y_l;
        float yr = xr - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_l = xl; inst->dc_y_l = yl;
        inst->dc_x_r = xr; inst->dc_y_r = yr;

        out_l[i] = soft_clip(yl, 0.90f);
        out_r[i] = soft_clip(yr, 0.90f);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_jg_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    jg_create,
    jg_destroy,
    jg_reset,
    jg_set_sample_rate,
    jg_get_io_spec,
    jg_get_param_count,
    jg_get_param_info,
    jg_set_param,
    jg_get_param,
    jg_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_jg_api;
}
