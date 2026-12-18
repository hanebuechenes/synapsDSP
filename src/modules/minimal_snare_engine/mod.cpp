#include <cmath>
#include <cstdint>
#include <cstring>

extern "C" {

struct minimal_snare_engine_state {
    double sr = 48000.0;
    double phase = 0.0;
    double env = 0.0;
    double lp = 0.0;
    float pitch = 240.0f;
    float decay = 0.15f;
    float drive = 0.05f;
    float mix = 0.25f;
    uint32_t rng = 0x13579BDFu;
    uint32_t sample_counter = 0;
};

static inline float fast_noise(minimal_snare_engine_state* s) {
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x;
    return (static_cast<float>(x) / 2147483648.0f) - 1.0f;
}

void* synaps_mod_create(double sample_rate) {
    auto* s = new minimal_snare_engine_state();
    s->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    return s;
}

void synaps_mod_destroy(void* handle) {
    delete static_cast<minimal_snare_engine_state*>(handle);
}

void synaps_mod_set_param(void* handle, const char* key, float value) {
    auto* s = static_cast<minimal_snare_engine_state*>(handle);
    if (!s || !key) return;
    if (!std::isfinite(value)) return;
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    if (std::strcmp(key, "pitch") == 0 || std::strcmp(key, "cutoff") == 0) {
        s->pitch = 40.0f + value * 14000.0f;
    } else if (std::strcmp(key, "decay") == 0 || std::strcmp(key, "rate") == 0) {
        s->decay = 0.02f + value * 0.95f;
    } else if (std::strcmp(key, "drive") == 0) {
        s->drive = value;
    } else if (std::strcmp(key, "mix") == 0) {
        s->mix = value;
    }
}

void synaps_mod_process_stereo(void* handle, float* left, float* right, int num_frames) {
    auto* s = static_cast<minimal_snare_engine_state*>(handle);
    if (!s || !left || !right || num_frames <= 0) return;
    const double trig_period = s->sr * 0.5;
    const double decay_coeff = std::exp(-1.0 / (s->sr * (0.04 + s->decay * 0.45)));
    for (int i = 0; i < num_frames; ++i) {
        if ((s->sample_counter++ % static_cast<uint32_t>(trig_period)) == 0u) {
            s->env = 1.0;
            s->phase = 0.0;
        }
        const double env_f = s->env;
        s->env *= decay_coeff;
        double f_inst = s->pitch * (1.0 + 1.8 * env_f * env_f);
        if (f_inst > s->sr * 0.45) f_inst = s->sr * 0.45;
        s->phase += f_inst / s->sr;
        if (s->phase >= 1.0) s->phase -= 1.0;

        const double tone = std::sin(2.0 * 3.141592653589793 * s->phase);
        const double noise = fast_noise(s);
        double sig = ("snare"[0] == 'k')
            ? (tone * 0.85 + noise * 0.15 * env_f)
            : (noise * 0.75 + tone * 0.25);
        sig *= env_f;
        const double gain = 1.0 + s->drive * 3.5;
        sig = std::tanh(sig * gain);
        s->lp += 0.22 * (sig - s->lp);
        const float out = static_cast<float>(sig * (1.0 - 0.35 * s->mix) + s->lp * (0.35 * s->mix));
        left[i] = std::isfinite(out) ? out : 0.0f;
        right[i] = std::isfinite(out) ? (out * 0.96f) : 0.0f;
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
        1u, "minimal_snare_engine",
        &synaps_mod_create, &synaps_mod_destroy,
        &synaps_mod_set_param, &synaps_mod_process_stereo
    };
    return &api;
}

void* synaps_dsp_entry(void) {
    return const_cast<void*>(synaps_dsp_get_api());
}

}
