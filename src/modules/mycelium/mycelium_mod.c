#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MY_TWO_PI        6.28318530717958647692f
#define MY_HALF_PI       1.57079632679489661923f
#define MY_GRID_W        16u
#define MY_GRID_H        16u
#define MY_GRID_CELLS    (MY_GRID_W * MY_GRID_H)
#define MY_HYPHAE_CNT    10u
#define MY_PLUCK_VOICES  10u
#define MY_SPORE_VOICES  12u
#define MY_DEFAULT_SEED  1337ULL
#define MY_MAX_ECHO_SEC  1.80f

static const float g_scale_ratios[11] = {
    0.5f, 0.75f, 1.0f, 1.125f, 1.25f, 1.5f, 1.667f, 2.0f, 2.25f, 2.667f, 3.0f
};
static const int g_dx[4] = { 1, 0, -1, 0 };
static const int g_dy[4] = { 0, 1, 0, -1 };

typedef enum my_param_idx {
    PARAM_MOISTURE = 0,
    PARAM_TOXICITY,
    PARAM_SPACE_3D,
    PARAM_SPORE_RM,
    PARAM_FM_DEPTH,
    PARAM_SPORES,
    PARAM_ROOT,
    PARAM_STEREO_W,
    PARAM_ORBIT_3D,
    PARAM_WAVE_PULSE,
    PARAM_LEVEL,
    PARAM_COUNT
} my_param_idx_t;

typedef struct my_node_voice {
    int active;
    float carrier_ph;
    float mod_ph;
    float overtone_ph;
    float sub_ph;
    float orbit_ph;
    float orbit_spd;
    float azimuth;
    float target_azimuth;
    float elevation;
    float target_elevation;
    float base_freq;
    float overtone_ratio;
    float overtone_mix;
    float env;
    float env_decay;
    float fm_index;
    float brightness;
    float lp_state;
    float res_y1;
    float res_y2;
    float pan;
    float amp;
} my_node_voice_t;

typedef struct my_spore_germ {
    int active;
    float germ_pot;       /* 0..1 Keimpotenzial (Dormanz -> Keimung) */
    float phase;
    float harm_ph;
    float orbit_ph;
    float orbit_spd;
    float azimuth;
    float elevation;
    float freq;
    float env;
    float decay;
    float lp_state;
    float pan;
    float amp;
} my_spore_germ_t;

typedef struct my_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    uint8_t mycelium_grid[MY_GRID_CELLS];
    uint8_t nutrient_grid[MY_GRID_CELLS];
    float fhn_u[MY_GRID_CELLS];      /* Bioelektrisches Potenzial */
    float fhn_w[MY_GRID_CELLS];      /* Erholungsvariable */
    float fhn_u_next[MY_GRID_CELLS];

    int hypha_x[MY_HYPHAE_CNT];
    int hypha_y[MY_HYPHAE_CNT];
    int hypha_dir[MY_HYPHAE_CNT];
    uint32_t active_nodes;
    uint32_t anastomosis_count;

    my_node_voice_t plucks[MY_PLUCK_VOICES];
    my_spore_germ_t spores[MY_SPORE_VOICES];

    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float* ap1_l;
    float* ap1_r;
    float* ap2_l;
    float* ap2_r;
    uint32_t ap1_cap;
    uint32_t ap2_cap;
    uint32_t ap1_idx;
    uint32_t ap2_idx;

    float echo_lp_l;
    float echo_lp_r;
    float echo_hp_l;
    float echo_hp_r;

    float breath_slow;
    float breath_mid;
    float breath_fast;
    float wave_ph;
    float orbit_ph;
    float event_acc_sec;
    float next_event_sec;

    float turgor_ph;
    float osmosis_ph;
    float anastomosis_ph;
    float humus_ph;

    float cap_sub_a;
    float cap_sub_b;
    float cap_lp_l;
    float cap_lp_r;
    float micro_lp;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float dc2_xl; float dc2_yl; float dc2_xr; float dc2_yr;
} my_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "moisture",   "Moisture",     "",      "Network",  0.0f,   1.0f,  0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  1u, "toxicity",   "Toxicity",     "",      "Network",  0.0f,   1.0f,  0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "space_3d",   "Space 3D",     "",      "Space 3D", 0.0f,   1.0f,  0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "spore_rm",   "Spore Room",   "",      "Space 3D", 0.0f,   1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "fm_depth",   "FM Depth",     "",      "Timbre",   0.0f,   1.0f,  0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "spores",     "Spores",       "",      "Network",  0.0f,   1.0f,  0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "root",       "Root",         "st",    "Core",   -12.0f,  12.0f,  0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "stereo_w",   "Stereo Width", "",      "Space 3D", 0.0f,   1.0f,  0.88f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "orbit_3d",   "Orbit 3D",     "",      "Space 3D", 0.0f,   1.0f,  0.74f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "wave_pulse", "Wave Pulse",   "",      "Network",  0.0f,   1.0f,  0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",      "Level",        "",      "Output",   0.0f,   1.0f,  0.68f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MY_TWO_PI);
    if (x < 0.0f) x += MY_TWO_PI;
    return x;
}

static inline float organic_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.35f, 2.8f);
    return tanhf(x * d) / tanhf(d);
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(my_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(my_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float step_hypha_resonator(my_node_voice_t* v, float exc, float freq_hz, float inv_sr, float q_amt) {
    float f = clampf(freq_hz, 42.0f, 2400.0f);
    float w = MY_TWO_PI * f * inv_sr;
    if (w > 1.20f) w = 1.20f;
    float r = clampf(0.82f + 0.155f * q_amt, 0.72f, 0.992f);
    float a1 = -2.0f * r * cosf(w);
    float a2 = r * r;
    float g = (1.0f - r) * 0.38f * q_amt;
    float y = g * exc - a1 * v->res_y1 - a2 * v->res_y2;
    if (!isfinite(y)) {
        v->res_y1 = 0.0f;
        v->res_y2 = 0.0f;
        return 0.0f;
    }
    v->res_y2 = v->res_y1;
    v->res_y1 = y;
    return y;
}

static synaps_dsp_status_t my_realloc_buffers(my_inst_t* inst, double sr) {
    uint32_t elen = (uint32_t)(sr * (double)MY_MAX_ECHO_SEC) + 64u;
    if (elen < 16384u) elen = 16384u;
    uint32_t ap1 = (uint32_t)(sr * 0.023) + 16u;
    uint32_t ap2 = (uint32_t)(sr * 0.037) + 16u;
    if (ap1 < 128u) ap1 = 128u;
    if (ap2 < 128u) ap2 = 128u;

    float* el = (float*)calloc((size_t)elen, sizeof(float));
    float* er = (float*)calloc((size_t)elen, sizeof(float));
    float* a1l = (float*)calloc((size_t)ap1, sizeof(float));
    float* a1r = (float*)calloc((size_t)ap1, sizeof(float));
    float* a2l = (float*)calloc((size_t)ap2, sizeof(float));
    float* a2r = (float*)calloc((size_t)ap2, sizeof(float));

    if (!el || !er || !a1l || !a1r || !a2l || !a2r) {
        free(el); free(er); free(a1l); free(a1r); free(a2l); free(a2r);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->echo_l); free(inst->echo_r);
    free(inst->ap1_l);  free(inst->ap1_r);
    free(inst->ap2_l);  free(inst->ap2_r);

    inst->echo_l = el; inst->echo_r = er; inst->echo_len = elen; inst->echo_idx = 0u;
    inst->ap1_l = a1l; inst->ap1_r = a1r; inst->ap1_cap = ap1; inst->ap1_idx = 0u;
    inst->ap2_l = a2l; inst->ap2_r = a2r; inst->ap2_cap = ap2; inst->ap2_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void my_seed_network(my_inst_t* inst, float chaos_norm) {
    memset(inst->mycelium_grid, 0, sizeof(inst->mycelium_grid));
    memset(inst->nutrient_grid, 0, sizeof(inst->nutrient_grid));
    memset(inst->fhn_u, 0, sizeof(inst->fhn_u));
    memset(inst->fhn_w, 0, sizeof(inst->fhn_w));
    inst->active_nodes = 0u;
    inst->anastomosis_count = 0u;

    for (uint32_t i = 0u; i < MY_GRID_CELLS; ++i) {
        if (rng01(inst) < (0.30f + 0.14f * chaos_norm)) {
            inst->nutrient_grid[i] = (uint8_t)clampf(95.0f + rng01(inst) * 160.0f, 0.0f, 255.0f);
        }
    }

    for (uint32_t h = 0u; h < MY_HYPHAE_CNT; ++h) {
        int x = (int)(rng01(inst) * (float)MY_GRID_W) % (int)MY_GRID_W;
        int y = (int)(rng01(inst) * (float)MY_GRID_H) % (int)MY_GRID_H;
        int d = (int)(rng01(inst) * 4.0f) & 3;
        inst->hypha_x[h] = x;
        inst->hypha_y[h] = y;
        inst->hypha_dir[h] = d;
        uint32_t idx = (uint32_t)(y * (int)MY_GRID_W + x);
        if (inst->mycelium_grid[idx] == 0u) inst->active_nodes++;
        inst->mycelium_grid[idx] = 220u;
        inst->fhn_u[idx] = 0.65f + 0.45f * rng01(inst);
    }

    for (uint32_t s = 0u; s < MY_SPORE_VOICES; ++s) {
        inst->spores[s].germ_pot = rng01(inst) * 0.45f;
    }
}

static void my_reset_state(my_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : MY_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    memset(inst->plucks, 0, sizeof(inst->plucks));
    memset(inst->spores, 0, sizeof(inst->spores));
    for (uint32_t i = 0u; i < MY_PLUCK_VOICES; ++i) {
        inst->plucks[i].orbit_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
        inst->plucks[i].orbit_spd = 0.05f + rng01(inst) * 0.20f;
        inst->plucks[i].elevation = (((int)i % 3) - 1) * 0.35f;
        inst->plucks[i].target_elevation = inst->plucks[i].elevation;
        inst->plucks[i].pan = 0.5f;
    }
    for (uint32_t i = 0u; i < MY_SPORE_VOICES; ++i) {
        inst->spores[i].orbit_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
        inst->spores[i].orbit_spd = 0.08f + rng01(inst) * 0.24f;
        inst->spores[i].elevation = ((i % 2u) == 0u) ? 0.45f : -0.40f;
        inst->spores[i].pan = 0.5f;
    }

    inst->breath_slow    = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->breath_mid     = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->breath_fast    = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->wave_ph        = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->orbit_ph       = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->turgor_ph      = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->osmosis_ph     = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->anastomosis_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->humus_ph       = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->cap_sub_a      = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    inst->cap_sub_b      = wrap_two_pi(rng01(inst) * MY_TWO_PI);

    inst->event_acc_sec = 0.0f;
    inst->next_event_sec = 0.42f;
    inst->echo_lp_l = 0.0f; inst->echo_lp_r = 0.0f;
    inst->echo_hp_l = 0.0f; inst->echo_hp_r = 0.0f;
    inst->cap_lp_l = 0.0f;  inst->cap_lp_r = 0.0f;
    inst->micro_lp = 0.0f;
    inst->dc_x_l = 0.0f; inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f; inst->dc_y_r = 0.0f;
    inst->dc2_xl = 0.0f; inst->dc2_yl = 0.0f; inst->dc2_xr = 0.0f; inst->dc2_yr = 0.0f;

    if (inst->echo_l && inst->echo_len > 0u) memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
    if (inst->echo_r && inst->echo_len > 0u) memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    if (inst->ap1_l && inst->ap1_cap > 0u)   memset(inst->ap1_l, 0, (size_t)inst->ap1_cap * sizeof(float));
    if (inst->ap1_r && inst->ap1_cap > 0u)   memset(inst->ap1_r, 0, (size_t)inst->ap1_cap * sizeof(float));
    if (inst->ap2_l && inst->ap2_cap > 0u)   memset(inst->ap2_l, 0, (size_t)inst->ap2_cap * sizeof(float));
    if (inst->ap2_r && inst->ap2_cap > 0u)   memset(inst->ap2_r, 0, (size_t)inst->ap2_cap * sizeof(float));

    my_seed_network(inst, inst->params[PARAM_TOXICITY]);
}

static synaps_dsp_status_t my_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    my_inst_t* inst = (my_inst_t*)calloc(1, sizeof(my_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (my_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    my_reset_state(inst, MY_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void my_destroy(synaps_dsp_instance_t* instance) {
    my_inst_t* inst = (my_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l); free(inst->echo_r);
    free(inst->ap1_l);  free(inst->ap1_r);
    free(inst->ap2_l);  free(inst->ap2_r);
    free(inst);
}

static synaps_dsp_status_t my_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    my_reset_state((my_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t my_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    my_inst_t* inst = (my_inst_t*)instance;
    if (my_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    my_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void my_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const my_inst_t* inst = (const my_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t my_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t my_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t my_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    my_inst_t* inst = (my_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float my_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const my_inst_t*)instance)->params[index];
}

static void my_step_fhn_field(my_inst_t* inst, float moisture, float toxicity, float wave_norm) {
    /* FitzHugh-Nagumo Signalausbreitung + Nährstoff-Diffusion auf dem 16x16 Myzel-Gitter */
    float dt = 0.09f + 0.06f * wave_norm;
    float coupling = 0.14f + 0.16f * moisture;
    float tau_w = 18.0f - 6.0f * toxicity;
    if (tau_w < 7.0f) tau_w = 7.0f;

    for (uint32_t y = 0u; y < MY_GRID_H; ++y) {
        for (uint32_t x = 0u; x < MY_GRID_W; ++x) {
            uint32_t idx = y * MY_GRID_W + x;
            uint32_t xl = (x + MY_GRID_W - 1u) % MY_GRID_W;
            uint32_t xr = (x + 1u) % MY_GRID_W;
            uint32_t yu = (y + MY_GRID_H - 1u) % MY_GRID_H;
            uint32_t yd = (y + 1u) % MY_GRID_H;

            float u = inst->fhn_u[idx];
            float w = inst->fhn_w[idx];

            float lap_u = inst->fhn_u[y * MY_GRID_W + xl]
                        + inst->fhn_u[y * MY_GRID_W + xr]
                        + inst->fhn_u[yu * MY_GRID_W + x]
                        + inst->fhn_u[yd * MY_GRID_W + x]
                        - 4.0f * u;

            float net_mask = (inst->mycelium_grid[idx] > 0u) ? 1.0f : 0.22f;
            float nut_drive = ((float)inst->nutrient_grid[idx] / 255.0f) * (0.35f + 0.55f * moisture);
            float i_ext = nut_drive + 0.12f * sinf(inst->wave_ph + (float)x * 0.4f + (float)y * 0.3f) * wave_norm;

            float du = (u - (u * u * u) / 3.0f - w + i_ext) * net_mask + coupling * lap_u;
            float dw = (u + 0.70f - 0.80f * w) / tau_w;

            float u_next = clampf(u + dt * du, -2.2f, 2.2f);
            float w_next = clampf(w + dt * dw, -1.5f, 2.0f);
            inst->fhn_u_next[idx] = u_next;
            inst->fhn_w[idx] = w_next;

            /* Sanfte Nährstoff-Diffusion */
            if (inst->nutrient_grid[idx] > 4u) {
                uint32_t n_idx = (idx + 17u) % MY_GRID_CELLS;
                uint32_t share = (uint32_t)inst->nutrient_grid[idx] / 12u;
                if (share > 0u && (uint32_t)inst->nutrient_grid[n_idx] + share <= 255u) {
                    inst->nutrient_grid[idx] = (uint8_t)((uint32_t)inst->nutrient_grid[idx] - share);
                    inst->nutrient_grid[n_idx] = (uint8_t)((uint32_t)inst->nutrient_grid[n_idx] + share);
                }
            }
        }
    }

    memcpy(inst->fhn_u, inst->fhn_u_next, sizeof(inst->fhn_u));
}

static void my_schedule_event(my_inst_t* inst, float moisture, float toxicity, float breath_val, float wave_val) {
    float r = rng01(inst);
    float slow_macro = 0.5f + 0.5f * sinf(inst->turgor_ph);
    float pause_factor = 1.15f + 1.35f * slow_macro + 0.55f * (1.0f - toxicity);
    float base_sec;
    if (r < 0.20f + 0.18f * toxicity) {
        base_sec = (0.30f + rng01(inst) * (0.78f - 0.20f * moisture)) * pause_factor;
    } else if (r < 0.68f) {
        base_sec = (0.90f + rng01(inst) * (2.15f - 0.45f * moisture)) * pause_factor;
    } else {
        base_sec = (2.15f + rng01(inst) * 3.30f) * pause_factor;
    }
    float breath_mod = clampf(0.60f + 0.65f * breath_val - 0.20f * wave_val, 0.25f, 1.50f);
    inst->next_event_sec = clampf(base_sec * breath_mod, 0.06f, 3.20f);
    inst->event_acc_sec = 0.0f;
}

static void my_trigger_node_voice(my_inst_t* inst,
                                  float freq_hz,
                                  float fm_depth,
                                  float brightness,
                                  float decay_rate,
                                  float pan,
                                  float amp,
                                  float az_target,
                                  float el_target,
                                  float overtone_ratio,
                                  float overtone_mix) {
    int slot = -1;
    float min_env = 1e9f;
    for (uint32_t i = 0u; i < MY_PLUCK_VOICES; ++i) {
        if (!inst->plucks[i].active) {
            slot = (int)i;
            break;
        }
        if (inst->plucks[i].env < min_env) {
            min_env = inst->plucks[i].env;
            slot = (int)i;
        }
    }
    if (slot < 0) return;

    my_node_voice_t* v = &inst->plucks[slot];
    v->active = 1;
    v->carrier_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    v->mod_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    v->overtone_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    v->sub_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
    v->base_freq = clampf(freq_hz, 55.0f, 1650.0f);
    v->overtone_ratio = clampf(overtone_ratio, 0.5f, 4.0f);
    v->overtone_mix = clampf(overtone_mix, 0.0f, 0.9f);
    v->target_azimuth = clampf(az_target, -1.55f, 1.55f);
    v->target_elevation = clampf(el_target, -1.0f, 1.0f);
    v->env = 1.0f;
    v->env_decay = clampf(decay_rate, 0.9991f, 0.99993f);
    v->fm_index = clampf(fm_depth, 0.0f, 5.2f);
    v->brightness = clampf(brightness, 0.15f, 1.0f);
    v->lp_state = 0.0f;
    v->pan = clampf(pan, 0.05f, 0.95f);
    v->amp = clampf(amp, 0.03f, 0.22f);
}

static void my_update_spores_germination(my_inst_t* inst,
                                       float moisture,
                                       float toxicity,
                                       float spore_norm,
                                       float root_hz,
                                       float pan,
                                       float az_t,
                                       float el_t,
                                       float local_u,
                                       float local_nut) {
    if (spore_norm <= 0.03f) return;

    int slot = -1;
    float lowest_pot = 2.0f;
    for (uint32_t s = 0u; s < MY_SPORE_VOICES; ++s) {
        if (!inst->spores[s].active && inst->spores[s].germ_pot < lowest_pot) {
            lowest_pot = inst->spores[s].germ_pot;
            slot = (int)s;
        }
    }
    if (slot < 0) slot = (int)(rng01(inst) * (float)MY_SPORE_VOICES) % (int)MY_SPORE_VOICES;

    my_spore_germ_t* sp = &inst->spores[slot];
    float d_germ = (0.14f + 0.36f * moisture) * (0.35f + 0.85f * local_nut)
                 + 0.22f * fabsf(local_u)
                 - 0.12f * toxicity;
    sp->germ_pot = clampf(sp->germ_pot + d_germ, 0.0f, 1.25f);

    float crit_thresh = 0.78f - 0.24f * moisture;
    if (sp->germ_pot >= crit_thresh && (!sp->active || sp->env < 0.15f)) {
        sp->germ_pot = 0.12f * rng01(inst);
        sp->active = 1;
        sp->phase = wrap_two_pi(rng01(inst) * MY_TWO_PI);
        sp->harm_ph = wrap_two_pi(rng01(inst) * MY_TWO_PI);
        uint32_t s_idx = (uint32_t)(rng01(inst) * 11.0f) % 11u;
        sp->freq = clampf(root_hz * g_scale_ratios[s_idx] * (1.5f + rng01(inst) * 2.0f), 420.0f, 1750.0f);
        sp->decay = 0.968f + rng01(inst) * 0.025f;
        sp->azimuth = az_t;
        sp->elevation = el_t;
        sp->pan = pan;
        sp->amp = clampf((0.012f + 0.024f * spore_norm) * (0.65f + 0.55f * local_nut), 0.008f, 0.055f);
        sp->env = 1.0f;
    }
}

static void my_step_growth(my_inst_t* inst,
                           float moisture,
                           float toxicity,
                           float root_semis,
                           float stereo_w,
                           float breath_val,
                           float fm_norm,
                           float spore_norm,
                           float orbit_norm,
                           float wave_norm) {
    static const float ov_ratios[5] = { 1.5f, 2.0f, 2.5f, 3.0f, 1.3333f };
    float root_hz = clampf(123.47f * powf(2.0f, root_semis / 12.0f), 55.0f, 280.0f);

    if (rng01(inst) < 0.28f + 0.52f * moisture) {
        uint32_t r_idx = (uint32_t)(rng01(inst) * (float)MY_GRID_CELLS) % MY_GRID_CELLS;
        float n_add = (float)inst->nutrient_grid[r_idx] + 60.0f + rng01(inst) * 120.0f;
        inst->nutrient_grid[r_idx] = (uint8_t)clampf(n_add, 0.0f, 255.0f);
        /* Nährstoff-Reiz erzeugt weiche bioelektrische Spitzenwelle */
        inst->fhn_u[r_idx] = clampf(inst->fhn_u[r_idx] + 0.55f + 0.45f * moisture, -2.0f, 2.0f);
    }

    my_step_fhn_field(inst, moisture, toxicity, wave_norm);

    float wave_factor = 0.85f + 0.25f * sinf(inst->wave_ph) * wave_norm;
    uint32_t active_h = (uint32_t)clampf((1.0f + rng01(inst) * (float)MY_HYPHAE_CNT) * wave_factor, 1.0f, (float)MY_HYPHAE_CNT);

    for (uint32_t h = 0u; h < active_h; ++h) {
        if (toxicity > 0.05f && rng01(inst) < toxicity * 0.25f) {
            uint32_t cur = (uint32_t)(inst->hypha_y[h] * (int)MY_GRID_W + inst->hypha_x[h]);
            if (inst->mycelium_grid[cur] > 0u) {
                inst->mycelium_grid[cur] = 0u;
                if (inst->active_nodes > 0u) inst->active_nodes--;
            }
            inst->hypha_x[h] = (int)(rng01(inst) * (float)MY_GRID_W) % (int)MY_GRID_W;
            inst->hypha_y[h] = (int)(rng01(inst) * (float)MY_GRID_H) % (int)MY_GRID_H;
            inst->hypha_dir[h] = (int)(rng01(inst) * 4.0f) & 3;
        }

        if (rng01(inst) < 0.25f + toxicity * 0.50f) {
            int delta = (rng01(inst) < 0.5f) ? 1 : 3;
            inst->hypha_dir[h] = (inst->hypha_dir[h] + delta) & 3;
        }

        int nx = (inst->hypha_x[h] + g_dx[inst->hypha_dir[h]] + (int)MY_GRID_W) % (int)MY_GRID_W;
        int ny = (inst->hypha_y[h] + g_dy[inst->hypha_dir[h]] + (int)MY_GRID_H) % (int)MY_GRID_H;
        inst->hypha_x[h] = nx;
        inst->hypha_y[h] = ny;

        uint32_t idx = (uint32_t)(ny * (int)MY_GRID_W + nx);
        int anastomosed = 0;
        if (inst->mycelium_grid[idx] == 0u) {
            inst->active_nodes++;
        } else {
            /* Anastomose: bestehende Hyphe verschmilzt -> gekoppelter Signalknoten */
            anastomosed = 1;
            inst->anastomosis_count++;
            inst->fhn_u[idx] = clampf(inst->fhn_u[idx] + 0.45f, -2.0f, 2.0f);
        }
        inst->mycelium_grid[idx] = 255u;

        float gx = ((float)nx / (float)(MY_GRID_W - 1u)) * 2.0f - 1.0f;
        float gy = ((float)ny / (float)(MY_GRID_H - 1u)) * 2.0f - 1.0f;
        float az_t = clampf((gx * 1.35f + rng_signed(inst) * 0.32f * orbit_norm) * stereo_w, -1.55f, 1.55f);
        float el_t = clampf(gy * 0.75f + rng_signed(inst) * 0.28f * orbit_norm, -1.0f, 1.0f);
        float pan = clampf(0.5f + 0.46f * sinf(az_t), 0.05f, 0.95f);

        float local_u = inst->fhn_u[idx];
        float local_nut = (float)inst->nutrient_grid[idx] / 255.0f;
        float comm_impulse = fabsf(local_u) + (anastomosed ? 0.45f : 0.0f);

        if (local_nut > 0.10f || comm_impulse > 0.48f || rng01(inst) < 0.20f + 0.42f * moisture * breath_val) {
            float n_str = (local_nut > 0.10f) ? local_nut : (0.25f + rng01(inst) * 0.60f);
            if (local_nut > 0.10f) {
                inst->nutrient_grid[idx] = (uint8_t)((float)inst->nutrient_grid[idx] * (0.25f + 0.35f * rng01(inst)));
            }

            uint32_t s_idx = (uint32_t)(rng01(inst) * 11.0f) % 11u;
            float r_oct = rng01(inst);
            float oct_shift = (r_oct < 0.24f) ? 0.5f : ((r_oct > 0.82f) ? 1.5f : 1.0f);
            float detune = 1.0f + rng_signed(inst) * (0.008f + 0.045f * toxicity);
            float freq = root_hz * g_scale_ratios[s_idx] * oct_shift * detune;
            uint32_t o_idx = (uint32_t)(rng01(inst) * 5.0f) % 5u;
            float ov_mix = clampf(0.18f + 0.50f * fm_norm + 0.22f * wave_norm, 0.10f, 0.85f);
            float fm_d = (0.14f + rng01(inst) * fm_norm * 3.8f) * (0.35f + 0.65f * n_str + 0.40f * toxicity);
            float bright = clampf(0.20f + 0.70f * fm_norm + 0.18f * toxicity, 0.15f, 0.95f);
            float decay = 0.99924f + rng01(inst) * 0.00066f;
            float amp = clampf((0.05f + rng01(inst) * 0.14f * n_str) * (0.55f + 0.55f * breath_val) * (anastomosed ? 1.15f : 1.0f), 0.03f, 0.22f);
            my_trigger_node_voice(inst, freq, fm_d, bright, decay, pan, amp, az_t, el_t, ov_ratios[o_idx], ov_mix);
        }

        my_update_spores_germination(inst, moisture, toxicity, spore_norm, root_hz, pan, az_t, el_t, local_u, local_nut);
    }

    for (uint32_t i = 0u; i < MY_GRID_CELLS; ++i) {
        if (inst->mycelium_grid[i] > 0u) {
            uint32_t drop = (uint32_t)(1.0f + rng01(inst) * (2.0f + toxicity * 14.0f));
            if ((uint32_t)inst->mycelium_grid[i] <= drop) {
                inst->mycelium_grid[i] = 0u;
                if (inst->active_nodes > 0u) inst->active_nodes--;
            } else {
                inst->mycelium_grid[i] = (uint8_t)((uint32_t)inst->mycelium_grid[i] - drop);
            }
        }
    }

    if (inst->active_nodes < 3u) {
        my_seed_network(inst, toxicity);
    }
}

static synaps_dsp_status_t my_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                my_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                my_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                my_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    my_inst_t* inst = (my_inst_t*)instance;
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

    uint32_t echo_len = inst->echo_len;
    float max_tap = (float)(echo_len - 8u);
    float smooth_coeff = clampf(MY_TWO_PI * 24.0f * inv_sr, 0.0008f, 0.16f);
    float dc_r = expf(-MY_TWO_PI * 40.0f * inv_sr);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float moisture   = clampf(inst->smooth[PARAM_MOISTURE]   + cv0 * 0.20f, 0.0f, 1.0f);
        float toxicity   = clampf(inst->smooth[PARAM_TOXICITY]   + cv1 * 0.20f, 0.0f, 1.0f);
        float space_norm = clampf(inst->smooth[PARAM_SPACE_3D]   + cv3 * 0.25f, 0.0f, 1.0f);
        float spore_rm   = clampf(inst->smooth[PARAM_SPORE_RM]   + cv3 * 0.15f, 0.0f, 1.0f);
        float fm_norm    = clampf(inst->smooth[PARAM_FM_DEPTH]   + cv2 * 0.20f, 0.0f, 1.0f);
        float spore_norm = clampf(inst->smooth[PARAM_SPORES]     + cv1 * 0.15f, 0.0f, 1.0f);
        float root_semis = clampf(inst->smooth[PARAM_ROOT]       + cv0 * 6.0f, -12.0f, 12.0f);
        float stereo_w   = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float orbit_norm = clampf(inst->smooth[PARAM_ORBIT_3D]   + cv2 * 0.15f, 0.0f, 1.0f);
        float wave_norm  = clampf(inst->smooth[PARAM_WAVE_PULSE] + cv1 * 0.15f, 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->breath_slow    = wrap_two_pi(inst->breath_slow    + MY_TWO_PI * (0.045f + 0.06f * moisture) * inv_sr);
        inst->breath_mid     = wrap_two_pi(inst->breath_mid     + MY_TWO_PI * (0.170f + 0.25f * toxicity) * inv_sr);
        inst->breath_fast    = wrap_two_pi(inst->breath_fast    + MY_TWO_PI * (0.730f + 1.40f * toxicity) * inv_sr);
        inst->wave_ph        = wrap_two_pi(inst->wave_ph        + MY_TWO_PI * (0.080f + 0.34f * wave_norm + 0.12f * moisture) * inv_sr);
        inst->orbit_ph       = wrap_two_pi(inst->orbit_ph       + MY_TWO_PI * (0.050f + 0.18f * orbit_norm) * inv_sr);
        inst->turgor_ph      = wrap_two_pi(inst->turgor_ph      + MY_TWO_PI * (0.014f + 0.020f * wave_norm) * inv_sr);
        inst->osmosis_ph     = wrap_two_pi(inst->osmosis_ph     + MY_TWO_PI * (0.023f + 0.028f * moisture) * inv_sr);
        inst->anastomosis_ph = wrap_two_pi(inst->anastomosis_ph + MY_TWO_PI * (0.037f + 0.045f * fm_norm) * inv_sr);
        inst->humus_ph       = wrap_two_pi(inst->humus_ph       + MY_TWO_PI * (0.009f + 0.015f * orbit_norm) * inv_sr);

        float b_slow = 0.5f + 0.5f * sinf(inst->breath_slow);
        float b_mid  = 0.5f + 0.5f * sinf(inst->breath_mid);
        float b_fast = 0.5f + 0.5f * sinf(inst->breath_fast);
        float breath_val = clampf(0.55f * b_slow + 0.30f * b_mid + 0.15f * b_fast, 0.0f, 1.0f);
        float wave_val   = 0.5f + 0.5f * sinf(inst->wave_ph);

        inst->event_acc_sec += inv_sr;
        if (inst->event_acc_sec >= inst->next_event_sec) {
            my_step_growth(inst, moisture, toxicity, root_semis, stereo_w, breath_val, fm_norm, spore_norm, orbit_norm, wave_norm);
            my_schedule_event(inst, moisture, toxicity, breath_val, wave_val);
        }

        float turgor = 0.5f + 0.5f * sinf(inst->turgor_ph);
        float osmosis = 0.5f + 0.5f * sinf(inst->osmosis_ph + 1.1f);
        float anastomosis = 0.5f + 0.5f * sinf(inst->anastomosis_ph + 2.4f);
        float humus_drift = sinf(inst->humus_ph);

        float dry_l = 0.0f, dry_r = 0.0f;
        float spore_send_l = 0.0f, spore_send_r = 0.0f;

        for (uint32_t p_idx = 0u; p_idx < MY_PLUCK_VOICES; ++p_idx) {
            my_node_voice_t* v = &inst->plucks[p_idx];
            if (!v->active) continue;

            v->orbit_ph = wrap_two_pi(v->orbit_ph + MY_TWO_PI * v->orbit_spd * (0.25f + 1.2f * orbit_norm) * inv_sr);
            float az_inst = v->target_azimuth + sinf(v->orbit_ph + inst->orbit_ph) * 0.35f * orbit_norm;
            float el_inst = v->target_elevation + cosf(v->orbit_ph * 0.75f - inst->orbit_ph * 0.5f) * 0.30f * orbit_norm;
            float pan_inst = clampf(0.5f + 0.46f * sinf(az_inst) * stereo_w, 0.05f, 0.95f);
            float elev_gain = 1.0f - 0.14f * fabsf(el_inst) * orbit_norm;

            float mod_sig = sinf(v->mod_ph);
            v->mod_ph = wrap_two_pi(v->mod_ph + MY_TWO_PI * (v->base_freq * 2.0f) * inv_sr);
            v->overtone_ph = wrap_two_pi(v->overtone_ph + MY_TWO_PI * (v->base_freq * v->overtone_ratio) * inv_sr);
            v->sub_ph = wrap_two_pi(v->sub_ph + MY_TWO_PI * (v->base_freq * 0.5f) * inv_sr);

            float inst_freq = clampf(
                v->base_freq * (0.68f + 0.22f * moisture) + mod_sig * v->base_freq * 0.12f * v->fm_index * v->env * (0.55f + 0.45f * wave_val * wave_norm),
                36.0f, 1850.0f
            );
            v->carrier_ph = wrap_two_pi(v->carrier_ph + MY_TWO_PI * inst_freq * inv_sr);

            float core_sig = sinf(v->carrier_ph);
            float harm_sig = sinf(v->overtone_ph + (0.12f + 0.14f * anastomosis) * core_sig) * (v->overtone_mix * (0.14f + 0.08f * anastomosis));
            float sub_sig = sinf(v->sub_ph) * (0.52f + 0.30f * moisture) * (1.0f - 0.20f * toxicity);
            float exc_sig = core_sig * 0.58f + harm_sig + sub_sig;
            float res_sig = step_hypha_resonator(v, exc_sig, inst_freq * v->overtone_ratio, inv_sr, 0.40f + 0.45f * moisture);
            float raw_v = (exc_sig * 0.78f + res_sig * 0.55f) * v->env * v->amp * elev_gain * 0.85f;

            float lp_c = clampf(0.016f + 0.065f * v->brightness * v->env * (0.38f + 0.42f * moisture), 0.010f, 0.10f);
            v->lp_state += lp_c * (raw_v - v->lp_state);

            dry_l += v->lp_state * cosf(pan_inst * MY_HALF_PI);
            dry_r += v->lp_state * sinf(pan_inst * MY_HALF_PI);

            v->env *= v->env_decay;
            if (v->env < 0.0007f) {
                v->active = 0;
                v->env = 0.0f;
            }
        }

        for (uint32_t s_idx = 0u; s_idx < MY_SPORE_VOICES; ++s_idx) {
            my_spore_germ_t* s = &inst->spores[s_idx];
            if (!s->active) continue;

            s->orbit_ph = wrap_two_pi(s->orbit_ph + MY_TWO_PI * s->orbit_spd * (0.25f + 1.1f * orbit_norm) * inv_sr);
            float az_inst = s->azimuth + cosf(s->orbit_ph + inst->orbit_ph) * 0.36f * orbit_norm;
            float pan_inst = clampf(0.5f + 0.46f * sinf(az_inst) * stereo_w, 0.05f, 0.95f);

            s->phase = wrap_two_pi(s->phase + MY_TWO_PI * s->freq * inv_sr);
            s->harm_ph = wrap_two_pi(s->harm_ph + MY_TWO_PI * (s->freq * 1.5f) * inv_sr);
            float raw_s = (sinf(s->phase) * 0.72f + sinf(s->harm_ph) * 0.28f) * s->env * s->amp;
            s->lp_state += (0.018f + 0.022f * moisture) * (raw_s * 0.42f - s->lp_state);

            float sp_l = s->lp_state * cosf(pan_inst * MY_HALF_PI);
            float sp_r = s->lp_state * sinf(pan_inst * MY_HALF_PI);
            dry_l += sp_l * 0.12f;
            dry_r += sp_r * 0.12f;
            spore_send_l += sp_l * (0.25f + spore_rm * 1.40f);
            spore_send_r += sp_r * (0.25f + spore_rm * 1.40f);

            s->env *= s->decay;
            if (s->env < 0.0008f) {
                s->active = 0;
                s->env = 0.0f;
            }
        }

        float cap_base = 33.0f * (0.85f + 0.25f * (1.0f - toxicity * 0.4f)) + humus_drift * 2.4f;
        float cap_harm = cap_base * 1.5f + sinf(inst->osmosis_ph) * 1.3f;
        inst->cap_sub_a = wrap_two_pi(inst->cap_sub_a + MY_TWO_PI * cap_base * inv_sr);
        inst->cap_sub_b = wrap_two_pi(inst->cap_sub_b + MY_TWO_PI * cap_harm * inv_sr);
        float cap_raw = (
            sinf(inst->cap_sub_a) * (0.58f + 0.22f * turgor) +
            sinf(inst->cap_sub_b + 0.5f * sinf(inst->anastomosis_ph)) * (0.24f + 0.20f * osmosis)
        ) * (0.38f + 0.26f * (0.6f * turgor + 0.4f * osmosis));

        float cap_a = clampf(MY_TWO_PI * (105.0f + 70.0f * moisture) * inv_sr, 0.0015f, 0.045f);
        float cap_pan = clampf(0.5f + 0.32f * sinf(inst->humus_ph * 0.7f + inst->orbit_ph * 0.35f) * stereo_w, 0.15f, 0.85f);
        inst->cap_lp_l += cap_a * (cap_raw * cosf(cap_pan * MY_HALF_PI) * 1.35f - inst->cap_lp_l);
        inst->cap_lp_r += cap_a * (cap_raw * sinf(cap_pan * MY_HALF_PI) * 1.35f - inst->cap_lp_r);

        float drop_raw = (rng01(inst) < (0.00014f + 0.00050f * moisture * spore_norm))
            ? rng_signed(inst) * (0.10f + 0.12f * osmosis)
            : 0.0f;
        inst->micro_lp += clampf(MY_TWO_PI * (200.0f + 150.0f * moisture) * inv_sr, 0.004f, 0.07f) * (drop_raw - inst->micro_lp);

        dry_l += inst->cap_lp_l * 0.48f + inst->micro_lp * 0.20f;
        dry_r += inst->cap_lp_r * 0.48f + inst->micro_lp * 0.20f;

        float wave_mod = sinf(inst->wave_ph) * 0.04f * wave_norm;
        uint32_t tap1_l = (uint32_t)clampf((float)sr * (0.19f + 0.08f * stereo_w + wave_mod), 512.0f, max_tap);
        uint32_t tap1_r = (uint32_t)clampf((float)sr * (0.29f + 0.10f * stereo_w - wave_mod), 512.0f, max_tap);
        uint32_t tap2_l = (uint32_t)clampf((float)sr * (0.45f + 0.22f * space_norm + wave_mod * 1.5f), 1024.0f, max_tap);
        uint32_t tap2_r = (uint32_t)clampf((float)sr * (0.61f + 0.28f * space_norm - wave_mod * 1.5f), 1024.0f, max_tap);

        float e_l = 0.65f * inst->echo_l[(inst->echo_idx + echo_len - tap1_l) % echo_len]
                  + 0.35f * inst->echo_l[(inst->echo_idx + echo_len - tap2_l) % echo_len];
        float e_r = 0.65f * inst->echo_r[(inst->echo_idx + echo_len - tap1_r) % echo_len]
                  + 0.35f * inst->echo_r[(inst->echo_idx + echo_len - tap2_r) % echo_len];

        float soft_a = clampf(0.065f + 0.065f * moisture, 0.04f, 0.16f);
        inst->echo_lp_l += soft_a * (e_l - inst->echo_lp_l);
        inst->echo_lp_r += soft_a * (e_r - inst->echo_lp_r);
        inst->echo_hp_l += 0.015f * (inst->echo_lp_l - inst->echo_hp_l);
        inst->echo_hp_r += 0.015f * (inst->echo_lp_r - inst->echo_hp_r);

        float raw_fb_l = inst->echo_lp_l - inst->echo_hp_l;
        float raw_fb_r = inst->echo_lp_r - inst->echo_hp_r;

        float ap_g = 0.36f;
        float d1_l = inst->ap1_l[inst->ap1_idx], d1_r = inst->ap1_r[inst->ap1_idx];
        float a1_l = -ap_g * raw_fb_l + d1_l, a1_r = -ap_g * raw_fb_r + d1_r;
        inst->ap1_l[inst->ap1_idx] = raw_fb_l + ap_g * a1_l;
        inst->ap1_r[inst->ap1_idx] = raw_fb_r + ap_g * a1_r;
        inst->ap1_idx = (inst->ap1_idx + 1u) % inst->ap1_cap;

        float d2_l = inst->ap2_l[inst->ap2_idx], d2_r = inst->ap2_r[inst->ap2_idx];
        float fb_l = -ap_g * a1_l + d2_l, fb_r = -ap_g * a1_r + d2_r;
        inst->ap2_l[inst->ap2_idx] = a1_l + ap_g * fb_l;
        inst->ap2_r[inst->ap2_idx] = a1_r + ap_g * fb_r;
        inst->ap2_idx = (inst->ap2_idx + 1u) % inst->ap2_cap;

        float echo_fb = clampf(0.34f + space_norm * 0.44f, 0.10f, 0.78f);
        inst->echo_l[inst->echo_idx] = organic_sat(dry_l * 0.48f + spore_send_l * 0.35f + fb_l * echo_fb, 1.05f);
        inst->echo_r[inst->echo_idx] = organic_sat(dry_r * 0.48f + spore_send_r * 0.35f + fb_r * echo_fb, 1.05f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float echo_wet = space_norm * 0.62f;
        float mix_l = dry_l * (1.0f - 0.15f * echo_wet) + fb_l * echo_wet;
        float mix_r = dry_r * (1.0f - 0.15f * echo_wet) + fb_r * echo_wet;

        float dc_l = mix_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = mix_l; inst->dc_y_l = dc_l;
        float dc_r_val = mix_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = mix_r; inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.72f) * 2.55f);
        out_l[i] = organic_sat(dc_l * out_gain, 1.35f) * 0.88f;
        out_r[i] = organic_sat(dc_r_val * out_gain, 1.35f) * 0.88f;
        /* synaps_post_dc2 (per-frame highpass 40Hz) */
        {
            float _sl = organic_sat(out_l[i], 1.15f) * 0.88f;
            float _sr = organic_sat(out_r[i], 1.15f) * 0.88f;
            float dc2_r = expf(-MY_TWO_PI * 40.0f * inv_sr);
            out_l[i] = _sl - inst->dc2_xl + dc2_r * inst->dc2_yl; inst->dc2_xl = _sl; inst->dc2_yl = out_l[i];
            out_r[i] = _sr - inst->dc2_xr + dc2_r * inst->dc2_yr; inst->dc2_xr = _sr; inst->dc2_yr = out_r[i];
        }
    }

        {
        double dc_trim_sum_l = 0.0, dc_trim_sum_r = 0.0;
        for (uint32_t _i = 0; _i < ctx->num_frames; ++_i) {
            dc_trim_sum_l += out_l[_i]; dc_trim_sum_r += out_r[_i];
        }
        if (ctx->num_frames > 0) {
            float _ml = (float)(dc_trim_sum_l / (double)ctx->num_frames);
            float _mr = (float)(dc_trim_sum_r / (double)ctx->num_frames);
            for (uint32_t _i = 0; _i < ctx->num_frames; ++_i) {
                out_l[_i] -= _ml; out_r[_i] -= _mr;
            }
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_my_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    my_create,
    my_destroy,
    my_reset,
    my_set_sample_rate,
    my_get_io_spec,
    my_get_param_count,
    my_get_param_info,
    my_set_param,
    my_get_param,
    my_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_my_api;
}
