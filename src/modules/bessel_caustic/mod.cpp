#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {

enum CausticMode : uint32_t {
    MODE_CAUSTIC = 0u,
    MODE_DUB_CHORD = 1u,
    MODE_PHASE_LENS = 2u,
    MODE_SUB_DRIFT = 3u,
    MODE_COUNT = 4u
};

constexpr uint32_t CAUSTIC_PARAM_COUNT = 6u;
constexpr double kTwoPi = 6.28318530717958647692;

static inline double clampd(double x, double lo, double hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float clampf(float x, float lo, float hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

// Kompakte J0/J1/J2-Naeherung fuer Bessel-Seitenbaender ohne Harshness
static inline double bessel_j0(double x) {
    const double ax = std::fabs(x);
    if (ax < 3.0) {
        const double t = x / 3.0;
        const double t2 = t * t;
        return 1.0 - 2.2499997 * t2 + 1.2656208 * t2 * t2 - 0.3163866 * t2 * t2 * t2;
    }
    const double inv = 3.0 / ax;
    return std::sqrt(inv) * (0.79788456 - 0.00000156 * inv) * std::cos(ax - 0.78539816);
}

static inline double bessel_j1(double x) {
    const double ax = std::fabs(x);
    const double sgn = (x < 0.0) ? -1.0 : 1.0;
    if (ax < 3.0) {
        const double t = x / 3.0;
        const double t2 = t * t;
        return sgn * ax * (0.5 - 0.56249985 * t2 + 0.21093573 * t2 * t2 - 0.03954289 * t2 * t2 * t2);
    }
    const double inv = 3.0 / ax;
    return sgn * std::sqrt(inv) * (0.79788456 + 0.00000156 * inv) * std::cos(ax - 2.35619449);
}

struct ParamSpec {
    const char* id;
    const char* name;
    float min_v;
    float max_v;
    float default_v;
};

constexpr ParamSpec kParams[CAUSTIC_PARAM_COUNT] = {
    {"freq",         "Freq (Hz)",     36.0f, 1400.0f, 220.0f},
    {"coupling",     "Coupling",       0.0f,    1.0f,   0.50f},
    {"space",        "Space",          0.0f,    1.0f,   0.45f},
    {"lfo_hz",       "LFO Rate (Hz)", 0.01f,    8.0f,   0.12f},
    {"stereo_width", "Stereo Width",   0.0f,    1.5f,   0.85f},
    {"mode",         "Mode",           0.0f,    3.0f,   0.00f},
};

} // namespace

struct caustic_state {
    double sr = 48000.0;

    double freq_hz = 220.0;
    double coupling = 0.50;
    double space = 0.45;
    double lfo_hz = 0.12;
    double stereo_width = 0.85;
    uint32_t mode = MODE_CAUSTIC;

    double phase_l = 0.0;
    double phase_r = 0.0;
    double lfo_phase = 0.0;
    double lp_l = 0.0;
    double lp_r = 0.0;
    double env = 0.0;
    uint64_t tick = 0;

    double d_l[4096]{};
    double d_r[4096]{};
    int d_idx = 0;

    float dc_xl = 0.0f, dc_yl = 0.0f;
    float dc_xr = 0.0f, dc_yr = 0.0f;
};

static inline double dc_block(double x, float& x1, float& y1, double pole) {
    const double y = x - static_cast<double>(x1) + pole * static_cast<double>(y1);
    x1 = static_cast<float>(x);
    y1 = static_cast<float>(y);
    return y;
}

extern "C" {

void* synaps_mod_create(double sample_rate) {
    auto* s = new caustic_state();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* p) {
    delete static_cast<caustic_state*>(p);
}

void synaps_mod_reset_state(caustic_state* s, uint64_t seed) {
    if (!s) return;
    const double seed_frac = static_cast<double>((seed ^ (seed >> 17)) & 1023u) / 1024.0;
    s->phase_l = seed_frac * kTwoPi;
    s->phase_r = std::fmod(s->phase_l + 0.37, kTwoPi);
    s->lfo_phase = seed_frac * kTwoPi;
    s->lp_l = 0.0;
    s->lp_r = 0.0;
    s->env = 0.0;
    s->tick = 0;
    s->d_idx = 0;
    std::memset(s->d_l, 0, sizeof(s->d_l));
    std::memset(s->d_r, 0, sizeof(s->d_r));
    s->dc_xl = s->dc_yl = s->dc_xr = s->dc_yr = 0.0f;
}

void synaps_mod_set_param(void* p, const char* k, float v) {
    auto* s = static_cast<caustic_state*>(p);
    if (!s || !k || !std::isfinite(v)) return;
    const double dv = static_cast<double>(v);

    if (std::strcmp(k, "freq") == 0 || std::strcmp(k, "pitch") == 0) {
        // Akzeptiert sowohl Hz (z.B. 165.0, 350.62) als auch normierte Werte [0..1]
        if (dv > 16.0) {
            s->freq_hz = clampd(dv, 36.0, 1400.0);
        } else {
            const double n = clampd(dv, 0.0, 1.0);
            s->freq_hz = 36.0 * std::pow(1400.0 / 36.0, n);
        }
    } else if (std::strcmp(k, "coupling") == 0 || std::strcmp(k, "spread") == 0) {
        s->coupling = clampd(dv, 0.0, 1.0);
    } else if (std::strcmp(k, "space") == 0 || std::strcmp(k, "mix") == 0) {
        s->space = clampd(dv, 0.0, 1.0);
    } else if (std::strcmp(k, "lfo_hz") == 0 || std::strcmp(k, "rate") == 0) {
        if (dv > 2.0) {
            s->lfo_hz = clampd(dv, 0.01, 8.0);
        } else {
            const double n = clampd(dv, 0.0, 1.0);
            s->lfo_hz = 0.01 + n * 1.99;
        }
    } else if (std::strcmp(k, "stereo_width") == 0 || std::strcmp(k, "width") == 0) {
        s->stereo_width = clampd(dv, 0.0, 1.5);
    } else if (std::strcmp(k, "mode") == 0) {
        if (dv <= 1.0 && (s->mode == 0u || dv < 0.0)) {
            s->mode = static_cast<uint32_t>(clampd(dv, 0.0, 0.9999) * MODE_COUNT) % MODE_COUNT;
        } else {
            s->mode = static_cast<uint32_t>(clampd(std::round(dv), 0.0, MODE_COUNT - 1.0));
        }
    }
}

void synaps_mod_process_stereo(void* p, float* l, float* r, int n) {
    auto* s = static_cast<caustic_state*>(p);
    if (!s || !l || !r || n <= 0) return;

    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double base_f = clampd(s->freq_hz, 36.0, sr * 0.25);
    const double cpl = clampd(s->coupling, 0.0, 1.0);
    const double wet = clampd(s->space, 0.0, 1.0);
    const double lfo_rate = clampd(s->lfo_hz, 0.01, 8.0);
    const double width = clampd(s->stereo_width, 0.0, 1.5);

    const double dc_pole = std::exp(-kTwoPi * 20.0 / sr);
    const double env_step = 1.0 - std::exp(-kTwoPi * 12.0 / sr);
    const double lp_hz = 260.0 + 2800.0 * (0.25 + 0.75 * wet) * (1.0 - 0.35 * cpl);
    const double lp_a = 1.0 - std::exp(-kTwoPi * lp_hz / sr);

    const int tap_l = (4096 - (211 + static_cast<int>(wet * 1300.0))) & 4095;
    const int tap_r = (4096 - (547 + static_cast<int>(wet * 1850.0))) & 4095;

    for (int i = 0; i < n; ++i) {
        s->env += env_step * (1.0 - s->env);

        const double lfo = std::sin(s->lfo_phase);
        const double lfo_q = std::cos(s->lfo_phase);
        s->lfo_phase += kTwoPi * lfo_rate / sr;
        if (s->lfo_phase >= kTwoPi) s->lfo_phase -= kTwoPi;

        const double detune = 0.0025 + 0.012 * cpl;
        const double f_l = base_f * (1.0 - detune * (0.5 + 0.5 * lfo));
        const double f_r = base_f * (1.0 + detune * (0.5 + 0.5 * lfo_q));

        s->phase_l += kTwoPi * f_l / sr;
        s->phase_r += kTwoPi * f_r / sr;
        if (s->phase_l >= kTwoPi) s->phase_l -= kTwoPi;
        if (s->phase_r >= kTwoPi) s->phase_r -= kTwoPi;

        const double idx_l = 0.35 + (1.4 + 3.2 * cpl) * (0.5 + 0.5 * lfo);
        const double idx_r = 0.35 + (1.4 + 3.2 * cpl) * (0.5 + 0.5 * lfo_q);

        double raw_l = 0.0;
        double raw_r = 0.0;

        switch (s->mode) {
            case MODE_DUB_CHORD: {
                // Minor-9/Dub-Schwebung mit weichem Bessel-Schimmer
                const double c1_l = std::sin(s->phase_l) + 0.45 * std::sin(s->phase_l * 1.1892) + 0.30 * std::sin(s->phase_l * 1.4983);
                const double c1_r = std::sin(s->phase_r) + 0.45 * std::sin(s->phase_r * 1.2599) + 0.30 * std::sin(s->phase_r * 1.7818);
                raw_l = bessel_j0(idx_l * 0.6) * c1_l + 0.35 * bessel_j1(idx_l) * std::sin(2.0 * s->phase_l + lfo);
                raw_r = bessel_j0(idx_r * 0.6) * c1_r + 0.35 * bessel_j1(idx_r) * std::sin(2.0 * s->phase_r - lfo_q);
                break;
            }
            case MODE_PHASE_LENS: {
                const double mod_l = std::sin(s->phase_l * 1.5 + 0.6 * lfo);
                const double mod_r = std::sin(s->phase_r * 1.5 - 0.6 * lfo_q);
                raw_l = std::sin(s->phase_l + idx_l * mod_l) * (0.65 + 0.35 * bessel_j0(idx_l));
                raw_r = std::sin(s->phase_r + idx_r * mod_r) * (0.65 + 0.35 * bessel_j0(idx_r));
                break;
            }
            case MODE_SUB_DRIFT: {
                const double sub = 0.5 * std::sin(0.5 * s->phase_l) + 0.5 * std::sin(0.5 * s->phase_r);
                raw_l = 0.65 * sub + 0.35 * bessel_j1(idx_l * 0.8) * std::sin(s->phase_l);
                raw_r = 0.65 * sub + 0.35 * bessel_j1(idx_r * 0.8) * std::sin(s->phase_r);
                break;
            }
            case MODE_CAUSTIC:
            default: {
                const double j0l = bessel_j0(idx_l);
                const double j1l = bessel_j1(idx_l);
                const double j0r = bessel_j0(idx_r);
                const double j1r = bessel_j1(idx_r);
                raw_l = j0l * std::sin(s->phase_l) + j1l * std::sin(2.0 * s->phase_l + lfo);
                raw_r = j0r * std::sin(s->phase_r) + j1r * std::sin(2.0 * s->phase_r - lfo_q);
                break;
            }
        }

        // Stereo-Feedback-Kaustik (gedaempft, ohne Runaway)
        const int rl = (s->d_idx + tap_l) & 4095;
        const int rr = (s->d_idx + tap_r) & 4095;
        const double dl = s->d_l[rl];
        const double dr = s->d_r[rr];
        const double fb = 0.14 + 0.28 * wet;
        s->d_l[s->d_idx] = std::tanh(raw_l * 0.7 + dr * fb);
        s->d_r[s->d_idx] = std::tanh(raw_r * 0.7 + dl * fb);
        s->d_idx = (s->d_idx + 1) & 4095;

        const double wl = (1.0 - wet) * raw_l + wet * (0.55 * raw_l + 0.45 * dl);
        const double wr = (1.0 - wet) * raw_r + wet * (0.55 * raw_r + 0.45 * dr);

        // M/S-Verbreiterung mit Mono-Sicherheit
        const double mid = 0.5 * (wl + wr);
        const double side = 0.5 * (wl - wr) * width;
        double out_l = std::tanh((mid + side) * 1.15) * s->env * 0.55;
        double out_r = std::tanh((mid - side) * 1.15) * s->env * 0.55;

        s->lp_l += lp_a * (out_l - s->lp_l);
        s->lp_r += lp_a * (out_r - s->lp_r);
        out_l = 0.75 * s->lp_l + 0.25 * out_l;
        out_r = 0.75 * s->lp_r + 0.25 * out_r;

        out_l = dc_block(out_l, s->dc_xl, s->dc_yl, dc_pole);
        out_r = dc_block(out_r, s->dc_xr, s->dc_yr, dc_pole);

        l[i] = clampf(static_cast<float>(std::isfinite(out_l) ? out_l : 0.0), -0.98f, 0.98f);
        r[i] = clampf(static_cast<float>(std::isfinite(out_r) ? out_r : 0.0), -0.98f, 0.98f);
        s->tick++;
    }
}

} // extern "C"

/* W5_ABI_ADAPTER */

struct synaps_dsp_instance {
    caustic_state* st;
    double sr;
    uint32_t max_block;
    float params[CAUSTIC_PARAM_COUNT];
};

static void apply_w5_params(synaps_dsp_instance* inst) {
    if (!inst || !inst->st) return;
    for (uint32_t i = 0; i < CAUSTIC_PARAM_COUNT; ++i) {
        synaps_mod_set_param(inst->st, kParams[i].id, inst->params[i]);
    }
}

extern "C" {

static uint32_t w5_param_count(const synaps_dsp_instance_t*) {
    return CAUSTIC_PARAM_COUNT;
}

static synaps_dsp_status_t w5_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* info) {
    if (!info || idx >= CAUSTIC_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(info, 0, sizeof(*info));
    std::snprintf(info->id, sizeof(info->id), "%s", kParams[idx].id);
    std::snprintf(info->name, sizeof(info->name), "%s", kParams[idx].name);
    info->min_val = kParams[idx].min_v;
    info->max_val = kParams[idx].max_v;
    info->default_val = kParams[idx].default_v;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float value) {
    if (!inst || idx >= CAUSTIC_PARAM_COUNT || !std::isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float clamped = clampf(value, kParams[idx].min_v, kParams[idx].max_v);
    inst->params[idx] = clamped;
    apply_w5_params(inst);
    return SYNAPS_DSP_OK;
}

static float w5_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    if (!inst || idx >= CAUSTIC_PARAM_COUNT) return 0.0f;
    return inst->params[idx];
}

static synaps_dsp_status_t w5_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst || !inst->st) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_mod_reset_state(inst->st, seed);
    apply_w5_params(inst);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !inst->st || !ctx || !ctx->audio_out || !ctx->audio_out[0]) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n = static_cast<int>(ctx->num_frames);
    if (n <= 0) return SYNAPS_DSP_OK;
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1]) ? ctx->audio_out[1] : l;
    synaps_mod_process_stereo(inst->st, l, r, n);
    return SYNAPS_DSP_OK;
}

static void w5_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    synaps_mod_destroy(inst->st);
    delete inst;
}

static synaps_dsp_status_t w5_create(double sample_rate, uint32_t max_block, synaps_dsp_instance_t** out_inst) {
    if (!out_inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    const double sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    auto* inst = new synaps_dsp_instance();
    inst->sr = sr;
    inst->max_block = (max_block > 0u) ? max_block : 4096u;
    for (uint32_t i = 0; i < CAUSTIC_PARAM_COUNT; ++i) {
        inst->params[i] = kParams[i].default_v;
    }
    inst->st = static_cast<caustic_state*>(synaps_mod_create(sr));
    synaps_mod_reset_state(inst->st, 0xCA4571CULL);
    apply_w5_params(inst);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t w5_set_sample_rate(synaps_dsp_instance_t* inst, double sample_rate, uint32_t max_block) {
    if (!inst || !inst->st || sample_rate <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sample_rate;
    if (max_block > 0u) inst->max_block = max_block;
    inst->st->sr = sample_rate;
    return SYNAPS_DSP_OK;
}

static void w5_get_io_spec(const synaps_dsp_instance_t*, synaps_dsp_io_spec_t* spec) {
    if (!spec) return;
    std::memset(spec, 0, sizeof(*spec));
    spec->audio_inputs = 0u;
    spec->audio_outputs = 2u;
    spec->mod_inputs = 0u;
}

static const synaps_dsp_api_t kApi = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    w5_create,
    w5_destroy,
    w5_reset,
    w5_set_sample_rate,
    w5_get_io_spec,
    w5_param_count,
    w5_param_info,
    w5_set_param,
    w5_get_param,
    w5_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &kApi;
}

} // extern "C"
