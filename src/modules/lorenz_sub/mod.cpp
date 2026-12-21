#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"

struct synaps_dsp_instance {
    double sr = 48000.0;
    uint32_t max_block = 4096;
    double freq = 55.000;
    double coupling = 0.300;
    double space = 0.180;
    double phase_l = 0.0;
    double phase_r = 0.0;
    double lfo_a = 0.0;
    double lfo_b = 0.0;
    double lp_l = 0.0;
    double lp_r = 0.0;
    double d_l[4096]{};
    double d_r[4096]{};
    int idx = 0;
    uint32_t rng = 0x9E3779B9u;
    uint32_t tick = 0;
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
    synaps::dsp::DcBlocker dc2_l;
    synaps::dsp::DcBlocker dc2_r;
};

static inline float rnd(synaps_dsp_instance* s) {
    uint32_t x = s->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

extern "C" {

void* synaps_mod_create(double sample_rate) {
    auto* s = new synaps_dsp_instance();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    s->dc_l.set_cutoff_hz(40.0f, s->sr);
    s->dc_r.set_cutoff_hz(40.0f, s->sr);
    s->dc_l.reset();
    s->dc_r.reset();
    s->dc2_l.set_cutoff_hz(60.0f, s->sr);
    s->dc2_r.set_cutoff_hz(60.0f, s->sr);
    s->dc2_l.reset();
    s->dc2_r.reset();
    return s;
}

void synaps_mod_destroy(void* p) {
    delete static_cast<synaps_dsp_instance*>(p);
}

void synaps_mod_set_param(void* p, const char* k, float v) {
    auto* s = static_cast<synaps_dsp_instance*>(p);
    if (!s || !k || !std::isfinite(v)) return;
    double dv = std::fmax(0.0, std::fmin(1.0, static_cast<double>(v)));
    if (std::strcmp(k, "coupling") == 0 || std::strcmp(k, "spread") == 0 || std::strcmp(k, "rate") == 0) {
        s->coupling = 0.05 + 0.95 * dv;
    } else if (std::strcmp(k, "space") == 0 || std::strcmp(k, "mix") == 0) {
        s->space = dv;
    } else if (std::strcmp(k, "freq") == 0 || std::strcmp(k, "pitch") == 0 || std::strcmp(k, "cutoff") == 0) {
        s->freq = 28.0 + dv * 3800.0;
    }
}

void synaps_mod_process_stereo(void* p, float* l, float* r, int n) {
    synaps::dsp::ScopedFtzdaz ftzdaz_guard;
    auto* s = static_cast<synaps_dsp_instance*>(p);
    if (!s || !l || !r || n <= 0) return;
    const double two_pi = 6.283185307179586;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double base_f = std::fmax(20.0, std::fmin(sr * 0.42, s->freq));
    const double k_cpl = std::fmax(0.02, std::fmin(1.5, s->coupling));
    const double wet = std::fmax(0.0, std::fmin(1.0, s->space));

    for (int i = 0; i < n; ++i) {
        s->lfo_a += two_pi * (0.11 + 0.4 * k_cpl) / sr;
        s->lfo_b += two_pi * 0.053 / sr;
        const double nrm = static_cast<double>(rnd(s));
        double dl = 0.0, dr = 0.0;

        if (std::strcmp("sub", "osc") == 0) {
            double mean = 0.5 * (std::sin(s->phase_l) + std::sin(s->phase_r));
            s->phase_l += two_pi * base_f * (1.0 + k_cpl * 0.08 * std::sin(s->phase_r - s->phase_l)) / sr;
            s->phase_r += two_pi * base_f * 1.007 * (1.0 + k_cpl * 0.08 * std::sin(s->phase_l - s->phase_r)) / sr;
            dl = std::tanh(1.6 * (std::sin(s->phase_l) + 0.35 * mean));
            dr = std::tanh(1.6 * (std::sin(s->phase_r) - 0.35 * mean));
        } else if (std::strcmp("sub", "vort") == 0) {
            double swirl = std::sin(s->lfo_a) * std::cos(s->lfo_b);
            s->phase_l += two_pi * base_f * (1.0 + 0.22 * swirl) / sr;
            s->phase_r += two_pi * base_f * (1.0 - 0.19 * swirl) / sr;
            dl = std::sin(s->phase_l + 0.9 * std::sin(s->phase_r));
            dr = std::cos(s->phase_r + 0.9 * std::sin(s->phase_l));
        } else if (std::strcmp("sub", "dub") == 0) {
            s->phase_l += two_pi * base_f / sr;
            s->phase_r += two_pi * base_f * 1.1892 / sr;
            double ch_l = 0.5 * std::sin(s->phase_l) + 0.3 * std::sin(s->phase_l * 1.498) + 0.2 * std::sin(s->phase_l * 2.0);
            double ch_r = 0.5 * std::sin(s->phase_r) + 0.3 * std::sin(s->phase_r * 1.259) + 0.2 * std::sin(s->phase_r * 1.5);
            dl = std::tanh(1.8 * ch_l);
            dr = std::tanh(1.8 * ch_r);
        } else if (std::strcmp("sub", "sub") == 0) {
            s->phase_l += two_pi * (base_f * 0.5) / sr;
            s->phase_r = s->phase_l;
            double sub = std::sin(s->phase_l) + 0.25 * std::sin(2.0 * s->phase_l);
            dl = dr = std::tanh((1.2 + 2.5 * k_cpl) * sub);
        } else if (std::strcmp("sub", "comb") == 0) {
            int step = static_cast<int>(16 + k_cpl * 240);
            int t1 = (s->idx + 4096 - step) & 4095;
            int t2 = (s->idx + 4096 - ((step * 3) / 2)) & 4095;
            double imp = ((s->tick++ % 2400) == 0) ? 1.4 : 0.12 * nrm;
            dl = std::tanh(imp + 0.78 * s->d_l[t1]);
            dr = std::tanh(imp * 0.85 + 0.78 * s->d_r[t2]);
        } else if (std::strcmp("sub", "fm") == 0) {
            double idx_fm = 0.6 + 4.5 * k_cpl * (0.5 + 0.5 * std::sin(s->lfo_a));
            s->phase_l += two_pi * base_f / sr;
            s->phase_r += two_pi * base_f * 1.004 / sr;
            dl = std::sin(s->phase_l + idx_fm * std::sin(s->phase_l * 1.414));
            dr = std::sin(s->phase_r + idx_fm * std::sin(s->phase_r * 1.732));
        } else if (std::strcmp("sub", "cav") == 0) {
            double sch = 0.5 + 0.5 * std::sin(two_pi * 7.83 * (s->tick++ / sr));
            s->phase_l += two_pi * base_f * (0.96 + 0.08 * sch) / sr;
            s->phase_r += two_pi * base_f * 1.012 / sr;
            dl = 0.6 * std::sin(s->phase_l) + 0.4 * nrm * sch;
            dr = 0.6 * std::sin(s->phase_r) + 0.4 * nrm * (1.0 - sch);
        } else if (std::strcmp("sub", "shp") == 0) {
            double glide = std::fmod(s->lfo_b * 0.15, 1.0);
            double f_s = base_f * std::pow(2.0, glide * 2.0);
            s->phase_l += two_pi * f_s / sr;
            s->phase_r = s->phase_l + 1.57079632679;
            dl = std::sin(s->phase_l) + 0.5 * std::sin(0.5 * s->phase_l);
            dr = std::sin(s->phase_r) + 0.5 * std::cos(0.5 * s->phase_r);
        } else if (std::strcmp("sub", "clk") == 0) {
            uint32_t period = static_cast<uint32_t>(std::max(120.0, sr / (4.0 + 36.0 * k_cpl)));
            double gate = ((s->tick++ % period) < 160) ? 1.0 : 0.0;
            s->phase_l += two_pi * (base_f * 2.5) / sr;
            dl = gate * (0.7 * nrm + 0.3 * std::sin(s->phase_l));
            dr = -dl * 0.85;
        } else {
            s->lp_l += 0.015 * (nrm - s->lp_l);
            s->lp_r += 0.015 * (rnd(s) - s->lp_r);
            s->phase_l += two_pi * base_f / sr;
            dl = 0.55 * s->lp_l + 0.45 * std::sin(s->phase_l);
            dr = 0.55 * s->lp_r + 0.45 * std::sin(s->phase_l * 1.003 + 0.4);
        }

        if (s->phase_l > two_pi) s->phase_l = std::fmod(s->phase_l, two_pi);
        if (s->phase_r > two_pi) s->phase_r = std::fmod(s->phase_r, two_pi);

        int tap = (s->idx + 4096 - 1571) & 4095;
        double wl = s->d_l[tap];
        double wr = s->d_r[tap];
        double _rl = 0.65 * dl + 0.35 * wet * wr;
        double _rr = 0.65 * dr + 0.35 * wet * wl;
        s->d_l[s->idx] = std::tanh(_rl) - 0.5 * std::tanh(0.65 * (dl - s->d_l[tap]));
        s->d_r[s->idx] = std::tanh(_rr) - 0.5 * std::tanh(0.65 * (dr - s->d_r[tap]));
        s->idx = (s->idx + 1) & 4095;

        float ol = static_cast<float>(0.450 * ((1.0 - wet) * dl + wet * wl));
        float or_ = static_cast<float>(0.450 * ((1.0 - wet) * dr + wet * wr));
        l[i] = std::isfinite(ol) ? ol : 0.0f;
        r[i] = std::isfinite(or_) ? or_ : 0.0f;
    }
    if (s && l && r && n > 0) {
        for (int i = 0; i < n; ++i) {
            l[i] = s->dc_l.process(l[i]);
            r[i] = s->dc_r.process(r[i]);
            l[i] = s->dc2_l.process(l[i]);
            r[i] = s->dc2_r.process(r[i]);
        }
        double sum_l = 0.0, sum_r = 0.0;
        for (int i = 0; i < n; ++i) { sum_l += l[i]; sum_r += r[i]; }
        float mean_l = static_cast<float>(sum_l / static_cast<double>(n));
        float mean_r = static_cast<float>(sum_r / static_cast<double>(n));
        for (int i = 0; i < n; ++i) { l[i] -= mean_l; r[i] -= mean_r; }
    }

}

static synaps_dsp_status_t api_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* s = new synaps_dsp_instance();
    s->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    s->max_block = max_block ? max_block : 4096;
    *out = s;
    return SYNAPS_DSP_OK;
}

static void api_destroy(synaps_dsp_instance_t* s) { delete s; }

static synaps_dsp_status_t api_reset(synaps_dsp_instance_t* s, uint64_t seed) {
    if (!s) return SYNAPS_DSP_ERR_INVALID_ARG;
    s->phase_l = s->phase_r = s->lfo_a = s->lfo_b = s->lp_l = s->lp_r = 0.0;
    std::memset(s->d_l, 0, sizeof(s->d_l));
    std::memset(s->d_r, 0, sizeof(s->d_r));
    s->idx = s->tick = 0;
    s->rng = static_cast<uint32_t>(seed ? (seed ^ (seed >> 32)) : 0x9E3779B9u);
    if (s->rng == 0) s->rng = 0x9E3779B9u;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t api_set_sr(synaps_dsp_instance_t* s, double sr, uint32_t max_block) {
    if (!s) return SYNAPS_DSP_ERR_INVALID_ARG;
    s->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    if (max_block) s->max_block = max_block;
    return SYNAPS_DSP_OK;
}

static void api_get_io(const synaps_dsp_instance_t* s, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0; out->audio_outputs = 2; out->mod_inputs = 0; out->mod_outputs = 0;
    out->max_block_size = s ? s->max_block : 4096;
}

static uint32_t api_param_count(const synaps_dsp_instance_t*) { return 3u; }

static synaps_dsp_status_t api_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* info) {
    if (!info || idx >= 3u) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(info, 0, sizeof(*info));
    info->index = idx;
    info->curve = SYNAPS_DSP_CURVE_LINEAR;
    info->min_val = 0.0f; info->max_val = 1.0f; info->step_val = 0.01f;
    if (idx == 0u) { std::snprintf(info->id, sizeof(info->id), "freq"); std::snprintf(info->name, sizeof(info->name), "Freq"); info->default_val = 0.35f; }
    else if (idx == 1u) { std::snprintf(info->id, sizeof(info->id), "coupling"); std::snprintf(info->name, sizeof(info->name), "Coupling"); info->default_val = 0.5f; }
    else { std::snprintf(info->id, sizeof(info->id), "space"); std::snprintf(info->name, sizeof(info->name), "Space"); info->default_val = 0.4f; }
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t api_set_param(synaps_dsp_instance_t* s, uint32_t idx, float v) {
    if (!s || !std::isfinite(v) || idx >= 3u) return SYNAPS_DSP_ERR_INVALID_ARG;
    double dv = std::fmax(0.0, std::fmin(1.0, static_cast<double>(v)));
    if (idx == 0u) s->freq = 28.0 + dv * 3800.0;
    else if (idx == 1u) s->coupling = 0.05 + 0.95 * dv;
    else s->space = dv;
    return SYNAPS_DSP_OK;
}

static float api_get_param(const synaps_dsp_instance_t* s, uint32_t idx) {
    if (!s) return 0.0f;
    if (idx == 0u) return static_cast<float>((s->freq - 28.0) / 3800.0);
    if (idx == 1u) return static_cast<float>((s->coupling - 0.05) / 0.95);
    return (idx == 2u) ? static_cast<float>(s->space) : 0.0f;
}

static synaps_dsp_status_t api_process(synaps_dsp_instance_t* s, const synaps_dsp_process_ctx_t* ctx) {
    if (!s || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    if (ctx->sample_rate > 1000.0 && std::isfinite(ctx->sample_rate)) s->sr = ctx->sample_rate;
    for (uint32_t e = 0; e < ctx->num_events; ++e) {
        const auto& ev = ctx->events[e];
        if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON && ev.data1 > 0 && ev.data1 < 128)
            s->freq = 440.0 * std::pow(2.0, (ev.data1 - 69) / 12.0);
        else if (ev.type == SYNAPS_DSP_EVENT_CC && ev.data1 >= 0 && ev.data1 < 3)
            api_set_param(s, static_cast<uint32_t>(ev.data1), ev.value);
    }
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_mod_process_stereo(s, l, r, static_cast<int>(ctx->num_frames));
    return SYNAPS_DSP_OK;
}

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_t api = {
        SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
        &api_create, &api_destroy, &api_reset, &api_set_sr, &api_get_io,
        &api_param_count, &api_param_info, &api_set_param, &api_get_param, &api_process,
    };
    return &api;
}

}
