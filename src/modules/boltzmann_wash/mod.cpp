#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {

struct State {
    double sr = 48000.0;
    double freq = 110.000;
    double coupling = 0.350;
    double space = 0.650;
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
};

static inline float rnd(State* s) {
    uint32_t x = s->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new State();
    s->sr = (sample_rate > 1000.0 && std::isfinite(sample_rate)) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* p) {
    delete static_cast<State*>(p);
}

void synaps_mod_set_param(void* p, const char* k, float v) {
    auto* s = static_cast<State*>(p);
    if (!s || !k || !std::isfinite(v)) return;
    double dv = static_cast<double>(v);
    if (dv < 0.0) dv = 0.0;
    if (dv > 1.0) dv = 1.0;
    if (std::strcmp(k, "coupling") == 0 || std::strcmp(k, "spread") == 0 || std::strcmp(k, "rate") == 0) {
        s->coupling = 0.05 + 0.95 * dv;
    } else if (std::strcmp(k, "space") == 0 || std::strcmp(k, "mix") == 0) {
        s->space = dv;
    } else if (std::strcmp(k, "freq") == 0 || std::strcmp(k, "pitch") == 0 || std::strcmp(k, "cutoff") == 0) {
        s->freq = 28.0 + dv * 3800.0;
    }
}

void synaps_mod_process_stereo(void* p, float* l, float* r, int n) {
    auto* s = static_cast<State*>(p);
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

        if (std::strcmp("wash", "osc") == 0) {
            double mean = 0.5 * (std::sin(s->phase_l) + std::sin(s->phase_r));
            s->phase_l += two_pi * base_f * (1.0 + k_cpl * 0.08 * std::sin(s->phase_r - s->phase_l)) / sr;
            s->phase_r += two_pi * base_f * 1.007 * (1.0 + k_cpl * 0.08 * std::sin(s->phase_l - s->phase_r)) / sr;
            dl = std::tanh(1.6 * (std::sin(s->phase_l) + 0.35 * mean));
            dr = std::tanh(1.6 * (std::sin(s->phase_r) - 0.35 * mean));
        } else if (std::strcmp("wash", "vort") == 0) {
            double swirl = std::sin(s->lfo_a) * std::cos(s->lfo_b);
            s->phase_l += two_pi * base_f * (1.0 + 0.22 * swirl) / sr;
            s->phase_r += two_pi * base_f * (1.0 - 0.19 * swirl) / sr;
            dl = std::sin(s->phase_l + 0.9 * std::sin(s->phase_r));
            dr = std::cos(s->phase_r + 0.9 * std::sin(s->phase_l));
        } else if (std::strcmp("wash", "dub") == 0) {
            s->phase_l += two_pi * base_f / sr;
            s->phase_r += two_pi * base_f * 1.1892 / sr;
            double ch_l = 0.5 * std::sin(s->phase_l) + 0.3 * std::sin(s->phase_l * 1.498) + 0.2 * std::sin(s->phase_l * 2.0);
            double ch_r = 0.5 * std::sin(s->phase_r) + 0.3 * std::sin(s->phase_r * 1.259) + 0.2 * std::sin(s->phase_r * 1.5);
            dl = std::tanh(1.8 * ch_l);
            dr = std::tanh(1.8 * ch_r);
        } else if (std::strcmp("wash", "sub") == 0) {
            s->phase_l += two_pi * (base_f * 0.5) / sr;
            s->phase_r = s->phase_l;
            double sub = std::sin(s->phase_l) + 0.25 * std::sin(2.0 * s->phase_l);
            dl = dr = std::tanh((1.2 + 2.5 * k_cpl) * sub);
        } else if (std::strcmp("wash", "comb") == 0) {
            int step = static_cast<int>(16 + k_cpl * 240);
            int t1 = (s->idx + 4096 - step) & 4095;
            int t2 = (s->idx + 4096 - ((step * 3) / 2)) & 4095;
            double imp = ((s->tick++ % 4800) == 0) ? 0.9 : 0.03 * nrm;
            dl = imp + 0.65 * s->d_l[t1];
            dr = imp * 0.8 + 0.65 * s->d_r[t2];
        } else if (std::strcmp("wash", "fm") == 0) {
            double idx_fm = 0.6 + 4.5 * k_cpl * (0.5 + 0.5 * std::sin(s->lfo_a));
            s->phase_l += two_pi * base_f / sr;
            s->phase_r += two_pi * base_f * 1.004 / sr;
            dl = std::sin(s->phase_l + idx_fm * std::sin(s->phase_l * 1.414));
            dr = std::sin(s->phase_r + idx_fm * std::sin(s->phase_r * 1.732));
        } else if (std::strcmp("wash", "cav") == 0) {
            double sch = 0.5 + 0.5 * std::sin(two_pi * 7.83 * (s->tick++ / sr));
            s->phase_l += two_pi * base_f * (0.96 + 0.08 * sch) / sr;
            s->phase_r += two_pi * base_f * 1.012 / sr;
            dl = 0.6 * std::sin(s->phase_l) + 0.4 * nrm * sch;
            dr = 0.6 * std::sin(s->phase_r) + 0.4 * nrm * (1.0 - sch);
        } else if (std::strcmp("wash", "shp") == 0) {
            double glide = std::fmod(s->lfo_b * 0.15, 1.0);
            double f_s = base_f * std::pow(2.0, glide * 2.0);
            s->phase_l += two_pi * f_s / sr;
            s->phase_r = s->phase_l + 1.57079632679;
            dl = std::sin(s->phase_l) + 0.5 * std::sin(0.5 * s->phase_l);
            dr = std::sin(s->phase_r) + 0.5 * std::cos(0.5 * s->phase_r);
        } else if (std::strcmp("wash", "clk") == 0) {
            uint32_t period = static_cast<uint32_t>(std::max(120.0, sr / (4.0 + 36.0 * k_cpl)));
            double gate = ((s->tick++ % period) < 48) ? 1.0 : 0.0;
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
        s->d_l[s->idx] = std::tanh(0.65 * dl + 0.35 * wet * wr);
        s->d_r[s->idx] = std::tanh(0.65 * dr + 0.35 * wet * wl);
        s->idx = (s->idx + 1) & 4095;

        float ol = static_cast<float>(0.42 * ((1.0 - wet) * dl + wet * wl));
        float or_ = static_cast<float>(0.42 * ((1.0 - wet) * dr + wet * wr));
        l[i] = std::isfinite(ol) ? ol : 0.0f;
        r[i] = std::isfinite(or_) ? or_ : 0.0f;
    }
}

struct synaps_dsp_api_v1 {
    uint32_t abi_version;
    const char* name;
    void* (*create)(double);
    void (*destroy)(void*);
    void (*set_param)(void*, const char*, float);
    void (*process_stereo)(void*, float*, float*, int);
};

const void* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_v1 api = {
        1u, "boltzmann_wash",
        &synaps_mod_create, &synaps_mod_destroy,
        &synaps_mod_set_param, &synaps_mod_process_stereo
    };
    return &api;
}

void* synaps_dsp_entry(void) {
    return const_cast<void*>(synaps_dsp_get_api());
}

}
