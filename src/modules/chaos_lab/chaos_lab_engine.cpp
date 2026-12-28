#include "synaps_dsp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kNumParams = 16;

struct ParamSpec {
    const char* id;
    const char* name;
    const char* unit;
    const char* group;
    float min_v;
    float max_v;
    float def_v;
    float step_v;
    uint32_t curve;
};

constexpr std::array<ParamSpec, kNumParams> kParams = {{
    {0 ? "" : "pitch_hz",      "Pitch Hz",       "Hz", "ChaosOsc",   28.0f,  4000.0f, 110.0f,  0.5f,  SYNAPS_DSP_CURVE_LOG},
    {"cutoff_hz",     "Cutoff Hz",      "Hz", "Filter",     60.0f, 14000.0f, 2400.0f,  5.0f,  SYNAPS_DSP_CURVE_LOG},
    {"reso",          "Resonance",      "",   "Filter",      0.0f,    0.92f,   0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"chaos_mix",     "Chaos Mix",      "",   "Attractor",   0.0f,    1.0f,    0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"decay_ms",      "Decay ms",       "ms", "Dynamics",   12.0f,  3000.0f, 480.0f,   2.0f,  SYNAPS_DSP_CURVE_LOG},
    {"level",         "Level",          "",   "Output",      0.0f,    1.2f,    0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"lorenz_rho",    "Lorenz Rho",     "",   "Attractor",   5.0f,    48.0f,  28.0f,   0.1f,  SYNAPS_DSP_CURVE_LINEAR},
    {"rossler_a",     "Rossler A",      "",   "Attractor",   0.05f,   0.65f,   0.20f,  0.005f,SYNAPS_DSP_CURVE_LINEAR},
    {"duffing_drive", "Duffing Drive",  "",   "Attractor",   0.0f,    2.5f,    0.85f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"kuramoto_k",    "Kuramoto K",     "",   "Coupling",    0.0f,    6.0f,    1.60f,  0.02f, SYNAPS_DSP_CURVE_LINEAR},
    {"dt_scale",      "Chaos DT Scale", "",   "Integrator",  0.1f,    3.0f,    1.00f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"sub_steps",     "Sub-Steps",      "",   "Integrator",  1.0f,    8.0f,    4.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR},
    {"voice_spread",  "Voice Spread",   "",   "Voices",      0.0f,    1.0f,    0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"formant_hz",    "Formant Hz",     "Hz", "Voices",    140.0f,  4200.0f, 880.0f,   5.0f,  SYNAPS_DSP_CURVE_LOG},
    {"itd_ms",        "ITD Depth",      "ms", "Spatial",     0.0f,    1.8f,    0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"space_mix",     "FDN Space",      "",   "Spatial",     0.0f,    1.0f,    0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR},
}};

inline float flush_denormal(float x) {
    return (std::fabs(x) < 1e-24f || !std::isfinite(x)) ? 0.0f : x;
}

inline float soft_tanh(float x) {
    x = flush_denormal(x);
    return std::tanh(std::clamp(x, -8.0f, 8.0f));
}

struct LorenzState {
    double x = 0.1, y = 0.0, z = 0.0;
    double sigma = 10.0, beta = 8.0 / 3.0;
    void reset(uint64_t seed) {
        double s = double((seed % 997) + 1) * 0.001;
        x = 0.1 + s; y = -0.1 * s; z = 1.0 + s;
    }
    void step(double dt, double rho) {
        auto f = [&](double lx, double ly, double lz) {
            return std::array<double, 3>{
                sigma * (ly - lx),
                lx * (rho - lz) - ly,
                lx * ly - beta * lz
            };
        };
        auto k1 = f(x, y, z);
        auto k2 = f(x + 0.5*dt*k1[0], y + 0.5*dt*k1[1], z + 0.5*dt*k1[2]);
        auto k3 = f(x + 0.5*dt*k2[0], y + 0.5*dt*k2[1], z + 0.5*dt*k2[2]);
        auto k4 = f(x + dt*k3[0],     y + dt*k3[1],     z + dt*k3[2]);
        x += (dt / 6.0) * (k1[0] + 2*k2[0] + 2*k3[0] + k4[0]);
        y += (dt / 6.0) * (k1[1] + 2*k2[1] + 2*k3[1] + k4[1]);
        z += (dt / 6.0) * (k1[2] + 2*k2[2] + 2*k3[2] + k4[2]);
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
            std::fabs(x) > 80.0 || std::fabs(y) > 80.0 || std::fabs(z) > 120.0) {
            reset(1337);
        }
    }
};

struct RosslerState {
    double x = 0.1, y = 0.0, z = 0.0;
    double b = 0.2, c = 5.7;
    void reset(uint64_t seed) {
        double s = double((seed % 991) + 1) * 0.001;
        x = 0.5 + s; y = -0.2 * s; z = 0.1;
    }
    void step(double dt, double a) {
        double dx = -y - z;
        double dy = x + a * y;
        double dz = b + z * (x - c);
        x += dt * dx; y += dt * dy; z += dt * dz;
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
            std::fabs(x) > 40.0 || std::fabs(y) > 40.0 || std::fabs(z) > 40.0) {
            reset(4242);
        }
    }
};

struct DuffingState {
    double x = 0.1, v = 0.0, phase = 0.0;
    void reset(uint64_t seed) {
        x = 0.1 + double(seed % 17) * 0.01;
        v = 0.0;
        phase = double(seed % 360) * 0.01745329;
    }
    void step(double dt, double drive, double omega) {
        const double delta = 0.22;
        const double alpha = -1.0;
        const double beta  = 1.0;
        phase += dt * omega;
        if (phase > 6.28318530718) phase -= 6.28318530718;
        double force = drive * std::cos(phase);
        double acc = force - delta * v - alpha * x - beta * x * x * x;
        v += dt * acc;
        x += dt * v;
        if (!std::isfinite(x) || !std::isfinite(v) || std::fabs(x) > 12.0) {
            reset(9001);
        }
    }
};

struct SVF {
    float ic1 = 0.0f, ic2 = 0.0f;
    void reset() { ic1 = ic2 = 0.0f; }
    float lp(float x, float hz, float res, double sr) {
        hz = std::clamp(hz, 20.0f, float(sr * 0.45));
        float g = std::tan(float(M_PI) * hz / float(sr));
        float k = std::clamp(2.0f - 1.85f * res, 0.12f, 2.0f);
        float a1 = 1.0f / (1.0f + g * (g + k));
        float a2 = g * a1;
        float a3 = g * a2;
        float v3 = x - ic2;
        float v1 = a1 * ic1 + a2 * v3;
        float v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = flush_denormal(2.0f * v1 - ic1);
        ic2 = flush_denormal(2.0f * v2 - ic2);
        return v2;
    }
};

} // namespace

struct synaps_dsp_instance {
    double sr = 48000.0;
    uint32_t max_block = 512;
    std::array<float, kNumParams> target{};
    std::array<float, kNumParams> current{};

    LorenzState lorenz;
    RosslerState rossler;
    DuffingState duffing;
    std::array<double, 4> kuramoto_theta{0.0, 0.4, 0.8, 1.2};
    std::array<double, 4> voice_phase{0.0, 0.0, 0.0, 0.0};
    double env = 0.65;
    bool gate_on = true;
    float dc_l = 0.0f, dc_r = 0.0f, dc_prev_l = 0.0f, dc_prev_r = 0.0f;

    std::vector<float> itd_l, itd_r;
    size_t itd_idx = 0;

    std::array<std::vector<float>, 4> fdn_buf;
    std::array<size_t, 4> fdn_idx{0, 0, 0, 0};
    std::array<SVF, 2> svf;
    std::array<SVF, 2> formant;

    void init_buffers() {
        size_t itd_len = std::max<size_t>(256, size_t(sr * 0.005) + 8);
        itd_l.assign(itd_len, 0.0f);
        itd_r.assign(itd_len, 0.0f);
        itd_idx = 0;

        constexpr std::array<double, 4> delays_ms = {29.7, 37.3, 43.1, 53.9};
        for (int i = 0; i < 4; ++i) {
            size_t len = std::max<size_t>(256, size_t(sr * delays_ms[i] * 0.001) + 4);
            fdn_buf[i].assign(len, 0.0f);
            fdn_idx[i] = 0;
        }
    }

    void reset(uint64_t seed) {
        for (uint32_t i = 0; i < kNumParams; ++i) {
            target[i] = current[i] = kParams[i].def_v;
        }
        lorenz.reset(seed);
        rossler.reset(seed ^ 0x9e3779b97f4a7c15ULL);
        duffing.reset(seed ^ 0xbf58476d1ce4e5b9ULL);
        for (int i = 0; i < 4; ++i) {
            kuramoto_theta[i] = double(i) * 0.78539816 + double(seed % 19) * 0.02;
            voice_phase[i] = double(i) * 0.17;
        }
        env = 0.65;
        gate_on = true;
        dc_l = dc_r = dc_prev_l = dc_prev_r = 0.0f;
        svf[0].reset(); svf[1].reset();
        formant[0].reset(); formant[1].reset();
        init_buffers();
    }
};

extern "C" {

static synaps_dsp_status_t cl_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out || sr <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block = std::max<uint32_t>(1, max_block);
    inst->reset(1337);
    *out = inst;
    return SYNAPS_DSP_OK;
}

static void cl_destroy(synaps_dsp_instance_t* inst) {
    delete inst;
}

static synaps_dsp_status_t cl_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->reset(seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cl_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst || sr <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block = std::max<uint32_t>(1, max_block);
    inst->init_buffers();
    return SYNAPS_DSP_OK;
}

static void cl_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0;
    out->audio_outputs = 2;
    out->mod_inputs = 4;
    out->mod_outputs = 0;
    out->max_block_size = inst ? inst->max_block : 512;
}

static uint32_t cl_get_param_count(const synaps_dsp_instance_t*) {
    return kNumParams;
}

static synaps_dsp_status_t cl_get_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const auto& s = kParams[idx];
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", s.id);
    std::snprintf(out->name, sizeof(out->name), "%s", s.name);
    std::snprintf(out->unit, sizeof(out->unit), "%s", s.unit);
    std::snprintf(out->group, sizeof(out->group), "%s", s.group);
    out->min_val = s.min_v;
    out->max_val = s.max_v;
    out->default_val = s.def_v;
    out->step_val = s.step_v;
    out->curve = s.curve;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t cl_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float value) {
    if (!inst || idx >= kNumParams || !std::isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->target[idx] = std::clamp(value, kParams[idx].min_v, kParams[idx].max_v);
    return SYNAPS_DSP_OK;
}

static float cl_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    if (!inst || idx >= kNumParams) return 0.0f;
    return inst->target[idx];
}

static synaps_dsp_status_t cl_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    const double sr = (ctx->sample_rate > 1000.0) ? ctx->sample_rate : inst->sr;
    const uint32_t n = ctx->num_frames;
    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];

    uint32_t ev_idx = 0;
    const float smooth = 1.0f - std::exp(-1.0f / float(sr * 0.015));

    for (uint32_t i = 0; i < n; ++i) {
        while (ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= i) {
            const auto& ev = ctx->events[ev_idx];
            if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON || ev.type == SYNAPS_DSP_EVENT_GATE) {
                inst->gate_on = (ev.value > 0.0f || ev.type == SYNAPS_DSP_EVENT_NOTE_ON);
                if (inst->gate_on) inst->env = 1.0;
            } else if (ev.type == SYNAPS_DSP_EVENT_NOTE_OFF) {
                inst->gate_on = false;
            }
            ++ev_idx;
        }

        for (uint32_t p = 0; p < kNumParams; ++p) {
            inst->current[p] += (inst->target[p] - inst->current[p]) * smooth;
        }

        float mod_pitch  = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][i] : 0.0f;
        float mod_rate   = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][i] : 0.0f;
        float mod_timbre = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][i] : 0.0f;
        float mod_space  = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][i] : 0.0f;

        float pitch_hz     = std::clamp(inst->current[0] * std::pow(2.0f, mod_pitch * 0.5f), 24.0f, 6000.0f);
        float cutoff_hz    = std::clamp(inst->current[1] * std::pow(2.0f, mod_timbre * 0.7f), 40.0f, 16000.0f);
        float reso         = std::clamp(inst->current[2], 0.0f, 0.94f);
        float chaos_mix    = std::clamp(inst->current[3], 0.0f, 1.0f);
        float decay_s      = std::max(0.015f, inst->current[4] * 0.001f);
        float level        = std::clamp(inst->current[5], 0.0f, 1.5f);
        float lorenz_rho   = std::clamp(inst->current[6], 2.0f, 60.0f);
        float rossler_a    = std::clamp(inst->current[7], 0.01f, 0.9f);
        float duffing_drv  = std::clamp(inst->current[8], 0.0f, 3.0f);
        float kuramoto_k   = std::clamp(inst->current[9], 0.0f, 8.0f);
        float dt_scale     = std::clamp(inst->current[10] * (1.0f + mod_rate * 0.35f), 0.05f, 4.0f);
        int   sub_steps    = std::clamp(int(std::llround(inst->current[11])), 1, 8);
        float voice_spread = std::clamp(inst->current[12], 0.0f, 1.0f);
        float formant_hz   = std::clamp(inst->current[13], 100.0f, 6000.0f);
        float itd_ms       = std::clamp(inst->current[14], 0.0f, 2.5f);
        float space_mix    = std::clamp(inst->current[15] + mod_space * 0.25f, 0.0f, 1.0f);

        // Chaos-Integration (Sub-Stepping)
        double h = (dt_scale / sr) * 0.65 / double(sub_steps);
        for (int s = 0; s < sub_steps; ++s) {
            inst->lorenz.step(h * 1.4, lorenz_rho);
            inst->rossler.step(h * 0.55, rossler_a);
            inst->duffing.step(h * 3.0, duffing_drv, pitch_hz * 0.12);
        }

        // Kuramoto-Kopplung über 4 Stimmen
        double mean_sin = 0.0, mean_cos = 0.0;
        for (int v = 0; v < 4; ++v) {
            mean_sin += std::sin(inst->kuramoto_theta[v]);
            mean_cos += std::cos(inst->kuramoto_theta[v]);
        }
        double order_r = std::hypot(mean_sin, mean_cos) / 4.0;
        double psi = std::atan2(mean_sin, mean_cos);
        for (int v = 0; v < 4; ++v) {
            double nat = (0.6 + 0.25 * v) * (1.0 + 0.1 * (v - 1.5) * (1.0 - order_r));
            double dth = nat + kuramoto_k * std::sin(psi - inst->kuramoto_theta[v]);
            inst->kuramoto_theta[v] += dth / sr;
        }

        // Envelope (leichtes Autogate für Drone/Chaos-Betrieb)
        double env_target = inst->gate_on ? 1.0 : 0.0;
        double coeff = 1.0 - std::exp(-1.0 / (sr * (inst->gate_on ? 0.02 : decay_s)));
        inst->env += (env_target - inst->env) * coeff;

        // 4-Voice Stereo-Synthese
        float l_mix = 0.0f, r_mix = 0.0f;
        float lz = float(std::tanh(inst->lorenz.z * 0.03));
        float lx = float(std::tanh(inst->lorenz.x * 0.06));
        float rx = float(std::tanh(inst->rossler.x * 0.12));

        // Voice 0: Sub + Lorenz-FM
        double f0 = pitch_hz * (1.0 + chaos_mix * 0.18 * lx);
        inst->voice_phase[0] += f0 / sr;
        if (inst->voice_phase[0] >= 1.0) inst->voice_phase[0] -= 1.0;
        float v0 = float(std::sin(2.0 * M_PI * inst->voice_phase[0])) * 0.45f;
        l_mix += v0 * 0.52f; r_mix += v0 * 0.48f;

        // Voice 1-2: Harmonic Stereo Cluster
        for (int v = 1; v <= 2; ++v) {
            float det = 1.0f + (v == 1 ? -1.0f : 1.0f) * (0.008f + 0.05f * voice_spread) * (1.0f - 0.5f * float(order_r));
            double fv = pitch_hz * det * (1.0 + chaos_mix * 0.08 * rx);
            inst->voice_phase[v] += fv / sr;
            if (inst->voice_phase[v] >= 1.0) inst->voice_phase[v] -= 1.0;
            float s = float(std::sin(2.0 * M_PI * inst->voice_phase[v] + 0.4 * inst->kuramoto_theta[v]));
            float pan = (v == 1) ? (0.5f - 0.42f * voice_spread) : (0.5f + 0.42f * voice_spread);
            l_mix += s * 0.26f * (1.0f - pan);
            r_mix += s * 0.26f * pan;
        }

        // Voice 3: Duffing Bifurcation Exciter
        inst->voice_phase[3] += (pitch_hz * 2.0 * (1.0 + 0.15 * lz)) / sr;
        if (inst->voice_phase[3] >= 1.0) inst->voice_phase[3] -= 1.0;
        float duff_imp = soft_tanh(float(inst->duffing.x) * 1.4f) * float(std::sin(2.0 * M_PI * inst->voice_phase[3]));
        l_mix += duff_imp * 0.24f * chaos_mix;
        r_mix -= duff_imp * 0.24f * chaos_mix;

        // SVF Filter + Formant
        float fl = inst->svf[0].lp(l_mix, cutoff_hz * (1.0f + 0.35f * lx), reso, sr);
        float fr = inst->svf[1].lp(r_mix, cutoff_hz * (1.0f - 0.35f * lx), reso, sr);
        fl += inst->formant[0].lp(l_mix, formant_hz, 0.55f, sr) * 0.35f;
        fr += inst->formant[1].lp(r_mix, formant_hz * 1.12f, 0.55f, sr) * 0.35f;

        // ITD / ILD Raum-Ringpuffer
        size_t itd_samples = std::min(inst->itd_l.size() - 1, size_t(sr * itd_ms * 0.001));
        size_t r_idx = (inst->itd_idx + inst->itd_l.size() - itd_samples) % inst->itd_l.size();
        inst->itd_l[inst->itd_idx] = fl;
        inst->itd_r[inst->itd_idx] = fr;
        float sl = 0.7f * fl + 0.3f * inst->itd_r[r_idx];
        float sr_out = 0.7f * fr + 0.3f * inst->itd_l[r_idx];
        inst->itd_idx = (inst->itd_idx + 1) % inst->itd_l.size();

        // 4-Tap Stereo FDN
        float fdn_sum = 0.0f;
        std::array<float, 4> taps{};
        for (int k = 0; k < 4; ++k) {
            taps[k] = inst->fdn_buf[k][inst->fdn_idx[k]];
            fdn_sum += taps[k];
        }
        float fb_gain = 0.62f * space_mix;
        for (int k = 0; k < 4; ++k) {
            float in_k = ((k % 2 == 0) ? sl : sr_out) + (0.5f * fdn_sum - taps[k]) * fb_gain;
            inst->fdn_buf[k][inst->fdn_idx[k]] = soft_tanh(in_k * 0.85f);
            inst->fdn_idx[k] = (inst->fdn_idx[k] + 1) % inst->fdn_buf[k].size();
        }
        float wet_l = 0.5f * (taps[0] + taps[2]);
        float wet_r = 0.5f * (taps[1] + taps[3]);

        float out_sample_l = (sl * (1.0f - 0.5f * space_mix) + wet_l * space_mix) * float(0.35 + 0.65 * inst->env);
        float out_sample_r = (sr_out * (1.0f - 0.5f * space_mix) + wet_r * space_mix) * float(0.35 + 0.65 * inst->env);

        // DC-Blocker
        float hp_l = out_sample_l - inst->dc_prev_l + 0.997f * inst->dc_l;
        float hp_r = out_sample_r - inst->dc_prev_r + 0.997f * inst->dc_r;
        inst->dc_prev_l = out_sample_l; inst->dc_prev_r = out_sample_r;
        inst->dc_l = flush_denormal(hp_l); inst->dc_r = flush_denormal(hp_r);

        out_l[i] = soft_tanh(inst->dc_l * level);
        out_r[i] = soft_tanh(inst->dc_r * level);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t kApi = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    cl_create,
    cl_destroy,
    cl_reset,
    cl_set_sr,
    cl_get_io_spec,
    cl_get_param_count,
    cl_get_param_info,
    cl_set_param,
    cl_get_param,
    cl_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &kApi;
}

} // extern "C"
