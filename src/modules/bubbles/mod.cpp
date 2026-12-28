#include "synaps_dsp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kNumParams = 17;
constexpr int kMaxVoices = 32;
constexpr float kTwoPi = 6.28318530717958647692f;

enum ParamIdx : uint32_t {
    P_RATE_HZ = 0,
    P_CHIRP_OCT,
    P_VISCOSITY,
    P_JITTER,
    P_WET,
    P_LEVEL,
    P_REGIME,        // 0=water, 1=foam, 2=soap, 3=cave
    P_BURST_RATE,    // cluster/avalanche activity
    P_SIZE_MIN,      // normalized min radius
    P_SIZE_MAX,      // normalized max radius
    P_TENSION,       // surface tension / film stiffness
    P_DRIFT,         // long-term macro evolution
    P_SUB_MIX,       // deep floor bubbles
    P_FIZZ_MIX,      // micro foam / fizz
    P_POP_AMOUNT,    // soap/pinch-off pop transient
    P_DEPTH_SPREAD,  // per-voice depth & ITD/ILD spread
    P_ROOM_MIX       // early reflections + stereo diffuser tail
};

inline float clampf(float x, float lo, float hi) {
    if (!std::isfinite(x)) return lo;
    return x < lo ? lo : (x > hi ? hi : x);
}

inline float sanitize_denormal(float x) {
    if (!std::isfinite(x) || std::fabs(x) < 1e-24f) return 0.0f;
    return x;
}

inline float fast_tanh(float x) {
    x = clampf(x, -6.0f, 6.0f);
    float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed = 1256665523ULL) : state(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    uint64_t next() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    float uni() {
        return static_cast<float>((next() >> 40) & 0x00ffffffULL) / 16777216.0f;
    }
    float bip() {
        return uni() * 2.0f - 1.0f;
    }
};

struct BubbleVoice {
    bool active = false;
    int kind = 0; // 0=sub, 1=mid, 2=fizz, 3=soap
    float age = 0.0f;
    float life = 0.05f;
    float phase = 0.0f;
    float film_phase = 0.0f;
    float f_start = 400.0f;
    float f_end = 900.0f;
    float damp = 20.0f;
    float amp = 0.0f;
    float pop_env = 0.0f;
    float pop_lp = 0.0f;
    float depth = 0.5f;      // 0=near, 1=far
    float azimuth = 0.0f;    // -1..+1
    float tension_mod = 0.0f;
    float lp_state = 0.0f;
};

struct DelayLine {
    std::vector<float> buf;
    size_t write_idx = 0;
    void init(size_t n) {
        buf.assign(std::max<size_t>(n, 16), 0.0f);
        write_idx = 0;
    }
    void push(float v) {
        buf[write_idx] = sanitize_denormal(v);
        write_idx = (write_idx + 1) % buf.size();
    }
    float read_frac(float delay_samples) const {
        size_t n = buf.size();
        float d = clampf(delay_samples, 1.0f, static_cast<float>(n - 2));
        float rpos = static_cast<float>(write_idx) - d;
        while (rpos < 0.0f) rpos += static_cast<float>(n);
        size_t i0 = static_cast<size_t>(rpos) % n;
        size_t i1 = (i0 + 1) % n;
        float frac = rpos - std::floor(rpos);
        return buf[i0] * (1.0f - frac) + buf[i1] * frac;
    }
};

struct CombDiffuser {
    DelayLine dl;
    float lp = 0.0f;
    float fb = 0.55f;
    float damp = 0.35f;
    size_t delay_samples = 480;
    void init(size_t n, float feedback, float damping) {
        dl.init(n);
        delay_samples = n - 4;
        fb = feedback;
        damp = damping;
        lp = 0.0f;
    }
    float process(float x) {
        float y = dl.read_frac(static_cast<float>(delay_samples));
        lp = lp + (1.0f - damp) * (y - lp);
        lp = sanitize_denormal(lp);
        dl.push(x + lp * fb);
        return y;
    }
};

struct BubblesInstance {
    double sr = 48000.0;
    uint32_t max_block = 512;
    uint64_t seed = 1256665523ULL;
    SplitMix64 rng{1256665523ULL};

    std::array<float, kNumParams> target{};
    std::array<float, kNumParams> smooth{};
    std::array<BubbleVoice, kMaxVoices> voices{};

    // Macro / long-term evolution state
    float macro_phase_slow = 0.0f;   // ~0.03 Hz
    float macro_phase_med = 0.0f;    // ~0.17 Hz
    float burst_gate = 0.3f;
    float burst_timer = 0.0f;
    float spawn_accum = 0.0f;
    float fizz_accum = 0.0f;
    float coupled_freq_hz = 220.0f;

    // Spatial / depth lines
    DelayLine itd_l, itd_r;
    std::array<CombDiffuser, 4> diff_l{};
    std::array<CombDiffuser, 4> diff_r{};
    float air_lp_l = 0.0f, air_lp_r = 0.0f;
    float dc_x_l = 0.0f, dc_y_l = 0.0f;
    float dc_x_r = 0.0f, dc_y_r = 0.0f;

    void reset_defaults() {
        target[P_RATE_HZ]      = 6.0f;
        target[P_CHIRP_OCT]    = 1.6f;
        target[P_VISCOSITY]    = 0.45f;
        target[P_JITTER]       = 0.40f;
        target[P_WET]          = 0.85f;
        target[P_LEVEL]        = 0.65f;
        target[P_REGIME]       = 0.0f;
        target[P_BURST_RATE]   = 0.45f;
        target[P_SIZE_MIN]     = 0.15f;
        target[P_SIZE_MAX]     = 0.85f;
        target[P_TENSION]      = 0.50f;
        target[P_DRIFT]        = 0.35f;
        target[P_SUB_MIX]      = 0.60f;
        target[P_FIZZ_MIX]     = 0.45f;
        target[P_POP_AMOUNT]   = 0.40f;
        target[P_DEPTH_SPREAD] = 0.75f;
        target[P_ROOM_MIX]     = 0.38f;
        smooth = target;
    }

    void init_spatial() {
        size_t max_itd = static_cast<size_t>(sr * 0.006) + 32;
        itd_l.init(max_itd);
        itd_r.init(max_itd);

        const float scale = static_cast<float>(sr / 48000.0);
        const size_t base_l[4] = {1091, 1499, 1933, 2411};
        const size_t base_r[4] = {1151, 1559, 1999, 2477};
        const float fb[4]      = {0.68f, 0.64f, 0.61f, 0.58f};
        const float damp[4]    = {0.32f, 0.40f, 0.48f, 0.55f};
        for (int i = 0; i < 4; ++i) {
            diff_l[i].init(static_cast<size_t>(base_l[i] * scale) + 16, fb[i], damp[i]);
            diff_r[i].init(static_cast<size_t>(base_r[i] * scale) + 16, fb[i], damp[i]);
        }
        air_lp_l = air_lp_r = 0.0f;
        dc_x_l = dc_y_l = dc_x_r = dc_y_r = 0.0f;
    }

    void spawn_voice(int kind, float macro_shift) {
        BubbleVoice* slot = nullptr;
        float oldest_ratio = -1.0f;
        for (auto& v : voices) {
            if (!v.active) {
                slot = &v;
                break;
            }
            float ratio = v.age / std::max(v.life, 1e-4f);
            if (ratio > oldest_ratio) {
                oldest_ratio = ratio;
                slot = &v;
            }
        }
        if (!slot) return;

        float visc = clampf(smooth[P_VISCOSITY], 0.0f, 1.0f);
        float tens = clampf(smooth[P_TENSION], 0.0f, 1.0f);
        float smin = clampf(smooth[P_SIZE_MIN], 0.02f, 0.9f);
        float smax = clampf(std::max(smin + 0.05f, smooth[P_SIZE_MAX]), 0.08f, 1.0f);
        float oct  = clampf(smooth[P_CHIRP_OCT], 0.25f, 4.0f);
        float pop_amt = clampf(smooth[P_POP_AMOUNT], 0.0f, 1.0f);
        int regime = static_cast<int>(std::lround(clampf(smooth[P_REGIME], 0.0f, 3.0f)));

        float r_norm = smin + (smax - smin) * std::pow(rng.uni(), 1.35f);
        float radius_mm = 0.35f + r_norm * 9.5f; // ~0.35 mm .. 9.85 mm

        // Minnaert-like inverse-radius scaling with regime adjustments
        float regime_scale = 1.0f;
        if (regime == 1) regime_scale = 1.45f;      // foam: higher, tighter
        else if (regime == 2) regime_scale = 1.85f; // soap: thin-film shimmer
        else if (regime == 3) regime_scale = 0.68f; // cave: deeper resonance

        float base_f = (2600.0f / std::pow(radius_mm, 0.82f)) * regime_scale;
        base_f = 0.82f * base_f + 0.18f * coupled_freq_hz;
        base_f *= std::pow(2.0f, macro_shift * 0.45f);

        float sweep_ratio = std::pow(2.0f, oct * (0.35f + 0.65f * rng.uni()));
        if (kind == 0) {
            // Sub floor bubble: slow upward pinch-off
            base_f = clampf(base_f * 0.38f, 75.0f, 420.0f);
            slot->f_start = base_f * 0.78f;
            slot->f_end   = base_f * (1.12f + 0.25f * oct);
            slot->life    = 0.14f + 0.26f * r_norm + 0.12f * visc;
            slot->damp    = 7.0f + 14.0f * visc;
            slot->amp     = 0.24f * clampf(smooth[P_SUB_MIX], 0.0f, 1.0f);
        } else if (kind == 2) {
            // Micro fizz / foam
            base_f = clampf(base_f * 2.4f, 1800.0f, 11500.0f);
            slot->f_start = base_f;
            slot->f_end   = base_f * (1.05f + 0.35f * rng.uni());
            slot->life    = 0.012f + 0.035f * rng.uni();
            slot->damp    = 65.0f + 90.0f * (1.0f - visc * 0.4f);
            slot->amp     = 0.09f * clampf(smooth[P_FIZZ_MIX], 0.0f, 1.0f);
        } else if (kind == 3 || regime == 2) {
            // Soap bubble: delicate film beating + soft pop
            base_f = clampf(base_f * 1.15f, 380.0f, 4800.0f);
            slot->f_start = base_f * 0.96f;
            slot->f_end   = base_f * (1.04f + 0.18f * tens);
            slot->life    = 0.08f + 0.22f * rng.uni();
            slot->damp    = 5.5f + 9.0f * (1.0f - tens * 0.5f);
            slot->amp     = 0.15f;
        } else {
            // Mid percolation bubble
            base_f = clampf(base_f, 220.0f, 3600.0f);
            slot->f_start = base_f * 0.86f;
            slot->f_end   = base_f * std::min(sweep_ratio, 2.2f);
            slot->life    = 0.045f + 0.16f * r_norm + 0.06f * visc;
            slot->damp    = 14.0f + 26.0f * visc;
            slot->amp     = 0.19f;
        }

        coupled_freq_hz = 0.85f * coupled_freq_hz + 0.15f * slot->f_end;

        slot->active = true;
        slot->age = 0.0f;
        slot->phase = rng.uni() * kTwoPi;
        slot->film_phase = rng.uni() * kTwoPi;
        slot->depth = std::pow(rng.uni(), 0.85f);
        slot->azimuth = clampf(rng.bip() * (0.45f + 0.55f * clampf(smooth[P_DEPTH_SPREAD], 0.0f, 1.0f)), -1.0f, 1.0f);
        slot->tension_mod = 0.008f + 0.03f * tens;
        slot->pop_env = (kind == 3 || regime == 2) ? (0.35f * pop_amt) : (0.12f * pop_amt);
        slot->pop_lp = 0.0f;
        slot->lp_state = 0.0f;
    }
};

static const synaps_dsp_param_info_t g_params[kNumParams] = {
    { P_RATE_HZ,      "rate_hz",      "Rate Hz",      "Hz",   "Hydro",   0.5f,  36.0f, 6.0f,  0.1f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { P_CHIRP_OCT,    "chirp_oct",    "Chirp Oct",    "oct",  "Hydro",   0.25f, 4.0f,  1.6f,  0.05f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_VISCOSITY,    "viscosity",    "Viscosity",    "norm", "Hydro",   0.0f,  1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_JITTER,       "jitter",       "Jitter",       "norm", "Hydro",   0.0f,  1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_WET,          "wet",          "Wet",          "norm", "Mix",     0.0f,  1.0f,  0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_LEVEL,        "level",        "Level",        "norm", "Out",     0.0f,  1.0f,  0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_REGIME,       "regime",       "Regime",       "idx",  "Physics", 0.0f,  3.0f,  0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_BURST_RATE,   "burst_rate",   "Burst Rate",   "norm", "Physics", 0.0f,  1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_SIZE_MIN,     "size_min",     "Size Min",     "norm", "Physics", 0.0f,  0.9f,  0.15f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_SIZE_MAX,     "size_max",     "Size Max",     "norm", "Physics", 0.1f,  1.0f,  0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_TENSION,      "tension",      "Tension",      "norm", "Physics", 0.0f,  1.0f,  0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_DRIFT,        "drift",        "Drift",        "norm", "Macro",   0.0f,  1.0f,  0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_SUB_MIX,      "sub_mix",      "Sub Mix",      "norm", "Voices",  0.0f,  1.0f,  0.60f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_FIZZ_MIX,     "fizz_mix",     "Fizz Mix",     "norm", "Voices",  0.0f,  1.0f,  0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_POP_AMOUNT,   "pop_amount",   "Pop Amount",   "norm", "Voices",  0.0f,  1.0f,  0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_DEPTH_SPREAD, "depth_spread", "Depth Spread", "norm", "Space",   0.0f,  1.0f,  0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_ROOM_MIX,     "room_mix",     "Room Mix",     "norm", "Space",   0.0f,  1.0f,  0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

synaps_dsp_status_t bubbles_create(double sample_rate, uint32_t max_block, synaps_dsp_instance_t** out_inst) {
    if (!out_inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new BubblesInstance();
    inst->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    inst->max_block = max_block ? max_block : 512;
    inst->reset_defaults();
    inst->init_spatial();
    *out_inst = reinterpret_cast<synaps_dsp_instance_t*>(inst);
    return SYNAPS_DSP_OK;
}

void bubbles_destroy(synaps_dsp_instance_t* handle) {
    delete reinterpret_cast<BubblesInstance*>(handle);
}

synaps_dsp_status_t bubbles_reset(synaps_dsp_instance_t* handle, uint64_t seed) {
    auto* inst = reinterpret_cast<BubblesInstance*>(handle);
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = seed ? seed : 1256665523ULL;
    inst->rng = SplitMix64(inst->seed);
    for (auto& v : inst->voices) v.active = false;
    inst->macro_phase_slow = 0.0f;
    inst->macro_phase_med = 0.0f;
    inst->burst_gate = 0.3f;
    inst->burst_timer = 0.0f;
    inst->spawn_accum = 0.0f;
    inst->fizz_accum = 0.0f;
    inst->coupled_freq_hz = 220.0f;
    inst->smooth = inst->target;
    inst->init_spatial();
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t bubbles_set_sample_rate(synaps_dsp_instance_t* handle, double sample_rate, uint32_t max_block) {
    auto* inst = reinterpret_cast<BubblesInstance*>(handle);
    if (!inst || sample_rate <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sample_rate;
    if (max_block > 0) inst->max_block = max_block;
    inst->init_spatial();
    return SYNAPS_DSP_OK;
}

void bubbles_get_io_spec(const synaps_dsp_instance_t* handle, synaps_dsp_io_spec_t* out_spec) {
    (void)handle;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->mod_inputs = 1;
    out_spec->mod_outputs = 0;
}

uint32_t bubbles_param_count(const synaps_dsp_instance_t*) { return kNumParams; }

synaps_dsp_status_t bubbles_get_param_info(const synaps_dsp_instance_t*, uint32_t index, synaps_dsp_param_info_t* out_info) {
    if (!out_info || index >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t bubbles_set_param(synaps_dsp_instance_t* handle, uint32_t index, float value) {
    auto* inst = reinterpret_cast<BubblesInstance*>(handle);
    if (!inst || index >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    const auto& info = g_params[index];
    inst->target[index] = clampf(value, info.min_val, info.max_val);
    return SYNAPS_DSP_OK;
}

float bubbles_get_param(const synaps_dsp_instance_t* handle, uint32_t index) {
    const auto* inst = reinterpret_cast<const BubblesInstance*>(handle);
    if (!inst || index >= kNumParams) return 0.0f;
    return inst->target[index];
}

synaps_dsp_status_t bubbles_process(synaps_dsp_instance_t* handle, const synaps_dsp_process_ctx* ctx) {
    auto* inst = reinterpret_cast<BubblesInstance*>(handle);
    if (!inst || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    const uint32_t num_frames = ctx->num_frames;
    const float sr = static_cast<float>(inst->sr);
    const float dt = 1.0f / sr;
    const float param_alpha = 1.0f - std::exp(-dt * 45.0f);
    const float dc_alpha = 1.0f - std::exp(-kTwoPi * 18.0f * dt);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];

    float rate_mod = 0.0f;
    if (ctx->mod_in && ctx->mod_in[0] && num_frames > 0) {
        rate_mod = clampf(ctx->mod_in[0][0], -1.0f, 1.0f);
    }

    for (uint32_t n = 0; n < num_frames; ++n) {
        for (uint32_t i = 0; i < kNumParams; ++i) {
            inst->smooth[i] += (inst->target[i] - inst->smooth[i]) * param_alpha;
        }

        float drift = clampf(inst->smooth[P_DRIFT], 0.0f, 1.0f);
        inst->macro_phase_slow += (0.025f + 0.09f * drift) * dt;
        inst->macro_phase_med  += (0.14f  + 0.45f * drift) * dt;
        if (inst->macro_phase_slow >= 1.0f) inst->macro_phase_slow -= 1.0f;
        if (inst->macro_phase_med  >= 1.0f) inst->macro_phase_med  -= 1.0f;

        float macro_lfo = 0.65f * std::sin(kTwoPi * inst->macro_phase_slow)
                        + 0.35f * std::sin(kTwoPi * inst->macro_phase_med);

        float burst_rate = clampf(inst->smooth[P_BURST_RATE], 0.0f, 1.0f);
        if (inst->burst_timer <= 0.0f) {
            float seg_dur = 0.35f + 2.8f * (1.0f - burst_rate) * inst->rng.uni();
            inst->burst_timer = seg_dur;
            float target_gate = (inst->rng.uni() < (0.25f + 0.65f * burst_rate))
                ? (0.45f + 0.55f * inst->rng.uni())
                : (0.06f + 0.14f * inst->rng.uni());
            inst->burst_gate = target_gate;
        }
        inst->burst_timer -= dt;

        float jitter = clampf(inst->smooth[P_JITTER], 0.0f, 1.0f);
        float rate_hz = clampf(inst->smooth[P_RATE_HZ] * std::pow(2.0f, rate_mod * 0.75f), 0.5f, 36.0f);
        float eff_rate = rate_hz * (0.45f + 1.35f * inst->burst_gate)
                               * (1.0f + 0.25f * jitter * macro_lfo);

        inst->spawn_accum += eff_rate * dt;
        while (inst->spawn_accum >= 1.0f) {
            inst->spawn_accum -= 1.0f;
            float u = inst->rng.uni();
            int regime = static_cast<int>(std::lround(clampf(inst->smooth[P_REGIME], 0.0f, 3.0f)));
            int kind = 1;
            if (regime == 2) {
                kind = (u < 0.72f) ? 3 : 1;
            } else if (u < 0.22f * clampf(inst->smooth[P_SUB_MIX], 0.0f, 1.0f)) {
                kind = 0;
            } else if (u > 0.85f) {
                kind = 3;
            }
            inst->spawn_voice(kind, macro_lfo);
        }

        float fizz_rate = (18.0f + 180.0f * clampf(inst->smooth[P_FIZZ_MIX], 0.0f, 1.0f))
                        * (0.3f + 0.7f * inst->burst_gate);
        inst->fizz_accum += fizz_rate * dt;
        while (inst->fizz_accum >= 1.0f) {
            inst->fizz_accum -= 1.0f;
            inst->spawn_voice(2, macro_lfo);
        }

        float dry_l = 0.0f, dry_r = 0.0f;
        float depth_spread = clampf(inst->smooth[P_DEPTH_SPREAD], 0.0f, 1.0f);

        for (auto& v : inst->voices) {
            if (!v.active) continue;
            v.age += dt;
            if (v.age >= v.life) {
                v.active = false;
                continue;
            }

            float t = v.age / v.life;
            float atk = std::min(1.0f, v.age / 0.004f);
            float env = atk * std::exp(-v.damp * t);

            float freq = v.f_start + (v.f_end - v.f_start) * (1.0f - std::exp(-3.2f * t));
            float fm = 1.0f + v.tension_mod * std::sin(v.film_phase);
            v.phase += kTwoPi * (freq * fm) * dt;
            v.film_phase += kTwoPi * (7.0f + 19.0f * v.depth) * dt;
            if (v.phase >= kTwoPi) v.phase -= kTwoPi;
            if (v.film_phase >= kTwoPi) v.film_phase -= kTwoPi;

            float sig = std::sin(v.phase) * env;
            if (v.kind == 3) {
                float film_gain = 0.34f; sig += film_gain * std::sin(v.phase * 1.49f + 0.4f * v.film_phase) * env;
            }

            if (v.pop_env > 1e-4f) {
                float noise = inst->rng.bip();
                v.pop_lp += (noise - v.pop_lp) * (1.0f - std::exp(-dt * 2800.0f));
                sig += v.pop_lp * v.pop_env * std::exp(-v.age * 160.0f);
            }

            float dist_atten = 1.0f / (1.0f + 1.35f * v.depth * depth_spread);
            float lp_cut = 14000.0f * std::pow(0.18f, v.depth * depth_spread);
            float lp_a = 1.0f - std::exp(-kTwoPi * lp_cut * dt);
            v.lp_state += (sig - v.lp_state) * lp_a;
            v.lp_state = sanitize_denormal(v.lp_state);

            float s_out = v.lp_state * v.amp * dist_atten;
            float pan = 0.5f * (v.azimuth + 1.0f);
            dry_l += s_out * std::cos(pan * 1.5707963f);
            dry_r += s_out * std::sin(pan * 1.5707963f);
        }

        float itd_samples = (0.0004f + 0.0032f * depth_spread) * sr;
        inst->itd_l.push(dry_l);
        inst->itd_r.push(dry_r);
        float wet_l = inst->itd_l.read_frac(itd_samples * 0.5f);
        float wet_r = inst->itd_r.read_frac(itd_samples);

        float diff_sum_l = 0.0f, diff_sum_r = 0.0f;
        for (int i = 0; i < 4; ++i) {
            diff_sum_l += inst->diff_l[i].process(wet_l * 0.85f);
            diff_sum_r += inst->diff_r[i].process(wet_r * 0.85f);
        }

        float room_mix = clampf(inst->smooth[P_ROOM_MIX], 0.0f, 1.0f);
        int reg_mix = static_cast<int>(std::lround(clampf(inst->smooth[P_REGIME], 0.0f, 3.0f)));
        if (reg_mix == 3) {
            float cave_a = 1.0f - std::exp(-kTwoPi * 2600.0f * dt);
            inst->air_lp_l += (diff_sum_l - inst->air_lp_l) * cave_a;
            inst->air_lp_r += (diff_sum_r - inst->air_lp_r) * cave_a;
            diff_sum_l = sanitize_denormal(inst->air_lp_l);
            diff_sum_r = sanitize_denormal(inst->air_lp_r);
        }
        float mix_l = wet_l * (1.0f - 0.5f * room_mix) + diff_sum_l * room_mix;
        float mix_r = wet_r * (1.0f - 0.5f * room_mix) + diff_sum_r * room_mix;

        float y_dc_l = mix_l - inst->dc_x_l + (1.0f - dc_alpha) * inst->dc_y_l;
        float y_dc_r = mix_r - inst->dc_x_r + (1.0f - dc_alpha) * inst->dc_y_r;
        inst->dc_x_l = mix_l; inst->dc_y_l = sanitize_denormal(y_dc_l);
        inst->dc_x_r = mix_r; inst->dc_y_r = sanitize_denormal(y_dc_r);

        float wet = clampf(inst->smooth[P_WET], 0.0f, 1.0f);
        float level = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);
        out_l[n] = sanitize_denormal(fast_tanh(y_dc_l * wet * level * 9.5f));
        out_r[n] = sanitize_denormal(fast_tanh(y_dc_r * wet * level * 9.5f));
    }

    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    bubbles_create,
    bubbles_destroy,
    bubbles_reset,
    bubbles_set_sample_rate,
    bubbles_get_io_spec,
    bubbles_param_count,
    bubbles_get_param_info,
    bubbles_set_param,
    bubbles_get_param,
    bubbles_process
};

} // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
