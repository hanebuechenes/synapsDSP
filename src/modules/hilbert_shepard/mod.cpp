#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {
struct State {
    double sr = 48000.0;
    double phase_l = 0.0, phase_r = 0.15;
    double lfo_a = 0.0, lfo_b = 1.5707963;
    double x = 0.1, y = 0.0, z = 0.0;
    double d_l[4096] = {0.0};
    double d_r[4096] = {0.0};
    int idx = 0;
    float coupling = 0.5000f;
    float space = 0.8800f;
    float freq = 220.00f;
};
}

extern "C" {
void* synaps_mod_create(double sr) {
    auto* s = new State();
    s->sr = sr > 1000.0 ? sr : 48000.0;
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
    if (std::strcmp(k, "coupling") == 0 || std::strcmp(k, "spread") == 0) {
        s->coupling = dv;
    } else if (std::strcmp(k, "space") == 0 || std::strcmp(k, "mix") == 0) {
        s->space = dv;
    } else if (std::strcmp(k, "freq") == 0 || std::strcmp(k, "pitch") == 0 || std::strcmp(k, "cutoff") == 0) {
        s->freq = (dv <= 1.0 && std::strcmp(k, "freq") != 0) ? (35.0 + dv * 4200.0) : (dv < 5.0 ? (35.0 + dv * 420.0) : dv);
    } else if (std::strcmp(k, "rate") == 0) {
        s->coupling = 0.05 + 0.9 * dv;
    }
}
void synaps_mod_process_stereo(void* p, float* l, float* r, int n) {
    auto* s = static_cast<State*>(p);
    if (!s || !l || !r || n <= 0) return;
    if (!std::isfinite(s->sr) || s->sr < 1000.0) s->sr = 48000.0;
    if (!std::isfinite(s->freq) || s->freq < 1.0 || s->freq > s->sr * 0.45) s->freq = 110.0;
    if (!std::isfinite(s->coupling)) s->coupling = 0.35;
    if (!std::isfinite(s->space)) s->space = 0.25;
    if (s->coupling < 0.0) s->coupling = 0.0;
    if (s->coupling > 1.5) s->coupling = 1.5;
    if (s->space < 0.0) s->space = 0.0;
    if (s->space > 1.0) s->space = 1.0;

    const double two_pi = 6.283185307179586;
    for (int i = 0; i < n; ++i) {
        s->lfo_a += two_pi * 0.17 / s->sr;
        s->lfo_b += two_pi * 0.073 / s->sr;
        double mod_k = 0.5 + 0.5 * std::sin(s->lfo_a);
        double mod_f = s->freq * (0.85 + 0.30 * std::sin(s->lfo_b));
        if (!std::isfinite(s->x) || !std::isfinite(s->y) || !std::isfinite(s->z) ||
            std::fabs(s->x) > 100.0 || std::fabs(s->y) > 100.0 || std::fabs(s->z) > 100.0) {
            s->x = 0.1; s->y = 0.0; s->z = 0.0;
        }
        double dx = 10.0 * (s->y - s->x);
        double dy = s->x * (28.0 - s->z) - s->y;
        double dz = s->x * s->y - (8.0 / 3.0) * s->z;
        double dt = 0.0005 * (0.2 + s->coupling);
        s->x += dx * dt; s->y += dy * dt; s->z += dz * dt;
        double chaos = std::tanh(s->x * 0.05);
        s->phase_l += two_pi * mod_f * (1.0 + 0.02 * mod_k * chaos) / s->sr;
        s->phase_r += two_pi * mod_f * (1.0 - 0.02 * mod_k * chaos + 0.003 * s->coupling) / s->sr;
        if (!std::isfinite(s->phase_l) || s->phase_l > two_pi || s->phase_l < -two_pi) s->phase_l = std::fmod(s->phase_l, two_pi);
        if (!std::isfinite(s->phase_r) || s->phase_r > two_pi || s->phase_r < -two_pi) s->phase_r = std::fmod(s->phase_r, two_pi);
        double dl = std::sin(s->phase_l + 0.6 * std::sin(s->phase_l * 1.5));
        double dr = std::sin(s->phase_r + 0.6 * std::cos(s->phase_r * 1.5));
        int tap = (s->idx + 4096 - 1733) & 4095;
        double wet_l = s->d_l[tap];
        double wet_r = s->d_r[tap];
        s->d_l[s->idx] = std::tanh(dl * 0.7 + wet_r * 0.35 * s->space);
        s->d_r[s->idx] = std::tanh(dr * 0.7 + wet_l * 0.35 * s->space);
        s->idx = (s->idx + 1) & 4095;
        float out_l = static_cast<float>(0.35 * ((1.0 - s->space) * dl + s->space * wet_l));
        float out_r = static_cast<float>(0.35 * ((1.0 - s->space) * dr + s->space * wet_r));
        l[i] = std::isfinite(out_l) ? out_l : 0.0f;
        r[i] = std::isfinite(out_r) ? out_r : 0.0f;
    }
}
}

extern "C" {
struct synaps_dsp_entry_v1 {
    uint32_t abi_version;
    const char* name;
    void* (*create)(double);
    void (*destroy)(void*);
    void (*set_param)(void*, const char*, float);
    void (*process_stereo)(void*, float*, float*, int);
};
const synaps_dsp_entry_v1* synaps_dsp_entry(void) {
    static const synaps_dsp_entry_v1 entry = {
        1u, "hilbert_shepard",
        &synaps_mod_create, &synaps_mod_destroy,
        &synaps_mod_set_param, &synaps_mod_process_stereo
    };
    return &entry;
}
}
