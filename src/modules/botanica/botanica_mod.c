#include "synaps_dsp.h"
#include "synaps_adda.h"

static const synaps_dsp_param_info_t g_params[] __attribute__((unused)) = {
    { 0u, "pitch_hz", "Pitch Hz", "Hz", "Osc", 32.0f, 4000.0f, 220.0f, 1.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 1u, "cutoff_hz", "Cutoff Hz", "Hz", "Filter", 80.0f, 12000.0f, 1800.0f, 10.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 2u, "reso", "Resonance", "", "Filter", 0.0f, 0.9f, 0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "mod", "Mod Depth", "", "Mod", 0.0f, 1.0f, 0.4f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "decay_ms", "Decay ms", "ms", "Env", 15.0f, 2500.0f, 320.0f, 5.0f, SYNAPS_DSP_CURVE_LOG, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level", "Level", "", "Output", 0.0f, 1.0f, 0.8f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};


#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BOT_TWO_PI        6.28318530717958647692f
#define BOT_HALF_PI       1.57079632679489661923f
#define BOT_NUM_NODES     6u
#define BOT_NUM_GRAINS    8u
#define BOT_MAX_DELAY_SEC 3.20f

typedef enum bot_param_idx {
    PARAM_BASE_HZ      = 0,
    PARAM_SCALE_MODE   = 1,
    PARAM_MICRO_BIO    = 2,
    PARAM_SAP_FLOW     = 3,
    PARAM_GROWTH       = 4,
    PARAM_CAVITY_RES   = 5,
    PARAM_WOOD_MODAL   = 6,
    PARAM_LEAF_CANOPY  = 7,
    PARAM_PULSE_RATE   = 8,
    PARAM_BIO_COUPLING = 9,
    PARAM_WARMTH       = 10,
    PARAM_SPACE_3D     = 11,
    PARAM_STEREO_W     = 12,
    PARAM_LEVEL        = 13,
    PARAM_COUNT        = 14
} bot_param_idx_t;

typedef struct bot_modal_res {
    float y1;
    float y2;
} bot_modal_res_t;

typedef struct bot_plant_node {
    uint32_t idx;
    float target_hz;
    float cur_hz;
    float sap_env;
    float sap_target;
    float modal_exc;
    float depth_3d;      /* 0.0 = nah, 1.0 = fern */
    float azimuth;       /* -1.0 = links, +1.0 = rechts */
    float elevation;     /* 0.0 = Boden/Wurzel, 1.0 = Krone */
    float drift_ph_a;
    float drift_ph_b;
    float pan_l;
    float pan_r;
    float sap_lp1;
    float sap_lp2;
    bot_modal_res_t mode1;
    bot_modal_res_t mode2;
    float last_out;
} bot_plant_node_t;

typedef struct bot_micro_grain {
    int active;
    float age_sec;
    float dur_sec;
    float freq_hz;
    float amp;
    float pan;
    float phase;
} bot_micro_grain_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t rng_state;
    uint64_t seed;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    bot_plant_node_t nodes[BOT_NUM_NODES];
    bot_micro_grain_t grains[BOT_NUM_GRAINS];

    double macro_accum_sec;
    double micro_accum_sec;
    uint32_t event_counter;

    /* Organische Umwelt-LFOs (Windböen, Saftdruck, 3D-Bewegung) */
    float wind_slow_ph;
    float wind_gust_ph;
    float sap_wave_ph;

    /* Pink/Brown-Rausch- & Blätterdach-Zustände */
    float pink_b0;
    float pink_b1;
    float pink_b2;
    float canopy_lp_l;
    float canopy_lp_r;
    float canopy_hp_l;
    float canopy_hp_r;

    /* Hohlraum-Resonator (Helmholtz-Charakter) */
    float cav_y1_l;
    float cav_y2_l;
    float cav_y1_r;
    float cav_y2_r;

    /* 3D-Raum- & Stereo-Diffusions-Delays */
    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float early_lp_l;
    float early_lp_r;
    float late_lp_l;
    float late_lp_r;

    /* Ausgangs-Rundheit & DC-Schutz */
    float air_lp_l;
    float air_lp_r;
    float sub_lp_l;
    float sub_lp_r;
    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_xl; float dc2_yl; float dc2_xr; float dc2_yr;
    synaps_adda_state_t adda_l;
    synaps_adda_state_t adda_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_bot_params[PARAM_COUNT] = {
    {  0u, "base_hz",      "Base Hz",      "Hz", "Pitch",    48.0f, 440.0f, 146.83f, 0.5f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "scale_mode",   "Scale Mode",   "",   "Pitch",     0.0f,  10.0f,   2.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  2u, "micro_bio",    "Micro Bio",    "",   "Micro",     0.0f,   1.0f,   0.52f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "sap_flow",     "Sap Flow",     "",   "Micro",     0.0f,   1.0f,   0.68f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "growth",       "Growth",       "",   "Macro",     0.0f,   1.0f,   0.56f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "cavity_res",   "Cavity Res",   "",   "Macro",     0.0f,   1.0f,   0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "wood_modal",   "Wood Modal",   "",   "Macro",     0.0f,   1.0f,   0.54f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "leaf_canopy",  "Leaf Canopy",  "",   "Canopy",    0.0f,   1.0f,   0.44f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "pulse_rate",   "Pulse Rate",   "",   "Motion",    0.0f,   1.0f,   0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "bio_coupling", "Bio Coupling", "",   "Motion",    0.0f,   1.0f,   0.48f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "warmth",       "Warmth",       "",   "Tone",      0.0f,   1.0f,   0.76f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "space_3d",     "Space 3D",     "",   "Space 3D",  0.0f,   1.0f,   0.76f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "stereo_w",     "Stereo Width", "",   "Space 3D",  0.0f,   1.0f,   0.90f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 13u, "level",        "Level",        "",   "Output",    0.0f,   1.0f,   0.78f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static inline float wrap_two_pi(float ph) {
    if (!isfinite(ph)) return 0.0f;
    float x = fmodf(ph, BOT_TWO_PI);
    if (x < 0.0f) x += BOT_TWO_PI;
    return x;
}

/* Sanfte organische Sättigung ohne harte Knickkanten */
static inline float organic_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.35f, 3.0f);
    return tanhf(x * d) / tanhf(d);
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng_unit(synaps_dsp_instance_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(synaps_dsp_instance_t* inst) {
    return rng_unit(inst) * 2.0f - 1.0f;
}

/* Organische Stimmungs-/Intervall-Verhältnisse (0 = freie/harmonische Natur, 1..10 = Skalen/Obertöne) */
static float pick_botanical_freq(synaps_dsp_instance_t* inst,
                                 float base_hz,
                                 int scale_mode,
                                 uint32_t idx,
                                 int upper_mode) {
    static const float scale_pent_min[5] = { 1.0f, 1.1892f, 1.3348f, 1.4983f, 1.7818f };
    static const float scale_lydian[7]   = { 1.0f, 1.1225f, 1.2599f, 1.4142f, 1.4983f, 1.6818f, 1.8877f };
    static const float scale_quartal[5]  = { 1.0f, 1.3348f, 1.7818f, 2.0f, 2.6697f };
    static const float harm_series[6]    = { 0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f };

    float mult = 1.0f;
    uint32_t step = (inst->event_counter + idx * 3u);

    switch (scale_mode) {
        case 1:
            mult = scale_pent_min[step % 5u];
            break;
        case 2:
            mult = scale_lydian[step % 7u];
            break;
        case 3:
            mult = scale_quartal[step % 5u];
            break;
        case 4:
            mult = harm_series[step % 6u];
            break;
        case 5: {
            float semi = (float)((step * 7u) % 12u);
            mult = powf(2.0f, semi / 12.0f);
            break;
        }
        case 6: {
            static const float dorian[7] = { 1.0f, 1.1225f, 1.1892f, 1.3348f, 1.4983f, 1.6818f, 1.7818f };
            mult = dorian[step % 7u];
            break;
        }
        case 7: {
            static const float hirajoshi[5] = { 1.0f, 1.1225f, 1.4983f, 1.5874f, 2.0f };
            mult = hirajoshi[step % 5u];
            break;
        }
        case 8: {
            static const float fifths[5] = { 0.5f, 0.75f, 1.0f, 1.5f, 2.25f };
            mult = fifths[step % 5u];
            break;
        }
        case 9: {
            static const float mixolydian[7] = { 1.0f, 1.1225f, 1.2599f, 1.3348f, 1.4983f, 1.6818f, 1.7818f };
            mult = mixolydian[step % 7u];
            break;
        }
        case 10: {
            static const float overtone_orch[6] = { 0.5f, 1.0f, 1.25f, 1.5f, 1.875f, 2.5f };
            mult = overtone_orch[step % 6u];
            break;
        }
        case 0:
        default: {
            float r = rng_unit(inst);
            mult = (r < 0.35f) ? 0.5f : ((r < 0.70f) ? 1.0f : 1.5f);
            break;
        }
    }

    if (upper_mode) {
        mult *= ((idx % 2u) == 0u) ? 2.0f : 3.0f;
    } else if (idx == 0u && scale_mode != 0) {
        mult *= 0.5f;
    }

    float detune = 1.0f + rng_signed(inst) * 0.008f;
    return clampf(base_hz * mult * detune, 36.0f, 2600.0f);
}

/* Gedämpfter 2-Pol-Modalresonator (stabile Resonanz ohne Klingeln) */
static inline float step_modal(bot_modal_res_t* m,
                               float x,
                               float freq_hz,
                               float decay_sec,
                               float inv_sr) {
    float f = clampf(freq_hz, 35.0f, 6500.0f);
    float w = BOT_TWO_PI * f * inv_sr;
    if (w > 1.35f) w = 1.35f;

    float tau = clampf(decay_sec, 0.025f, 1.60f);
    float r = expf(-1.0f / (tau * (1.0f / inv_sr)));
    r = clampf(r, 0.75f, 0.9985f);

    float a1 = -2.0f * r * cosf(w);
    float a2 = r * r;
    float gain = (1.0f - r) * 0.5f;

    float y = gain * x - a1 * m->y1 - a2 * m->y2;
    if (!isfinite(y)) {
        m->y1 = 0.0f;
        m->y2 = 0.0f;
        return 0.0f;
    }
    m->y2 = m->y1;
    m->y1 = y;
    return y;
}

static void excite_plant_node(synaps_dsp_instance_t* inst,
                              uint32_t idx,
                              float base_hz,
                              int scale_mode,
                              float sap_n,
                              float growth_n,
                              float wood_n,
                              float space_n) {
    bot_plant_node_t* n = &inst->nodes[idx % BOT_NUM_NODES];
    n->target_hz = pick_botanical_freq(inst, base_hz, scale_mode, idx, 0);
    n->sap_target = clampf((0.35f + 0.65f * rng_unit(inst)) * (0.35f + 0.75f * sap_n), 0.10f, 1.0f);
    n->modal_exc = clampf((0.25f + 0.75f * rng_unit(inst)) * (0.20f + 0.90f * wood_n) * (0.5f + 0.5f * growth_n), 0.0f, 1.0f);

    float slot = (BOT_NUM_NODES > 1u) ? ((float)idx / (float)(BOT_NUM_NODES - 1u)) : 0.5f;
    n->azimuth = clampf(lerpf(-0.92f, 0.92f, slot) + rng_signed(inst) * 0.14f, -1.0f, 1.0f);
    n->depth_3d = clampf(lerpf(0.15f, 0.88f, slot) * (0.4f + 0.7f * space_n) + rng_signed(inst) * 0.12f, 0.0f, 1.0f);
    n->elevation = clampf(0.2f + 0.7f * slot + rng_signed(inst) * 0.1f, 0.0f, 1.0f);
}

static void spawn_micro_grain(synaps_dsp_instance_t* inst,
                              float base_hz,
                              int scale_mode,
                              float micro_n,
                              float width_n) {
    uint32_t slot = 0u;
    for (uint32_t g = 0u; g < BOT_NUM_GRAINS; ++g) {
        if (!inst->grains[g].active) {
            slot = g;
            break;
        }
        if (inst->grains[g].age_sec > inst->grains[slot].age_sec) {
            slot = g;
        }
    }

    bot_micro_grain_t* gr = &inst->grains[slot];
    gr->active = 1;
    gr->age_sec = 0.0f;
    gr->dur_sec = lerpf(0.018f, 0.095f, rng_unit(inst)) * lerpf(1.25f, 0.72f, micro_n);
    gr->freq_hz = pick_botanical_freq(inst, base_hz * 2.0f, scale_mode, slot, 1);
    gr->amp = clampf((0.04f + 0.16f * rng_unit(inst)) * micro_n, 0.0f, 0.24f);
    gr->pan = clampf(rng_signed(inst) * lerpf(0.25f, 0.95f, width_n), -1.0f, 1.0f);
    gr->phase = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
}

static synaps_dsp_status_t bot_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    double sr = (inst && inst->sample_rate > 1.0) ? inst->sample_rate : 48000.0;
    synaps_adda_reset(&inst->adda_l, sr);
    synaps_adda_reset(&inst->adda_r, sr);
    inst->seed = (seed != 0ULL) ? seed : 424242ULL;
    inst->rng_state = inst->seed;
    inst->macro_accum_sec = 0.0;
    inst->micro_accum_sec = 0.0;
    inst->event_counter = 0u;

    inst->wind_slow_ph = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
    inst->wind_gust_ph = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
    inst->sap_wave_ph  = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);

    inst->pink_b0 = 0.0f;
    inst->pink_b1 = 0.0f;
    inst->pink_b2 = 0.0f;
    inst->canopy_lp_l = 0.0f;
    inst->canopy_lp_r = 0.0f;
    inst->canopy_hp_l = 0.0f;
    inst->canopy_hp_r = 0.0f;

    inst->cav_y1_l = 0.0f;
    inst->cav_y2_l = 0.0f;
    inst->cav_y1_r = 0.0f;
    inst->cav_y2_r = 0.0f;

    inst->dly_idx = 0u;
    inst->early_lp_l = 0.0f;
    inst->early_lp_r = 0.0f;
    inst->late_lp_l  = 0.0f;
    inst->late_lp_r  = 0.0f;

    inst->air_lp_l = 0.0f;
    inst->air_lp_r = 0.0f;
    inst->sub_lp_l = 0.0f;
    inst->sub_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->dc2_xl = 0.0f; inst->dc2_yl = 0.0f; inst->dc2_xr = 0.0f; inst->dc2_yr = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) {
        memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    }
    if (inst->dly_r && inst->dly_cap > 0u) {
        memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t g = 0u; g < BOT_NUM_GRAINS; ++g) {
        memset(&inst->grains[g], 0, sizeof(bot_micro_grain_t));
    }

    float base_hz   = inst->smooth[PARAM_BASE_HZ];
    int scale_mode  = (int)lroundf(clampf(inst->smooth[PARAM_SCALE_MODE], 0.0f, 10.0f));
    float sap_n     = inst->smooth[PARAM_SAP_FLOW];
    float growth_n  = inst->smooth[PARAM_GROWTH];
    float wood_n    = inst->smooth[PARAM_WOOD_MODAL];
    float space_n   = inst->smooth[PARAM_SPACE_3D];

    for (uint32_t i = 0u; i < BOT_NUM_NODES; ++i) {
        bot_plant_node_t* n = &inst->nodes[i];
        memset(n, 0, sizeof(*n));
        n->idx = i;
        n->drift_ph_a = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->drift_ph_b = wrap_two_pi(rng_unit(inst) * BOT_TWO_PI);
        n->pan_l = 0.70710678f;
        n->pan_r = 0.70710678f;
        excite_plant_node(inst, i, base_hz, scale_mode, sap_n, growth_n, wood_n, space_n);
        n->cur_hz = n->target_hz;
        n->sap_env = n->sap_target * ((i < 3u) ? 0.85f : 0.45f);
    }

    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bot_create(double sample_rate,
                                    uint32_t max_block_frames,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BOT_MAX_DELAY_SEC) + 64u;
    if (cap < 512u) cap = 512u;
    inst->dly_cap = cap;
    inst->dly_l = (float*)calloc((size_t)cap, sizeof(float));
    inst->dly_r = (float*)calloc((size_t)cap, sizeof(float));
    if (!inst->dly_l || !inst->dly_r) {
        free(inst->dly_l);
        free(inst->dly_r);
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_bot_params[i].default_val;
    }
    bot_reset_internal(inst, 424242ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bot_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bot_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bot_reset_internal(instance, seed);
}

static synaps_dsp_status_t bot_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BOT_MAX_DELAY_SEC) + 64u;
    if (cap < 512u) cap = 512u;
    float* nl = (float*)calloc((size_t)cap, sizeof(float));
    float* nr = (float*)calloc((size_t)cap, sizeof(float));
    if (!nl || !nr) {
        free(nl);
        free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(instance->dly_l);
    free(instance->dly_r);
    instance->dly_l = nl;
    instance->dly_r = nr;
    instance->dly_cap = cap;
    instance->sample_rate = sample_rate;
    instance->max_block_frames = max_block_frames;
    return bot_reset_internal(instance, instance->seed);
}

static void bot_get_io_spec(const synaps_dsp_instance_t* instance,
                           synaps_dsp_io_spec_t* out_spec) {
    (void)instance;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = instance ? instance->max_block_frames : 0u;
}

static uint32_t bot_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bot_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bot_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bot_set_param(synaps_dsp_instance_t* instance,
                                       uint32_t index,
                                       float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bot_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    return SYNAPS_DSP_OK;
}

static float bot_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static synaps_dsp_status_t bot_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                bot_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                bot_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                bot_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : instance->sample_rate;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    uint32_t cap = instance->dly_cap;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];

    float param_alpha = clampf(BOT_TWO_PI * 16.0f * inv_sr, 0.0004f, 0.12f);
    float dc_r = expf(-BOT_TWO_PI * 40.0f * inv_sr);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * param_alpha;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz     = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.5f), 42.0f, 640.0f);
        int   scale_mode  = (int)lroundf(clampf(instance->smooth[PARAM_SCALE_MODE], 0.0f, 10.0f));
        float micro_n     = clampf(instance->smooth[PARAM_MICRO_BIO]    + 0.30f * m2, 0.0f, 1.0f);
        float sap_n       = clampf(instance->smooth[PARAM_SAP_FLOW]     + 0.25f * m1, 0.0f, 1.0f);
        float growth_n    = clampf(instance->smooth[PARAM_GROWTH]       + 0.30f * m2, 0.0f, 1.0f);
        float cavity_n    = clampf(instance->smooth[PARAM_CAVITY_RES]   + 0.25f * m2, 0.0f, 1.0f);
        float wood_n      = clampf(instance->smooth[PARAM_WOOD_MODAL]   + 0.30f * m1, 0.0f, 1.0f);
        float canopy_n    = clampf(instance->smooth[PARAM_LEAF_CANOPY]  + 0.30f * m2, 0.0f, 1.0f);
        float rate_n      = clampf(instance->smooth[PARAM_PULSE_RATE]   + 0.30f * m1, 0.0f, 1.0f);
        float coupling_n  = clampf(instance->smooth[PARAM_BIO_COUPLING] + 0.25f * m2, 0.0f, 1.0f);
        float warmth_n    = clampf(instance->smooth[PARAM_WARMTH],       0.0f, 1.0f);
        float space_n     = clampf(instance->smooth[PARAM_SPACE_3D]     + 0.35f * m3, 0.0f, 1.0f);
        float width_n     = clampf(instance->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_n     = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        /* Langsame botanische Umwelt-Zyklen */
        instance->wind_slow_ph = wrap_two_pi(instance->wind_slow_ph + BOT_TWO_PI * (0.04f + 0.14f * rate_n) * inv_sr);
        instance->wind_gust_ph = wrap_two_pi(instance->wind_gust_ph + BOT_TWO_PI * (0.13f + 0.48f * rate_n) * inv_sr);
        instance->sap_wave_ph  = wrap_two_pi(instance->sap_wave_ph  + BOT_TWO_PI * (0.06f + 0.22f * sap_n) * inv_sr);

        float wind_env = clampf(
            0.45f + 0.35f * sinf(instance->wind_slow_ph) + 0.20f * sinf(instance->wind_gust_ph + 0.8f * sinf(instance->wind_slow_ph)),
            0.05f, 1.0f
        );
        float sap_wave = 0.5f + 0.5f * sinf(instance->sap_wave_ph);

        /* Makro-Ereignisse (weiche Anregung von Saft & Holz-Moden) */
        float macro_hz = 0.18f + 1.55f * rate_n;
        instance->macro_accum_sec += (double)inv_sr;
        double macro_period = 1.0 / (double)macro_hz;
        while (instance->macro_accum_sec >= macro_period) {
            instance->macro_accum_sec -= macro_period;
            instance->event_counter += 1u;
            uint32_t n_idx = (uint32_t)floorf(rng_unit(instance) * (float)BOT_NUM_NODES) % BOT_NUM_NODES;
            excite_plant_node(instance, n_idx, base_hz, scale_mode, sap_n, growth_n, wood_n, space_n);
        }

        /* Mikro-Bio-Grains (feine Xylem-/Zell-/Sporen-Impulse) */
        if (micro_n > 0.01f) {
            float micro_hz = 1.2f + 14.0f * micro_n * (0.4f + 0.8f * rate_n);
            instance->micro_accum_sec += (double)inv_sr;
            double micro_period = 1.0 / (double)micro_hz;
            while (instance->micro_accum_sec >= micro_period) {
                instance->micro_accum_sec -= micro_period;
                if (rng_unit(instance) < (0.25f + 0.65f * micro_n)) {
                    spawn_micro_grain(instance, base_hz, scale_mode, micro_n, width_n);
                }
            }
        }

        /* Rosa/organisches Grundrauschen für Strömung & Blätterdach */
        float white = rng_signed(instance);
        instance->pink_b0 = 0.99765f * instance->pink_b0 + white * 0.0990460f;
        instance->pink_b1 = 0.96300f * instance->pink_b1 + white * 0.2965164f;
        instance->pink_b2 = 0.57000f * instance->pink_b2 + white * 1.0526913f;
        float pink = (instance->pink_b0 + instance->pink_b1 + instance->pink_b2 + white * 0.1848f) * 0.22f;

        /* Kopplungssumme zwischen benachbarten Pflanzen-Knoten */
        float net_signal = 0.0f;
        for (uint32_t k = 0u; k < BOT_NUM_NODES; ++k) {
            net_signal += instance->nodes[k].last_out;
        }
        net_signal /= (float)BOT_NUM_NODES;

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t n_idx = 0u; n_idx < BOT_NUM_NODES; ++n_idx) {
            bot_plant_node_t* n = &instance->nodes[n_idx];

            n->drift_ph_a = wrap_two_pi(n->drift_ph_a + BOT_TWO_PI * (0.03f + 0.12f * growth_n + 0.015f * (float)n_idx) * inv_sr);
            n->drift_ph_b = wrap_two_pi(n->drift_ph_b + BOT_TWO_PI * (0.07f + 0.24f * sap_n   + 0.020f * (float)n_idx) * inv_sr);

            float glide_a = clampf(BOT_TWO_PI * (1.2f + 3.0f * rate_n) * inv_sr, 0.00015f, 0.02f);
            n->cur_hz += glide_a * (n->target_hz - n->cur_hz);

            float sap_rate = clampf(BOT_TWO_PI * (1.5f + 3.5f * sap_n) * inv_sr, 0.0002f, 0.025f);
            n->sap_env += sap_rate * (n->sap_target - n->sap_env);
            n->sap_target *= expf(-(0.18f + 0.35f * (1.0f - sap_n)) * inv_sr);
            n->modal_exc  *= expf(-(5.5f + 7.5f * (1.0f - growth_n * 0.4f)) * inv_sr);

            float drift_f = 1.0f
                + 0.012f * sinf(n->drift_ph_a)
                + 0.007f * sinf(n->drift_ph_b)
                + coupling_n * 0.025f * net_signal;
            float f0 = clampf(n->cur_hz * drift_f, 35.0f, 2400.0f);

            /* 1. Xylem-/Saft-Strömung (weicher gefilterter Strömungskörper) */
            float flow_exc = (pink * 0.72f + 0.28f * sinf(n->drift_ph_b))
                           * (0.35f + 0.65f * sap_wave)
                           * (0.25f + 0.75f * n->sap_env);
            float sap_cut = clampf(f0 * (1.35f + 1.80f * growth_n) * lerpf(1.45f, 0.65f, warmth_n), 90.0f, 2800.0f);
            float sap_a = clampf(BOT_TWO_PI * sap_cut * inv_sr, 0.001f, 0.45f);
            n->sap_lp1 += sap_a * (flow_exc - n->sap_lp1);
            n->sap_lp2 += sap_a * (n->sap_lp1 - n->sap_lp2);
            float sap_sig = n->sap_lp2 * (0.14f + 0.42f * sap_n) * (0.30f + 0.70f * n->sap_env);

            /* 2. Holz- & Stängel-Modalresonatoren (2 gedämpfte Moden, weich angeregt) */
            float modal_in = (pink * 0.45f + 0.55f * net_signal * coupling_n) * (0.18f + 0.82f * n->modal_exc)
                           + sap_sig * 0.25f;
            float m1_freq = clampf(f0 * (1.0f + 0.006f * sinf(n->drift_ph_a)), 40.0f, 3200.0f);
            float m2_freq = clampf(f0 * (1.498f + 0.12f * growth_n), 60.0f, 4800.0f);
            float decay_sec = lerpf(0.14f, 0.85f, growth_n * 0.65f + warmth_n * 0.35f);

            float m1_out = step_modal(&n->mode1, modal_in, m1_freq, decay_sec, inv_sr);
            float m2_out = step_modal(&n->mode2, modal_in * 0.75f, m2_freq, decay_sec * 0.72f, inv_sr);
            float wood_sig = (m1_out * 1.15f + m2_out * (0.35f + 0.55f * growth_n)) * (0.12f + 0.78f * wood_n);

            /* Räumliche 3D-Positionierung (Azimut + Entfernungs-Luftdämpfung) */
            float dist_atten = lerpf(1.0f, 0.36f, n->depth_3d * (0.35f + 0.65f * space_n));
            float node_sig = organic_sat((sap_sig + wood_sig) * dist_atten, lerpf(1.35f, 0.85f, warmth_n));
            n->last_out = node_sig;

            float pan_norm = clampf(0.5f + 0.5f * n->azimuth * lerpf(0.20f, 1.0f, width_n), 0.02f, 0.98f);
            float tl = cosf(pan_norm * BOT_HALF_PI);
            float tr = sinf(pan_norm * BOT_HALF_PI);
            n->pan_l += 0.0025f * (tl - n->pan_l);
            n->pan_r += 0.0025f * (tr - n->pan_r);

            dry_l += node_sig * n->pan_l;
            dry_r += node_sig * n->pan_r;
        }

        /* 3. Mikro-Grains (feine organische Bio-Emissionen mit Hann-Hüllkurve) */
        for (uint32_t g = 0u; g < BOT_NUM_GRAINS; ++g) {
            bot_micro_grain_t* gr = &instance->grains[g];
            if (!gr->active) continue;
            gr->age_sec += inv_sr;
            if (gr->age_sec >= gr->dur_sec) {
                gr->active = 0;
                continue;
            }
            float u = clampf(gr->age_sec / fmaxf(gr->dur_sec, 0.002f), 0.0f, 1.0f);
            float hann = 0.5f * (1.0f - cosf(BOT_TWO_PI * u));
            float env = hann * hann;
            gr->phase = wrap_two_pi(gr->phase + BOT_TWO_PI * gr->freq_hz * inv_sr);
            float g_sig = sinf(gr->phase) * gr->amp * env * lerpf(1.25f, 0.55f, warmth_n);

            float gp = clampf(0.5f + 0.5f * gr->pan, 0.02f, 0.98f);
            dry_l += g_sig * cosf(gp * BOT_HALF_PI);
            dry_r += g_sig * sinf(gp * BOT_HALF_PI);
        }

        /* 4. Blätterdach & Windböen (weiches Bandpass-Rauschen) */
        float canopy_cut_hi = clampf(lerpf(1200.0f, 4600.0f, canopy_n) * lerpf(1.30f, 0.62f, warmth_n), 350.0f, 6500.0f);
        float canopy_cut_lo = clampf(canopy_cut_hi * 0.35f, 140.0f, 2200.0f);
        float c_lp_a = clampf(BOT_TWO_PI * canopy_cut_hi * inv_sr, 0.002f, 0.55f);
        float c_hp_a = clampf(BOT_TWO_PI * canopy_cut_lo * inv_sr, 0.001f, 0.30f);

        float n_l = white * (0.85f + 0.15f * sinf(instance->wind_gust_ph));
        float n_r = rng_signed(instance) * (0.85f + 0.15f * cosf(instance->wind_gust_ph));

        instance->canopy_lp_l += c_lp_a * (n_l - instance->canopy_lp_l);
        instance->canopy_lp_r += c_lp_a * (n_r - instance->canopy_lp_r);
        instance->canopy_hp_l += c_hp_a * (instance->canopy_lp_l - instance->canopy_hp_l);
        instance->canopy_hp_r += c_hp_a * (instance->canopy_lp_r - instance->canopy_hp_r);

        float canopy_gain = (0.02f + 0.24f * canopy_n) * wind_env;
        float c_l = (instance->canopy_lp_l - instance->canopy_hp_l) * canopy_gain;
        float c_r = (instance->canopy_lp_r - instance->canopy_hp_r) * canopy_gain;

        float c_mid = 0.5f * (c_l + c_r);
        float c_sid = 0.5f * (c_l - c_r) * lerpf(0.25f, 1.25f, width_n);
        dry_l += c_mid + c_sid;
        dry_r += c_mid - c_sid;

        /* 5. Hohlraum-Resonator (Helmholtz-Tiefe für Stämme & Körper) */
        if (cavity_n > 0.01f) {
            float cav_hz = clampf(base_hz * 0.75f * (1.0f + 0.04f * sinf(instance->sap_wave_ph)), 36.0f, 520.0f);
            float cav_w = BOT_TWO_PI * cav_hz * inv_sr;
            if (cav_w > 1.2f) cav_w = 1.2f;
            float cav_r = clampf(0.86f + 0.11f * cavity_n, 0.80f, 0.985f);
            float ca1 = -2.0f * cav_r * cosf(cav_w);
            float ca2 = cav_r * cav_r;
            float cg = (1.0f - cav_r) * 0.45f * cavity_n;

            float ycl = cg * dry_l - ca1 * instance->cav_y1_l - ca2 * instance->cav_y2_l;
            float ycr = cg * dry_r - ca1 * instance->cav_y1_r - ca2 * instance->cav_y2_r;
            if (isfinite(ycl)) {
                instance->cav_y2_l = instance->cav_y1_l;
                instance->cav_y1_l = ycl;
                dry_l += ycl * 0.45f;
            } else {
                instance->cav_y1_l = 0.0f;
                instance->cav_y2_l = 0.0f;
            }
            if (isfinite(ycr)) {
                instance->cav_y2_r = instance->cav_y1_r;
                instance->cav_y1_r = ycr;
                dry_r += ycr * 0.45f;
            } else {
                instance->cav_y1_r = 0.0f;
                instance->cav_y2_r = 0.0f;
            }
        }

        /* 6. 3D-Raum- & Wald-/Gewächshaus-Echo-Netzwerk */
        uint32_t d_near_l = (uint32_t)clampf((float)sr * (0.09f + 0.28f * space_n + 0.02f * sinf(instance->wind_slow_ph)), 64.0f, (float)(cap - 16u));
        uint32_t d_near_r = (uint32_t)clampf((float)sr * (0.14f + 0.36f * space_n - 0.02f * cosf(instance->wind_slow_ph)), 64.0f, (float)(cap - 16u));
        uint32_t d_far_l  = (uint32_t)clampf((float)sr * (0.42f + 0.92f * space_n), 128.0f, (float)(cap - 16u));
        uint32_t d_far_r  = (uint32_t)clampf((float)sr * (0.58f + 1.18f * space_n), 128.0f, (float)(cap - 16u));

        float e_l = instance->dly_l[(instance->dly_idx + cap - d_near_l) % cap];
        float e_r = instance->dly_r[(instance->dly_idx + cap - d_near_r) % cap];
        float l_l = instance->dly_l[(instance->dly_idx + cap - d_far_l)  % cap];
        float l_r = instance->dly_r[(instance->dly_idx + cap - d_far_r)  % cap];

        float early_cut = clampf(lerpf(1400.0f, 3800.0f, warmth_n), 750.0f, 4800.0f);
        float late_cut  = clampf(lerpf(650.0f,  2100.0f, warmth_n), 400.0f, 3000.0f);
        float ea = clampf(BOT_TWO_PI * early_cut * inv_sr, 0.003f, 0.55f);
        float la = clampf(BOT_TWO_PI * late_cut  * inv_sr, 0.002f, 0.40f);

        instance->early_lp_l += ea * (e_l - instance->early_lp_l);
        instance->early_lp_r += ea * (e_r - instance->early_lp_r);
        instance->late_lp_l  += la * (l_l - instance->late_lp_l);
        instance->late_lp_r  += la * (l_r - instance->late_lp_r);

        float fb = clampf(0.16f + 0.34f * space_n, 0.04f, 0.54f);
        instance->dly_l[instance->dly_idx] = organic_sat(dry_l + instance->late_lp_r * fb, 1.0f);
        instance->dly_r[instance->dly_idx] = organic_sat(dry_r + instance->late_lp_l * fb, 1.0f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float room_l = instance->early_lp_l * 0.55f + instance->late_lp_l * 0.45f;
        float room_r = instance->early_lp_r * 0.55f + instance->late_lp_r * 0.45f;

        float wet = clampf(0.14f + 0.46f * space_n, 0.05f, 0.62f);
        float mix_l = dry_l * (1.0f - 0.14f * wet) + room_l * wet;
        float mix_r = dry_r * (1.0f - 0.14f * wet) + room_r * wet;

        /* Mid/Side-Breite mit weicher Phasen-Kontrolle */
        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * lerpf(0.20f, 1.25f, width_n);
        mix_l = mid + side;
        mix_r = mid - side;

        /* Organische Höhen-Glättung (Warmth) + DC-Filter + weicher Ausgangs-Limiter */
        float out_cut = clampf(lerpf(9500.0f, 2400.0f, warmth_n), 1800.0f, 11000.0f);
        float out_a = clampf(BOT_TWO_PI * out_cut * inv_sr, 0.02f, 0.90f);
        instance->air_lp_l += out_a * (mix_l - instance->air_lp_l);
        instance->air_lp_r += out_a * (mix_r - instance->air_lp_r);

        float dc_l = instance->air_lp_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = instance->air_lp_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = instance->air_lp_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = instance->air_lp_r;
        instance->dc_y_r = dc_r_val;

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.72f) * 0.90f);
        {
            float _ol = organic_sat(dc_l * gain * 0.72f, 1.05f) * 0.50f;
            float _or = organic_sat(dc_r_val * gain * 0.72f, 1.05f) * 0.50f;
            float _dc2r = dc_r * 0.992f;
            float _cl = _ol - instance->dc2_xl + _dc2r * instance->dc2_yl; instance->dc2_xl = _ol; instance->dc2_yl = _cl;
            float _cr = _or - instance->dc2_xr + _dc2r * instance->dc2_yr; instance->dc2_xr = _or; instance->dc2_yr = _cr;
            out_l[i] = _cl; out_r[i] = _cr;
        }
    }

        {
        synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)instance;
        synaps_adda_cfg_t cfg = { 1.0f, 20.0f, 0.0f, 1.0f };
        double sr = (ctx->sample_rate > 1.0) ? ctx->sample_rate : ((inst->sample_rate > 1.0) ? inst->sample_rate : 48000.0);
        if (inst->adda_l.sr <= 1.0) synaps_adda_reset(&inst->adda_l, sr);
        if (inst->adda_r.sr <= 1.0) synaps_adda_reset(&inst->adda_r, sr);
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            out_l[i] = synaps_adda_process_sample(&inst->adda_l, &cfg, out_l[i], 1.0f);
            out_r[i] = synaps_adda_process_sample(&inst->adda_r, &cfg, out_r[i], 1.0f);
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bot_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bot_create,
    bot_destroy,
    bot_reset,
    bot_set_sample_rate,
    bot_get_io_spec,
    bot_get_param_count,
    bot_get_param_info,
    bot_set_param,
    bot_get_param,
    bot_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bot_api;
}
