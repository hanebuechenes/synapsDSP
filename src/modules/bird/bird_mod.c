#include "synaps_dsp.h"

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

#define BIRD_TWO_PI    6.28318530717958647692f
#define BIRD_HALF_PI   1.57079632679489661923f
#define BIRD_VOICES    4u
#define BIRD_MAX_DELAY 1.80f

typedef enum bird_param_idx {
    PARAM_BASE_HZ   = 0,
    PARAM_SPECIES   = 1,
    PARAM_RATE      = 2,
    PARAM_CONTOUR   = 3,
    PARAM_TRILL     = 4,
    PARAM_SYRINX_FM = 5,
    PARAM_SYRINX_NL = 6,
    PARAM_FORMANT   = 7,
    PARAM_BREATH    = 8,
    PARAM_DIALOG    = 9,
    PARAM_STEREO_W  = 10,
    PARAM_SPACE     = 11,
    PARAM_LEVEL     = 12,
    PARAM_COUNT     = 13
} bird_param_idx_t;

typedef enum bird_profile_id {
    PROF_AUTO_MIX          = 0,
    PROF_BLACKBIRD_THRUSH  = 1,
    PROF_NIGHTINGALE       = 2,
    PROF_TIT_WREN          = 3,
    PROF_CUCKOO_FOREST     = 4,
    PROF_RAVEN_CROW        = 5,
    PROF_ROBIN_FINCH       = 6,
    PROF_BIRD_OF_PARADISE  = 7,
    PROF_COCKATOO_PARROT   = 8,
    PROF_BELLBIRD          = 9,
    PROF_RAINFOREST_CHORUS = 10
} bird_profile_id_t;

typedef struct bird_voice {
    int active;
    int profile;
    int layer;              /* 0 = nah, 1 = mitte, 2 = fern, 3 = dialog-antwort */
    int syllables_left;
    int group_remaining;
    int is_cuckoo_second;

    float dist;
    float syl_dur;
    float syl_atk;
    float syl_rel;
    float syl_elapsed;
    float gap_timer;
    float breath_arch;

    /* Bioakustische Grundfrequenz- & Konturparameter (Hz) */
    float f_start;
    float f_mid;
    float f_end;
    float pitch_exp;
    float scoop_hz;
    float hook_hz;
    float hook_pos;
    float tail_hz;

    /* Zwei-Syrinx-Modell (linke & rechte Syrinx-Membran + Kopplung) */
    float syrinx_split_ratio;
    float syrinx_cross_fm;
    float vib_rate_hz;
    float vib_depth_hz;
    float fm_ratio;
    float fm_index;
    float harm2_mix;
    float harm3_mix;
    float syrinx_nl;
    float form_base_hz;
    float form_track;
    float amp;

    /* Räumliche Position & Bewegung */
    float pan_center;
    float pan_drift;
    float pan_l;
    float pan_r;

    /* Laufende Oszillator- & Filterzustände */
    float cur_f0;
    float cur_amp;
    float cur_fcut;
    float ph_left;
    float ph_right;
    float ph_harm2;
    float ph_harm3;
    float ph_fm;
    float ph_vib;
    float prev_l;
    float prev_r;
    float lp_form1;
    float lp_form2;
    float lp_air;
} bird_voice_t;

typedef struct synaps_dsp_instance {
    double sample_rate;
    uint32_t max_block_frames;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    int override_profile;
    float note_pitch_mul;

    bird_voice_t voices[BIRD_VOICES];
    float master_pause_sec;

    int reply_pending;
    float reply_delay_sec;
    int reply_profile;
    float reply_pan;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float lp_echo_l;
    float lp_echo_r;
    float lp_far_l;
    float lp_far_r;
    float lp_out_l;
    float lp_out_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} synaps_dsp_instance_t;

static const synaps_dsp_param_info_t g_bird_params[PARAM_COUNT] = {
    {  0u, "base_hz",   "Base Hz",    "Hz", "core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "species",   "Species",    "",   "core",    0.0f,  10.0f,  0.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  2u, "rate",      "Rate",       "",   "motion",  0.0f,   1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "contour",   "Contour",    "",   "motion",  0.0f,   1.0f,  0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "trill",     "Trill Hz",   "",   "timbre",  0.0f,   1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "syrinx_fm", "Syrinx FM",  "",   "timbre",  0.0f,   1.0f,  0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "syrinx_nl", "Syrinx NL",  "",   "timbre",  0.0f,   1.0f,  0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "formant",   "Formant",    "",   "timbre",  0.0f,   1.0f,  0.54f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "breath",    "Breath",     "",   "motion",  0.0f,   1.0f,  0.60f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "dialog",    "Dialog",     "",   "space",   0.0f,   1.0f,  0.60f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "stereo_w",  "Stereo W",   "",   "space",   0.0f,   1.0f,  0.80f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "space",     "Space",      "",   "space",   0.0f,   1.0f,  0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "level",     "Level",      "",   "out",     0.0f,   1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
    float x = fmodf(ph, BIRD_TWO_PI);
    if (x < 0.0f) x += BIRD_TWO_PI;
    return x;
}

/* Syrinx-Nichtlinearität (asymmetrische Membran + Strömungs-Ableitung) */
static inline float syrinx_nonlin(float x, float* prev, float nl_amt) {
    if (!isfinite(x)) return 0.0f;
    float d = x - (*prev);
    *prev = x;
    return x
         + nl_amt * 0.34f * (x * x)
         + nl_amt * 0.22f * (x * x * x)
         + nl_amt * 0.26f * d;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ax = fabsf(x);
    float knee = lim * 0.68f;
    if (ax <= knee) return x;
    float sign = (x < 0.0f) ? -1.0f : 1.0f;
    float over = ax - knee;
    float span = lim - knee;
    if (span <= 1e-6f) return sign * lim;
    return sign * (knee + span * (over / (over + span * 1.12f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rand01(synaps_dsp_instance_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00FFFFFFu) / 16777216.0f;
}

static inline float rand_range(synaps_dsp_instance_t* inst, float lo, float hi) {
    return lo + rand01(inst) * (hi - lo);
}

static inline int voice_is_busy(const bird_voice_t* v) {
    return (v->active && (v->syl_elapsed < v->syl_dur || v->syllables_left > 0)) ? 1 : 0;
}

static int resolve_profile(synaps_dsp_instance_t* inst, float species_param, float formant, int is_reply) {
    if (inst->override_profile >= 1 && inst->override_profile <= 9) {
        return inst->override_profile;
    }

    int sp_sel = (int)lroundf(clampf(species_param, 0.0f, 10.0f));
    if (sp_sel >= 1 && sp_sel <= 9) {
        return sp_sel;
    }

    if (is_reply && inst->reply_profile >= 1 && inst->reply_profile <= 9 && rand01(inst) < 0.62f) {
        return inst->reply_profile;
    }

    if (sp_sel == PROF_RAINFOREST_CHORUS) {
        float r = rand01(inst);
        if (r < 0.38f) {
            const int exotics[3] = { PROF_BIRD_OF_PARADISE, PROF_COCKATOO_PARROT, PROF_BELLBIRD };
            return exotics[(int)(rand01(inst) * 3.0f) % 3];
        }
        return 1 + ((int)(rand01(inst) * 9.0f) % 9);
    }

    float r = rand01(inst);
    if (formant > 0.72f && r < 0.44f) {
        const int exotics[3] = { PROF_BIRD_OF_PARADISE, PROF_COCKATOO_PARROT, PROF_BELLBIRD };
        return exotics[(int)(rand01(inst) * 3.0f) % 3];
    }
    if (formant < 0.28f && r < 0.46f) {
        const int songs[3] = { PROF_BLACKBIRD_THRUSH, PROF_ROBIN_FINCH, PROF_CUCKOO_FOREST };
        return songs[(int)(rand01(inst) * 3.0f) % 3];
    }
    return 1 + ((int)(rand01(inst) * 9.0f) % 9);
}

static void profile_pitch_bounds(int prof, float base_hz, float formant, float* out_lo, float* out_hi) {
    float scale = clampf(base_hz / 65.0f, 0.55f, 3.6f);
    float lo = 700.0f;
    float hi = 2400.0f;

    switch (prof) {
        case PROF_BLACKBIRD_THRUSH:
            lo = 780.0f  * sqrtf(scale);
            hi = 2350.0f * powf(scale, 0.75f);
            break;
        case PROF_NIGHTINGALE:
            lo = 1150.0f * sqrtf(scale);
            hi = 3600.0f * powf(scale, 0.75f);
            break;
        case PROF_TIT_WREN:
            lo = 1650.0f * sqrtf(scale);
            hi = 4400.0f * powf(scale, 0.75f);
            break;
        case PROF_CUCKOO_FOREST:
            lo = 520.0f  * sqrtf(scale);
            hi = 1180.0f * powf(scale, 0.75f);
            break;
        case PROF_RAVEN_CROW:
            lo = 260.0f  * sqrtf(scale);
            hi = 880.0f  * powf(scale, 0.75f);
            break;
        case PROF_ROBIN_FINCH:
            lo = 1250.0f * sqrtf(scale);
            hi = 3400.0f * powf(scale, 0.75f);
            break;
        case PROF_BIRD_OF_PARADISE:
            lo = 950.0f  * sqrtf(scale);
            hi = 4200.0f * powf(scale, 0.80f);
            break;
        case PROF_COCKATOO_PARROT:
            lo = 680.0f  * sqrtf(scale);
            hi = 2950.0f * powf(scale, 0.75f);
            break;
        case PROF_BELLBIRD:
        default:
            lo = 1400.0f * sqrtf(scale);
            hi = 3900.0f * powf(scale, 0.75f);
            break;
    }

    float f_shift = (formant - 0.5f) * 480.0f;
    lo = clampf(lo + f_shift * 0.5f, 220.0f, 3200.0f);
    hi = clampf(fmaxf(lo + 450.0f, hi + f_shift), 700.0f, 5200.0f);
    *out_lo = lo;
    *out_hi = hi;
}

static void generate_syllable(synaps_dsp_instance_t* inst,
                              bird_voice_t* v,
                              float base_hz,
                              float rate,
                              float contour,
                              float trill,
                              float syrinx_fm,
                              float syrinx_nl,
                              float formant,
                              float breath,
                              float space) {
    float lo_hz = 700.0f, hi_hz = 2500.0f;
    profile_pitch_bounds(v->profile, base_hz, formant, &lo_hz, &hi_hz);
    float span_hz = fmaxf(320.0f, hi_hz - lo_hz);

    float r1 = rand01(inst);
    float r2 = rand01(inst);
    float r3 = rand01(inst);

    float f0 = clampf(lerpf(lo_hz, hi_hz, clampf(0.15f + 0.70f * r1, 0.0f, 1.0f)), 220.0f, 5200.0f);
    float c_amt = lerpf(0.25f, 1.65f, contour);

    if (v->profile == PROF_CUCKOO_FOREST) {
        if (v->is_cuckoo_second == 0) {
            f0 = clampf(lerpf(lo_hz, hi_hz * 0.85f, 0.45f + 0.35f * r1), 450.0f, 1500.0f);
            v->f_start = f0;
            v->f_mid   = f0 * 1.015f;
            v->f_end   = f0 * 0.99f;
            v->syl_dur = rand_range(inst, 0.14f, 0.22f) * lerpf(1.25f, 0.75f, rate);
            v->gap_timer = rand_range(inst, 0.14f, 0.23f) * lerpf(1.25f, 0.75f, rate);
            v->is_cuckoo_second = 1;
        } else {
            f0 = clampf(v->f_start * 0.7937f, 340.0f, 1300.0f);
            v->f_start = f0 * 1.02f;
            v->f_mid   = f0;
            v->f_end   = f0 * 0.94f;
            v->syl_dur = rand_range(inst, 0.20f, 0.32f) * lerpf(1.25f, 0.75f, rate);
            v->gap_timer = rand_range(inst, 0.55f, 1.35f) * lerpf(1.30f, 0.65f, rate);
            v->is_cuckoo_second = 0;
        }
        v->syl_atk = v->syl_dur * 0.12f;
        v->syl_rel = v->syl_dur * 0.32f;
        v->pitch_exp = 1.1f;
        v->scoop_hz = 0.03f * span_hz * c_amt;
        v->hook_hz  = 0.02f * span_hz * c_amt;
        v->hook_pos = 0.45f;
        v->tail_hz  = -0.04f * span_hz * c_amt;
        v->syrinx_split_ratio = 1.004f;
        v->syrinx_cross_fm = 0.04f * syrinx_fm;
        v->vib_rate_hz = 2.0f + 5.0f * trill;
        v->vib_depth_hz = 8.0f * trill;
        v->fm_ratio = 2.0f;
        v->fm_index = 0.04f + 0.50f * syrinx_fm;
        v->harm2_mix = 0.32f;
        v->harm3_mix = 0.08f;
        v->syrinx_nl = 0.06f + 0.65f * syrinx_nl;
        v->form_base_hz = f0 * lerpf(1.8f, 3.2f, formant);
        v->form_track = 0.85f;
    } else {
        float dir = (r2 < 0.55f) ? 1.0f : -1.0f;
        float jump = dir * span_hz * (0.05f + 0.24f * formant) * (0.3f + 0.9f * r3);
        float f_tgt = clampf(f0 + jump, lo_hz, hi_hz);

        v->f_start = f0;
        v->f_mid   = clampf(lerpf(f0, f_tgt, 0.5f) + (r3 - 0.5f) * span_hz * 0.16f, lo_hz * 0.9f, hi_hz * 1.08f);
        v->f_end   = f_tgt;
        v->pitch_exp = rand_range(inst, 0.65f, 2.05f);
        v->hook_pos  = rand_range(inst, 0.22f, 0.78f);

        switch (v->profile) {
            case PROF_BLACKBIRD_THRUSH:
                v->syl_dur = rand_range(inst, 0.09f, 0.24f) * lerpf(1.25f, 0.72f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.05f, 0.14f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.10f, 0.18f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.06f, 0.20f) * c_amt;
                v->syrinx_split_ratio = 1.008f + 0.012f * syrinx_fm;
                v->syrinx_cross_fm = 0.08f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 3.0f, 7.0f) * lerpf(0.6f, 1.5f, trill);
                v->vib_depth_hz = (4.0f + 36.0f * trill) * r1;
                v->fm_ratio = 1.5f;
                v->fm_index = 0.05f + 0.65f * syrinx_fm;
                v->harm2_mix = 0.24f;
                v->harm3_mix = 0.05f;
                v->syrinx_nl = 0.08f + 0.65f * syrinx_nl;
                v->form_base_hz = 1750.0f + 1450.0f * formant;
                v->form_track = 0.72f;
                v->gap_timer = rand_range(inst, 0.07f, 0.22f) * lerpf(1.25f, 0.65f, rate);
                break;

            case PROF_NIGHTINGALE:
                v->syl_dur = rand_range(inst, 0.045f, 0.13f) * lerpf(1.20f, 0.65f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.03f, 0.12f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.18f, 0.24f) * c_amt;
                v->tail_hz  = span_hz * rand_range(inst, -0.15f, 0.12f) * c_amt;
                v->syrinx_split_ratio = 1.015f + 0.025f * syrinx_fm;
                v->syrinx_cross_fm = 0.14f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 9.0f, 22.0f) * lerpf(0.7f, 1.4f, trill);
                v->vib_depth_hz = (12.0f + 78.0f * trill) * r2;
                v->fm_ratio = 2.0f;
                v->fm_index = 0.08f + 0.80f * syrinx_fm;
                v->harm2_mix = 0.28f;
                v->harm3_mix = 0.12f;
                v->syrinx_nl = 0.10f + 0.70f * syrinx_nl;
                v->form_base_hz = 2200.0f + 1750.0f * formant;
                v->form_track = 0.80f;
                v->gap_timer = rand_range(inst, 0.03f, 0.12f) * lerpf(1.20f, 0.58f, rate);
                break;

            case PROF_TIT_WREN:
                v->syl_dur = rand_range(inst, 0.030f, 0.075f) * lerpf(1.15f, 0.62f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.02f, 0.08f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.12f, 0.16f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.03f, 0.12f) * c_amt;
                v->syrinx_split_ratio = 1.020f + 0.030f * syrinx_fm;
                v->syrinx_cross_fm = 0.18f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 14.0f, 28.0f) * lerpf(0.7f, 1.4f, trill);
                v->vib_depth_hz = (16.0f + 88.0f * trill) * r3;
                v->fm_ratio = 1.5f;
                v->fm_index = 0.10f + 0.85f * syrinx_fm;
                v->harm2_mix = 0.22f;
                v->harm3_mix = 0.14f;
                v->syrinx_nl = 0.12f + 0.72f * syrinx_nl;
                v->form_base_hz = 2600.0f + 1900.0f * formant;
                v->form_track = 0.85f;
                v->gap_timer = rand_range(inst, 0.025f, 0.095f) * lerpf(1.20f, 0.55f, rate);
                break;

            case PROF_RAVEN_CROW:
                v->syl_dur = rand_range(inst, 0.14f, 0.34f) * lerpf(1.25f, 0.75f, rate);
                v->scoop_hz = -span_hz * rand_range(inst, 0.03f, 0.10f) * c_amt;
                v->hook_hz  = -span_hz * rand_range(inst, 0.06f, 0.20f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.12f, 0.28f) * c_amt;
                v->syrinx_split_ratio = 1.012f + 0.022f * syrinx_fm;
                v->syrinx_cross_fm = 0.32f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 4.0f, 11.0f) * lerpf(0.6f, 1.4f, trill);
                v->vib_depth_hz = (8.0f + 50.0f * trill) * r1;
                v->fm_ratio = 0.75f + 0.5f * r2;
                v->fm_index = 0.20f + 1.40f * syrinx_fm;
                v->harm2_mix = 0.45f;
                v->harm3_mix = 0.28f;
                v->syrinx_nl = 0.25f + 0.85f * syrinx_nl;
                v->form_base_hz = 950.0f + 1150.0f * formant;
                v->form_track = 0.55f;
                v->gap_timer = rand_range(inst, 0.16f, 0.42f) * lerpf(1.25f, 0.68f, rate);
                break;

            case PROF_ROBIN_FINCH:
                v->syl_dur = rand_range(inst, 0.06f, 0.16f) * lerpf(1.20f, 0.70f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.04f, 0.14f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.14f, 0.18f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.05f, 0.16f) * c_amt;
                v->syrinx_split_ratio = 1.010f + 0.018f * syrinx_fm;
                v->syrinx_cross_fm = 0.10f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 6.0f, 15.0f) * lerpf(0.7f, 1.4f, trill);
                v->vib_depth_hz = (8.0f + 52.0f * trill) * r2;
                v->fm_ratio = 2.0f;
                v->fm_index = 0.06f + 0.70f * syrinx_fm;
                v->harm2_mix = 0.25f;
                v->harm3_mix = 0.08f;
                v->syrinx_nl = 0.10f + 0.65f * syrinx_nl;
                v->form_base_hz = 2100.0f + 1650.0f * formant;
                v->form_track = 0.78f;
                v->gap_timer = rand_range(inst, 0.05f, 0.16f) * lerpf(1.20f, 0.65f, rate);
                break;

            case PROF_BIRD_OF_PARADISE:
                v->syl_dur = rand_range(inst, 0.08f, 0.26f) * lerpf(1.20f, 0.70f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.10f, 0.26f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.22f, 0.28f) * c_amt;
                v->tail_hz  = span_hz * rand_range(inst, -0.20f, 0.18f) * c_amt;
                v->syrinx_split_ratio = 1.028f + 0.045f * syrinx_fm;
                v->syrinx_cross_fm = 0.28f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 5.0f, 18.0f) * lerpf(0.7f, 1.5f, trill);
                v->vib_depth_hz = (12.0f + 85.0f * trill) * r3;
                v->fm_ratio = 1.4142f + 1.3358f * r1;
                v->fm_index = 0.18f + 1.35f * syrinx_fm;
                v->harm2_mix = 0.36f;
                v->harm3_mix = 0.22f;
                v->syrinx_nl = 0.15f + 0.80f * syrinx_nl;
                v->form_base_hz = 2400.0f + 2100.0f * formant;
                v->form_track = 0.85f;
                v->gap_timer = rand_range(inst, 0.06f, 0.24f) * lerpf(1.20f, 0.65f, rate);
                break;

            case PROF_COCKATOO_PARROT:
                v->syl_dur = rand_range(inst, 0.08f, 0.22f) * lerpf(1.20f, 0.70f, rate);
                v->scoop_hz = span_hz * rand_range(inst, -0.08f, 0.18f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.16f, 0.20f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.08f, 0.24f) * c_amt;
                v->syrinx_split_ratio = 1.018f + 0.032f * syrinx_fm;
                v->syrinx_cross_fm = 0.24f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 4.0f, 12.0f) * lerpf(0.7f, 1.4f, trill);
                v->vib_depth_hz = (10.0f + 65.0f * trill) * r1;
                v->fm_ratio = 1.25f + 0.75f * r2;
                v->fm_index = 0.16f + 1.25f * syrinx_fm;
                v->harm2_mix = 0.40f;
                v->harm3_mix = 0.24f;
                v->syrinx_nl = 0.20f + 0.82f * syrinx_nl;
                v->form_base_hz = 1500.0f + 1700.0f * formant;
                v->form_track = 0.68f;
                v->gap_timer = rand_range(inst, 0.08f, 0.25f) * lerpf(1.20f, 0.65f, rate);
                break;

            case PROF_BELLBIRD:
            default:
                v->syl_dur = rand_range(inst, 0.16f, 0.42f) * lerpf(1.25f, 0.78f, rate);
                v->scoop_hz = span_hz * rand_range(inst, 0.02f, 0.08f) * c_amt;
                v->hook_hz  = span_hz * rand_range(inst, -0.05f, 0.08f) * c_amt;
                v->tail_hz  = -span_hz * rand_range(inst, 0.02f, 0.07f) * c_amt;
                v->syrinx_split_ratio = 1.005f + 0.010f * syrinx_fm;
                v->syrinx_cross_fm = 0.06f * syrinx_fm;
                v->vib_rate_hz = rand_range(inst, 2.0f, 5.5f) * lerpf(0.6f, 1.5f, trill);
                v->vib_depth_hz = (3.0f + 24.0f * trill) * r2;
                v->fm_ratio = 2.0f;
                v->fm_index = 0.03f + 0.55f * syrinx_fm;
                v->harm2_mix = 0.30f;
                v->harm3_mix = 0.26f;
                v->syrinx_nl = 0.04f + 0.50f * syrinx_nl;
                v->form_base_hz = 2700.0f + 2100.0f * formant;
                v->form_track = 0.90f;
                v->gap_timer = rand_range(inst, 0.14f, 0.38f) * lerpf(1.25f, 0.70f, rate);
                break;
        }
        v->syl_atk = v->syl_dur * rand_range(inst, 0.10f, 0.22f);
        v->syl_rel = v->syl_dur * rand_range(inst, 0.24f, 0.42f);
    }

    if (v->syl_dur < 0.025f) v->syl_dur = 0.025f;
    if (v->syl_atk + v->syl_rel > v->syl_dur * 0.85f) {
        v->syl_atk = v->syl_dur * 0.25f;
        v->syl_rel = v->syl_dur * 0.45f;
    }

    v->group_remaining -= 1;
    if (v->group_remaining <= 0) {
        v->group_remaining = 1 + (int)(rand01(inst) * (2.0f + 3.0f * breath));
        v->gap_timer *= rand_range(inst, 1.35f, 2.10f);
    } else {
        v->gap_timer *= rand_range(inst, 0.42f, 0.75f);
    }

    v->syl_elapsed = 0.0f;

    float near_boost = lerpf(1.22f, 0.42f, v->dist);
    float dyn = rand_range(inst, 0.78f, 1.25f);
    float prof_trim = (v->profile == PROF_RAVEN_CROW || v->profile == PROF_COCKATOO_PARROT) ? 0.76f : 0.95f;
    v->amp = clampf(0.46f * near_boost * prof_trim * dyn * (0.75f + 0.35f * space), 0.10f, 0.65f);
}

static void start_bird_phrase(synaps_dsp_instance_t* inst,
                              bird_voice_t* v,
                              int layer,
                              int is_reply,
                              float base_hz,
                              float species_param,
                              float rate,
                              float contour,
                              float trill,
                              float syrinx_fm,
                              float syrinx_nl,
                              float formant,
                              float breath,
                              float dialog,
                              float stereo_w,
                              float space) {
    v->active = 1;
    v->layer = layer;
    v->is_cuckoo_second = 0;

    int prof = resolve_profile(inst, species_param, formant, is_reply);
    v->profile = prof;

    float pan_norm = 0.5f;
    if (is_reply) {
        v->dist = clampf(rand_range(inst, 0.25f, 0.85f), 0.10f, 0.95f);
        pan_norm = clampf(inst->reply_pan, 0.06f, 0.94f);
    } else if (layer == 0) {
        v->dist = rand_range(inst, 0.08f, 0.38f);
        pan_norm = rand_range(inst, 0.15f, 0.85f);
    } else if (layer == 1) {
        v->dist = rand_range(inst, 0.35f, 0.68f);
        pan_norm = rand_range(inst, 0.08f, 0.92f);
    } else {
        v->dist = rand_range(inst, 0.65f, 0.96f);
        pan_norm = rand_range(inst, 0.05f, 0.95f);
    }

    float width_scale = lerpf(0.22f, 1.0f, stereo_w);
    v->pan_center = clampf(0.5f + (pan_norm - 0.5f) * width_scale, 0.04f, 0.96f);
    v->pan_drift  = rand_range(inst, -0.15f, 0.15f) * width_scale;
    v->pan_l = cosf(v->pan_center * BIRD_HALF_PI);
    v->pan_r = sinf(v->pan_center * BIRD_HALF_PI);

    v->breath_arch = clampf(breath * rand_range(inst, 0.55f, 1.15f), 0.0f, 1.0f);
    v->group_remaining = 1 + (int)(rand01(inst) * (2.0f + 2.0f * breath));

    int max_syls = (prof == PROF_NIGHTINGALE || prof == PROF_TIT_WREN) ? 11 : 6;
    v->syllables_left = 1 + (int)(rand01(inst) * (float)max_syls);

    generate_syllable(inst, v, base_hz, rate, contour, trill, syrinx_fm, syrinx_nl, formant, breath, space);
    v->cur_f0 = v->f_start;
    v->cur_fcut = v->form_base_hz;

    if (!is_reply && !inst->reply_pending && dialog > 0.02f && rand01(inst) < clampf(dialog * 0.88f, 0.0f, 0.94f)) {
        inst->reply_pending = 1;
        inst->reply_delay_sec = rand_range(inst, 0.22f, 1.10f) * lerpf(1.30f, 0.58f, rate);
        inst->reply_profile = prof;
        inst->reply_pan = (pan_norm > 0.5f) ? rand_range(inst, 0.10f, 0.35f) : rand_range(inst, 0.65f, 0.90f);
    }
}

static inline float render_bird_voice(bird_voice_t* v,
                                      float inv_sr,
                                      float syrinx_nl,
                                      float formant,
                                      float breath,
                                      float space) {
    float amp_alpha = clampf(BIRD_TWO_PI * 220.0f * inv_sr, 0.005f, 0.15f);

    if (!v->active || v->syl_elapsed >= v->syl_dur) {
        v->cur_amp += amp_alpha * (0.0f - v->cur_amp);
        v->prev_l *= 0.80f;
        v->prev_r *= 0.80f;
        if (fabsf(v->cur_amp) < 1e-5f) {
            v->cur_amp = 0.0f;
            return 0.0f;
        }
        v->ph_left = wrap_two_pi(v->ph_left + BIRD_TWO_PI * clampf(v->cur_f0, 220.0f, 4500.0f) * inv_sr);
        return sinf(v->ph_left) * v->cur_amp * 0.10f;
    }

    float dur = fmaxf(v->syl_dur, 0.010f);
    float u = clampf(v->syl_elapsed / dur, 0.0f, 1.0f);

    float env = 1.0f;
    if (v->syl_elapsed < v->syl_atk) {
        float a = clampf(v->syl_elapsed / fmaxf(v->syl_atk, 0.001f), 0.0f, 1.0f);
        env = a * a * (3.0f - 2.0f * a);
    } else if (v->syl_elapsed > (dur - v->syl_rel)) {
        float r = clampf((dur - v->syl_elapsed) / fmaxf(v->syl_rel, 0.001f), 0.0f, 1.0f);
        env = r * r * (3.0f - 2.0f * r);
    }
    float arch_mix = clampf(v->breath_arch * (0.45f + 0.75f * breath), 0.0f, 1.0f);
    float air_sac = lerpf(1.0f, 0.74f + 0.26f * sinf(u * (float)M_PI), arch_mix);
    v->cur_amp += amp_alpha * (env * air_sac * v->amp - v->cur_amp);

    float p_now = clampf(v->pan_center + v->pan_drift * sinf(u * (float)M_PI), 0.03f, 0.97f);
    v->pan_l += 0.005f * (cosf(p_now * BIRD_HALF_PI) - v->pan_l);
    v->pan_r += 0.005f * (sinf(p_now * BIRD_HALF_PI) - v->pan_r);

    float base_curve = (u < 0.5f)
        ? lerpf(v->f_start, v->f_mid, powf(u * 2.0f, v->pitch_exp))
        : lerpf(v->f_mid, v->f_end, powf((u - 0.5f) * 2.0f, v->pitch_exp));

    float scoop_df = v->scoop_hz * sinf(u * (float)M_PI) * expf(-u * 3.5f);
    float arch_t = (u < v->hook_pos)
        ? (u / fmaxf(v->hook_pos, 0.05f))
        : (1.0f - (u - v->hook_pos) / fmaxf(1.0f - v->hook_pos, 0.05f));
    float hook_df  = v->hook_hz * sinf(clampf(arch_t, 0.0f, 1.0f) * (float)M_PI);
    float tail_df  = v->tail_hz * powf(u, 2.1f);

    float target_f0 = clampf(base_curve + scoop_df + hook_df + tail_df, 200.0f, 5200.0f);
    float f_alpha = clampf(BIRD_TWO_PI * 260.0f * inv_sr, 0.01f, 0.22f);
    v->cur_f0 += f_alpha * (target_f0 - v->cur_f0);

    float vib_df = 0.0f;
    if (v->vib_depth_hz > 0.01f && v->vib_rate_hz > 0.1f) {
        v->ph_vib = wrap_two_pi(v->ph_vib + BIRD_TWO_PI * v->vib_rate_hz * inv_sr);
        vib_df = sinf(v->ph_vib) * v->vib_depth_hz * (0.3f + 0.7f * sinf(u * (float)M_PI));
    }

    float inst_f0 = clampf(v->cur_f0 + vib_df, 200.0f, 5400.0f);
    float f_left  = inst_f0;
    float f_right = clampf(inst_f0 * v->syrinx_split_ratio, 200.0f, 6200.0f);

    float fm_mod = 0.0f;
    if (v->fm_index > 0.001f) {
        float f_fm = clampf(inst_f0 * v->fm_ratio, 120.0f, 6500.0f);
        v->ph_fm = wrap_two_pi(v->ph_fm + BIRD_TWO_PI * f_fm * inv_sr);
        fm_mod = sinf(v->ph_fm) * v->fm_index * (0.35f + 0.65f * sinf(u * (float)M_PI));
    }

    float cross = sinf(v->ph_right) * v->syrinx_cross_fm;
    v->ph_left  = wrap_two_pi(v->ph_left  + BIRD_TWO_PI * f_left  * inv_sr);
    v->ph_right = wrap_two_pi(v->ph_right + BIRD_TWO_PI * f_right * inv_sr);
    v->ph_harm2 = wrap_two_pi(v->ph_harm2 + BIRD_TWO_PI * clampf(inst_f0 * 2.0f, 400.0f, 8000.0f) * inv_sr);
    v->ph_harm3 = wrap_two_pi(v->ph_harm3 + BIRD_TWO_PI * clampf(inst_f0 * 3.0f, 600.0f, 9500.0f) * inv_sr);

    float s_l = sinf(v->ph_left  + fm_mod + cross);
    float s_r = sinf(v->ph_right - fm_mod * 0.65f);
    float s2  = sinf(v->ph_harm2 + fm_mod * 0.5f) * v->harm2_mix;
    float s3  = sinf(v->ph_harm3 + fm_mod * 0.25f) * v->harm3_mix;

    float nl_amt = clampf(v->syrinx_nl * (0.35f + 0.95f * syrinx_nl), 0.0f, 0.98f);
    if (nl_amt > 0.005f) {
        s_l = soft_clip(syrinx_nonlin(s_l, &v->prev_l, nl_amt), 0.95f);
        s_r = soft_clip(syrinx_nonlin(s_r, &v->prev_r, nl_amt * 0.92f), 0.95f);
    }

    float raw = 0.56f * s_l + 0.44f * s_r + s2 + s3;

    float tgt_cut = clampf(
        lerpf(v->form_base_hz * 0.62f, v->form_base_hz * 1.48f, formant) *
        lerpf(1.0f, clampf(inst_f0 / 1200.0f, 0.55f, 2.1f), v->form_track),
        500.0f,
        7800.0f
    );
    v->cur_fcut += 0.025f * (tgt_cut - v->cur_fcut);
    float f_coeff = clampf(BIRD_TWO_PI * v->cur_fcut * inv_sr, 0.02f, 0.85f);
    v->lp_form1 += f_coeff * (raw - v->lp_form1);
    v->lp_form2 += f_coeff * (v->lp_form1 - v->lp_form2);

    float air_atten = lerpf(1.0f, 0.34f, v->dist * (0.45f + 0.55f * space));
    float air_cut = lerpf(7200.0f, 1350.0f, v->dist * (0.4f + 0.6f * space));
    float air_coeff = clampf(BIRD_TWO_PI * air_cut * inv_sr, 0.02f, 0.90f);
    v->lp_air += air_coeff * (v->lp_form2 - v->lp_air);

    return v->lp_air * v->cur_amp * air_atten * 1.18f;
}

static synaps_dsp_status_t bird_reset_internal(synaps_dsp_instance_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed;
    inst->override_profile = -1;
    inst->note_pitch_mul = 1.0f;

    inst->master_pause_sec = 0.05f;
    inst->reply_pending = 0;
    inst->reply_delay_sec = 0.0f;
    inst->reply_profile = PROF_BLACKBIRD_THRUSH;
    inst->reply_pan = 0.75f;

    inst->dly_idx = 0u;
    inst->lp_echo_l = 0.0f;
    inst->lp_echo_r = 0.0f;
    inst->lp_far_l  = 0.0f;
    inst->lp_far_r  = 0.0f;
    inst->lp_out_l  = 0.0f;
    inst->lp_out_r  = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t v = 0u; v < BIRD_VOICES; ++v) {
        memset(&inst->voices[v], 0, sizeof(bird_voice_t));
        inst->voices[v].pan_center = 0.5f;
        inst->voices[v].pan_l = 0.70710678f;
        inst->voices[v].pan_r = 0.70710678f;
        inst->voices[v].cur_f0 = 1200.0f;
        inst->voices[v].cur_fcut = 2400.0f;
        inst->voices[v].ph_left  = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
        inst->voices[v].ph_right = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
        inst->voices[v].ph_harm2 = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
        inst->voices[v].ph_harm3 = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
        inst->voices[v].ph_fm    = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
        inst->voices[v].ph_vib   = wrap_two_pi(rand01(inst) * BIRD_TWO_PI);
    }

    start_bird_phrase(inst, &inst->voices[0], 0, 0,
                      inst->smooth[PARAM_BASE_HZ],
                      inst->smooth[PARAM_SPECIES],
                      inst->smooth[PARAM_RATE],
                      inst->smooth[PARAM_CONTOUR],
                      inst->smooth[PARAM_TRILL],
                      inst->smooth[PARAM_SYRINX_FM],
                      inst->smooth[PARAM_SYRINX_NL],
                      inst->smooth[PARAM_FORMANT],
                      inst->smooth[PARAM_BREATH],
                      inst->smooth[PARAM_DIALOG],
                      inst->smooth[PARAM_STEREO_W],
                      inst->smooth[PARAM_SPACE]);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bird_create(double sample_rate,
                                     uint32_t max_block_frames,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sample_rate = sample_rate;
    inst->max_block_frames = max_block_frames;

    uint32_t cap = (uint32_t)(sample_rate * (double)BIRD_MAX_DELAY) + 64u;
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
        inst->params[i] = g_bird_params[i].default_val;
    }
    bird_reset_internal(inst, 1337ULL);
    *out_instance = inst;
    return SYNAPS_DSP_OK;
}

static void bird_destroy(synaps_dsp_instance_t* instance) {
    if (!instance) return;
    free(instance->dly_l);
    free(instance->dly_r);
    free(instance);
}

static synaps_dsp_status_t bird_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    return bird_reset_internal(instance, seed);
}

static synaps_dsp_status_t bird_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_frames) {
    if (!instance || !(sample_rate > 0.0) || max_block_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    uint32_t cap = (uint32_t)(sample_rate * (double)BIRD_MAX_DELAY) + 64u;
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
    return bird_reset_internal(instance, instance->seed);
}

static void bird_get_io_spec(const synaps_dsp_instance_t* instance,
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

static uint32_t bird_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t bird_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_bird_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t bird_set_param(synaps_dsp_instance_t* instance,
                                        uint32_t index,
                                        float value) {
    if (!instance || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    const synaps_dsp_param_info_t* info = &g_bird_params[index];
    instance->params[index] = clampf(value, info->min_val, info->max_val);
    if (index == PARAM_SPECIES) {
        instance->override_profile = -1;
    }
    return SYNAPS_DSP_OK;
}

static float bird_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return instance->params[index];
}

static int find_free_voice(synaps_dsp_instance_t* inst, int preferred_layer) {
    if (preferred_layer >= 0 && preferred_layer < (int)BIRD_VOICES) {
        if (!voice_is_busy(&inst->voices[preferred_layer])) return preferred_layer;
    }
    for (uint32_t v = 0u; v < BIRD_VOICES; ++v) {
        if (!voice_is_busy(&inst->voices[v])) return (int)v;
    }
    return 0;
}

static void bird_handle_event(synaps_dsp_instance_t* inst,
                             const synaps_dsp_event_t* ev,
                             float base_hz,
                             float species_param,
                             float rate,
                             float contour,
                             float trill,
                             float syrinx_fm,
                             float syrinx_nl,
                             float formant,
                             float breath,
                             float dialog,
                             float stereo_w,
                             float space) {
    if (!ev) return;
    if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON) {
        if (ev->data1 > 0 && ev->data1 < 128) {
            float semitones = (float)(ev->data1 - 60);
            inst->note_pitch_mul = clampf(powf(2.0f, semitones / 12.0f), 0.25f, 4.0f);
            int p_idx = ev->data1 % 10;
            inst->override_profile = (p_idx == 0) ? -1 : p_idx;
        }
        if (ev->data2 != 0) {
            int slot = find_free_voice(inst, 0);
            start_bird_phrase(inst, &inst->voices[slot], 0, 0,
                              base_hz, species_param, rate, contour, trill,
                              syrinx_fm, syrinx_nl, formant, breath, dialog, stereo_w, space);
        }
    } else if (ev->type == SYNAPS_DSP_EVENT_GATE) {
        if (ev->value > 0.5f || ev->data1 != 0) {
            int slot = find_free_voice(inst, 0);
            start_bird_phrase(inst, &inst->voices[slot], 0, 0,
                              base_hz, species_param, rate, contour, trill,
                              syrinx_fm, syrinx_nl, formant, breath, dialog, stereo_w, space);
        }
    } else if (ev->type == SYNAPS_DSP_EVENT_CC) {
        float norm = clampf(ev->value, 0.0f, 1.0f);
        if (ev->data1 == 1) {
            inst->params[PARAM_FORMANT] = norm;
        } else if (ev->data1 == 74) {
            inst->params[PARAM_BASE_HZ] = lerpf(g_bird_params[PARAM_BASE_HZ].min_val,
                                                g_bird_params[PARAM_BASE_HZ].max_val,
                                                norm);
        } else if (ev->data1 == 20) {
            inst->override_profile = -1;
            inst->params[PARAM_SPECIES] = floorf(norm * 10.49f);
        }
    }
}

static synaps_dsp_status_t bird_process(synaps_dsp_instance_t* instance,
                                      const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_coeff = clampf(BIRD_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float dc_r = expf(-BIRD_TWO_PI * 20.0f * inv_sr);

    uint32_t ev_idx = 0u;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            instance->smooth[p] += (instance->params[p] - instance->smooth[p]) * smooth_coeff;
        }

        float m0 = (ctx->mod_in && ctx->mod_in[0]) ? clampf(ctx->mod_in[0][i], -1.5f, 1.5f) : 0.0f;
        float m1 = (ctx->mod_in && ctx->mod_in[1]) ? clampf(ctx->mod_in[1][i], -1.5f, 1.5f) : 0.0f;
        float m2 = (ctx->mod_in && ctx->mod_in[2]) ? clampf(ctx->mod_in[2][i], -1.5f, 1.5f) : 0.0f;
        float m3 = (ctx->mod_in && ctx->mod_in[3]) ? clampf(ctx->mod_in[3][i], -1.5f, 1.5f) : 0.0f;

        float base_hz   = clampf(instance->smooth[PARAM_BASE_HZ] * powf(2.0f, m0 * 0.55f) * instance->note_pitch_mul,
                                 36.0f, 360.0f);
        float species_p = clampf(instance->smooth[PARAM_SPECIES], 0.0f, 10.0f);
        float rate      = clampf(instance->smooth[PARAM_RATE]      + 0.35f * m1, 0.0f, 1.0f);
        float contour   = clampf(instance->smooth[PARAM_CONTOUR]   + 0.25f * m1, 0.0f, 1.0f);
        float trill     = clampf(instance->smooth[PARAM_TRILL]     + 0.30f * m2, 0.0f, 1.0f);
        float syrinx_fm = clampf(instance->smooth[PARAM_SYRINX_FM] + 0.25f * m2, 0.0f, 1.0f);
        float syrinx_nl = clampf(instance->smooth[PARAM_SYRINX_NL] + 0.25f * m2, 0.0f, 1.0f);
        float formant   = clampf(instance->smooth[PARAM_FORMANT]   + 0.35f * m2, 0.0f, 1.0f);
        float breath    = clampf(instance->smooth[PARAM_BREATH]    + 0.20f * m1, 0.0f, 1.0f);
        float dialog    = clampf(instance->smooth[PARAM_DIALOG]    + 0.20f * m3, 0.0f, 1.0f);
        float stereo_w  = clampf(instance->smooth[PARAM_STEREO_W]  + 0.25f * m3, 0.0f, 1.0f);
        float space     = clampf(instance->smooth[PARAM_SPACE]     + 0.35f * m3, 0.0f, 1.0f);
        float level     = clampf(instance->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= i) {
            bird_handle_event(instance, &ctx->events[ev_idx],
                              base_hz, species_p, rate, contour, trill,
                              syrinx_fm, syrinx_nl, formant, breath, dialog, stereo_w, space);
            ev_idx++;
        }

        if (instance->reply_pending) {
            instance->reply_delay_sec -= inv_sr;
            if (instance->reply_delay_sec <= 0.0f) {
                instance->reply_pending = 0;
                int slot = find_free_voice(instance, 3);
                start_bird_phrase(instance, &instance->voices[slot], 3, 1,
                                  base_hz, species_p, rate, contour, trill,
                                  syrinx_fm, syrinx_nl, formant, breath, dialog, stereo_w, space);
            }
        }

        instance->master_pause_sec -= inv_sr;
        if (instance->master_pause_sec <= 0.0f) {
            int busy_count = 0;
            for (uint32_t v = 0u; v < BIRD_VOICES; ++v) {
                if (voice_is_busy(&instance->voices[v])) busy_count++;
            }
            if (busy_count < 3) {
                int layer = (busy_count == 0) ? 0 : ((busy_count == 1) ? 1 : 2);
                int slot = find_free_voice(instance, layer);
                start_bird_phrase(instance, &instance->voices[slot], layer, 0,
                                  base_hz, species_p, rate, contour, trill,
                                  syrinx_fm, syrinx_nl, formant, breath, dialog, stereo_w, space);
            }
            float base_gap = lerpf(1.45f, 0.22f, rate) * rand_range(instance, 0.45f, 1.45f);
            instance->master_pause_sec = clampf(base_gap, 0.08f, 3.8f);
        }

        float dry_l = 0.0f;
        float dry_r = 0.0f;

        for (uint32_t v_idx = 0u; v_idx < BIRD_VOICES; ++v_idx) {
            bird_voice_t* v = &instance->voices[v_idx];
            if (v->active) {
                if (v->syl_elapsed < v->syl_dur) {
                    v->syl_elapsed += inv_sr;
                    if (v->syl_elapsed >= v->syl_dur) {
                        v->syl_elapsed = v->syl_dur;
                        if (v->syllables_left <= 0 && v->is_cuckoo_second == 0) {
                            v->active = 0;
                        }
                    }
                } else if (v->syllables_left > 0 || v->is_cuckoo_second != 0) {
                    v->gap_timer -= inv_sr;
                    if (v->gap_timer <= 0.0f) {
                        if (v->syllables_left > 0) v->syllables_left -= 1;
                        generate_syllable(instance, v, base_hz, rate, contour, trill,
                                          syrinx_fm, syrinx_nl, formant, breath, space);
                    }
                } else {
                    v->active = 0;
                }
            }

            float s = render_bird_voice(v, inv_sr, syrinx_nl, formant, breath, space);
            dry_l += s * v->pan_l;
            dry_r += s * v->pan_r;
        }

        uint32_t d_near = (uint32_t)clampf((float)sr * (0.07f + 0.24f * space), 48.0f, (float)(cap - 16u));
        uint32_t d_far  = (uint32_t)clampf((float)sr * (0.28f + 0.78f * space), 96.0f, (float)(cap - 16u));

        float tap_n_l = instance->dly_l[(instance->dly_idx + cap - d_near) % cap];
        float tap_n_r = instance->dly_r[(instance->dly_idx + cap - d_near) % cap];
        float tap_f_l = instance->dly_l[(instance->dly_idx + cap - d_far)  % cap];
        float tap_f_r = instance->dly_r[(instance->dly_idx + cap - d_far)  % cap];

        float echo_a = clampf(BIRD_TWO_PI * (1400.0f + 2200.0f * formant) * inv_sr, 0.02f, 0.60f);
        instance->lp_echo_l += echo_a * (tap_n_l - instance->lp_echo_l);
        instance->lp_echo_r += echo_a * (tap_n_r - instance->lp_echo_r);

        float far_a = clampf(BIRD_TWO_PI * (850.0f + 1300.0f * formant) * inv_sr, 0.015f, 0.45f);
        instance->lp_far_l += far_a * (tap_f_l - instance->lp_far_l);
        instance->lp_far_r += far_a * (tap_f_r - instance->lp_far_r);

        float echo_l = instance->lp_echo_l * 0.58f + instance->lp_far_l * 0.42f;
        float echo_r = instance->lp_echo_r * 0.58f + instance->lp_far_r * 0.42f;

        float fb  = clampf(0.14f + 0.44f * space, 0.06f, 0.64f);
        float wet = clampf(0.12f + 0.46f * space, 0.05f, 0.60f);

        instance->dly_l[instance->dly_idx] = soft_clip(dry_l * 0.75f + echo_r * fb, 0.90f);
        instance->dly_r[instance->dly_idx] = soft_clip(dry_r * 0.75f + echo_l * fb, 0.90f);
        instance->dly_idx = (instance->dly_idx + 1u) % cap;

        float mix_l = dry_l * (1.0f - 0.12f * wet) + echo_l * wet;
        float mix_r = dry_r * (1.0f - 0.12f * wet) + echo_r * wet;

        float width = clampf(0.25f + 0.75f * stereo_w, 0.25f, 1.0f);
        float mid  = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * width;
        float w_l = mid + side;
        float w_r = mid - side;

        float post_a = clampf(BIRD_TWO_PI * (3400.0f + 4600.0f * formant) * inv_sr, 0.05f, 0.92f);
        instance->lp_out_l += post_a * (w_l - instance->lp_out_l);
        instance->lp_out_r += post_a * (w_r - instance->lp_out_r);

        float dc_l = instance->lp_out_l - instance->dc_x_l + dc_r * instance->dc_y_l;
        instance->dc_x_l = instance->lp_out_l;
        instance->dc_y_l = dc_l;

        float dc_r_val = instance->lp_out_r - instance->dc_x_r + dc_r * instance->dc_y_r;
        instance->dc_x_r = instance->lp_out_r;
        instance->dc_y_r = dc_r_val;

        float gain = (level <= 0.01f) ? 0.0f : clampf(powf(level, 0.72f) * 1.25f, 0.0f, 1.35f);
        out_l[i] = soft_clip(dc_l * gain, 0.92f);
        out_r[i] = soft_clip(dc_r_val * gain, 0.92f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_bird_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bird_create,
    bird_destroy,
    bird_reset,
    bird_set_sample_rate,
    bird_get_io_spec,
    bird_get_param_count,
    bird_get_param_info,
    bird_set_param,
    bird_get_param,
    bird_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_bird_api;
}
