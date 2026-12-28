#include "synaps_dsp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kNumParams = 16;
constexpr float kTwoPi = 6.28318530717958647692f;

enum ParamIdx : uint32_t {
    P_PITCH_HZ = 0,
    P_CUTOFF_HZ,
    P_RESO,
    P_MOD,
    P_DECAY_MS,
    P_LEVEL,
    P_CLOCK_DIV,     // 1..16 polymetric divider
    P_RATCHET,       // 0..1 sub-division ratcheting
    P_SWING_DRIFT,   // 0..1 phase & swing drift
    P_DRIFT_DEPTH,   // 0..1 long-term pitch/clock evolution
    P_TAPE_WOW,      // 0..1 tape wow/flutter & saturation
    P_ECHO_TAPS,     // 0..1 multi-tap echo density/feedback
    P_RESONATOR,     // 0..1 metallic comb/modal resonance
    P_LAYER_MIX,     // 0..1 osc core vs temporal echo/comb
    P_DEPTH_SPREAD,  // 0..1 ITD/ILD & distance damping
    P_ROOM_MIX       // 0..1 stereo diffuser tail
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
    explicit SplitMix64(uint64_t seed = 1337ULL) : state(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    uint64_t next() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    float uni() { return static_cast<float>((next() >> 40) & 0x00ffffffULL) / 16777216.0f; }
    float bip() { return uni() * 2.0f - 1.0f; }
};

struct DelayLine {
    std::vector<float> buf;
    size_t write_idx = 0;
    void init(size_t n) {
        buf.assign(std::max<size_t>(n, 32), 0.0f);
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

struct SvfFilter {
    float lp = 0.0f, bp = 0.0f;
    void reset() { lp = bp = 0.0f; }
    float process_lp(float x, float cutoff_hz, float reso, float sr) {
        float f = 2.0f * std::sin(kTwoPi * clampf(cutoff_hz, 20.0f, sr * 0.45f) / (2.0f * sr));
        float q = 1.0f - clampf(reso, 0.0f, 0.92f) * 0.92f;
        float hp = x - lp - q * bp;
        bp = sanitize_denormal(bp + f * hp);
        lp = sanitize_denormal(lp + f * bp);
        return lp;
    }
};

struct ChronoInstance {
    double sr = 48000.0;
    uint32_t max_block = 512;
    uint64_t seed = 1337ULL;
    SplitMix64 rng{1337ULL};

    std::array<float, kNumParams> target{};
    std::array<float, kNumParams> smooth{};

    // Oscillators & envelopes
    float phase_main = 0.0f;
    float phase_sub = 0.0f;
    float phase_det = 0.0f;
    float phase_fm = 0.0f;
    float env = 0.0f;
    float gate_hold = 0.0f;
    float note_freq = 220.0f;
    float target_freq = 220.0f;

    // Polyrhythmic clock & macro drift
    float clock_phase = 0.0f;
    float drift_slow = 0.0f;
    float drift_med = 0.0f;
    int step_idx = 0;

    // Filters, tape echo & stereo resonator
    SvfFilter filt_l, filt_r;
    DelayLine tape_l, tape_r;
    DelayLine comb_l, comb_r;
    float comb_lp_l = 0.0f, comb_lp_r = 0.0f;
    float dc_xl = 0.0f, dc_yl = 0.0f;
    float dc_xr = 0.0f, dc_yr = 0.0f;

    void reset_defaults() {
        target[P_PITCH_HZ]     = 220.0f;
        target[P_CUTOFF_HZ]    = 1800.0f;
        target[P_RESO]         = 0.35f;
        target[P_MOD]          = 0.45f;
        target[P_DECAY_MS]     = 360.0f;
        target[P_LEVEL]        = 0.75f;
        target[P_CLOCK_DIV]    = 4.0f;
        target[P_RATCHET]      = 0.25f;
        target[P_SWING_DRIFT]  = 0.35f;
        target[P_DRIFT_DEPTH]  = 0.40f;
        target[P_TAPE_WOW]     = 0.38f;
        target[P_ECHO_TAPS]    = 0.55f;
        target[P_RESONATOR]    = 0.42f;
        target[P_LAYER_MIX]    = 0.58f;
        target[P_DEPTH_SPREAD] = 0.72f;
        target[P_ROOM_MIX]     = 0.45f;
        smooth = target;
        note_freq = target_freq = target[P_PITCH_HZ];
    }

    void init_buffers() {
        size_t tape_n = static_cast<size_t>(sr * 2.2) + 64;
        tape_l.init(tape_n);
        tape_r.init(tape_n);
        comb_l.init(static_cast<size_t>(sr * 0.06) + 32);
        comb_r.init(static_cast<size_t>(sr * 0.065) + 32);
        filt_l.reset();
        filt_r.reset();
        comb_lp_l = comb_lp_r = 0.0f;
        dc_xl = dc_yl = dc_xr = dc_yr = 0.0f;
    }

    void trigger_step(float macro_drift) {
        static const float scale_ratios[6] = {1.0f, 1.1892f, 1.3348f, 1.4983f, 1.7818f, 2.0f};
        int idx = (step_idx + static_cast<int>(rng.uni() * 3.0f)) % 6;
        float oct_shift = (rng.uni() < 0.22f * clampf(smooth[P_DRIFT_DEPTH], 0.0f, 1.0f)) ? 0.5f : 1.0f;
        target_freq = clampf(smooth[P_PITCH_HZ] * scale_ratios[idx] * oct_shift * std::pow(2.0f, macro_drift * 0.15f), 28.0f, 4200.0f);
        env = std::max(env, 0.72f);
        gate_hold = 0.015f + 0.08f * rng.uni();
        step_idx = (step_idx + 1) % 64;
    }
};

static const synaps_dsp_param_info_t g_params[kNumParams] = {
    { P_PITCH_HZ,     "pitch_hz",     "Pitch Hz",     "Hz",   "Osc",       32.0f, 4000.0f,  220.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { P_CUTOFF_HZ,    "cutoff_hz",    "Cutoff Hz",    "Hz",   "Filter",    80.0f, 12000.0f, 1800.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { P_RESO,         "reso",         "Resonance",    "",     "Filter",    0.0f,  0.9f,     0.35f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_MOD,          "mod",          "Mod Depth",    "",     "Mod",       0.0f,  1.0f,     0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_DECAY_MS,     "decay_ms",     "Decay ms",     "ms",   "Env",       15.0f, 2500.0f,  360.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { P_LEVEL,        "level",        "Level",        "",     "Output",    0.0f,  1.0f,     0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_CLOCK_DIV,    "clock_div",    "Clock Div",    "div",  "Time",      1.0f,  16.0f,    4.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_RATCHET,      "ratchet",      "Ratchet",      "",     "Time",      0.0f,  1.0f,     0.25f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_SWING_DRIFT,  "swing_drift",  "Swing Drift",  "",     "Time",      0.0f,  1.0f,     0.35f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_DRIFT_DEPTH,  "drift_depth",  "Drift Depth",  "",     "Drift",     0.0f,  1.0f,     0.40f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_TAPE_WOW,     "tape_wow",     "Tape Wow",     "",     "Tape",      0.0f,  1.0f,     0.38f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_ECHO_TAPS,    "echo_taps",    "Echo Taps",    "",     "Echo",      0.0f,  1.0f,     0.55f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_RESONATOR,    "resonator",    "Resonator",    "",     "Space",     0.0f,  1.0f,     0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_LAYER_MIX,    "layer_mix",    "Layer Mix",    "",     "Mix",       0.0f,  1.0f,     0.58f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_DEPTH_SPREAD, "depth_spread", "Depth Spread", "",     "Space",     0.0f,  1.0f,     0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { P_ROOM_MIX,     "room_mix",     "Room Mix",     "",     "Space",     0.0f,  1.0f,     0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

synaps_dsp_status_t chrono_create(double sample_rate, uint32_t max_block, synaps_dsp_instance_t** out_inst) {
    if (!out_inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new ChronoInstance();
    inst->sr = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    inst->max_block = max_block ? max_block : 512;
    inst->reset_defaults();
    inst->init_buffers();
    *out_inst = reinterpret_cast<synaps_dsp_instance_t*>(inst);
    return SYNAPS_DSP_OK;
}

void chrono_destroy(synaps_dsp_instance_t* handle) {
    delete reinterpret_cast<ChronoInstance*>(handle);
}

synaps_dsp_status_t chrono_reset(synaps_dsp_instance_t* handle, uint64_t seed) {
    auto* inst = reinterpret_cast<ChronoInstance*>(handle);
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = seed ? seed : 1337ULL;
    inst->rng = SplitMix64(inst->seed);
    inst->phase_main = inst->phase_sub = inst->phase_det = inst->phase_fm = 0.0f;
    inst->clock_phase = inst->drift_slow = inst->drift_med = 0.0f;
    inst->env = 0.25f;
    inst->gate_hold = 0.0f;
    inst->step_idx = 0;
    inst->smooth = inst->target;
    inst->note_freq = inst->target_freq = inst->target[P_PITCH_HZ];
    inst->init_buffers();
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t chrono_set_sample_rate(synaps_dsp_instance_t* handle, double sample_rate, uint32_t max_block) {
    auto* inst = reinterpret_cast<ChronoInstance*>(handle);
    if (!inst || sample_rate <= 1000.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sample_rate;
    if (max_block > 0) inst->max_block = max_block;
    inst->init_buffers();
    return SYNAPS_DSP_OK;
}

void chrono_get_io_spec(const synaps_dsp_instance_t* handle, synaps_dsp_io_spec_t* out_spec) {
    (void)handle;
    if (!out_spec) return;
    std::memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->mod_inputs = 4;
    out_spec->mod_outputs = 0;
}

uint32_t chrono_param_count(const synaps_dsp_instance_t*) { return kNumParams; }

synaps_dsp_status_t chrono_get_param_info(const synaps_dsp_instance_t*, uint32_t index, synaps_dsp_param_info_t* out_info) {
    if (!out_info || index >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t chrono_set_param(synaps_dsp_instance_t* handle, uint32_t index, float value) {
    auto* inst = reinterpret_cast<ChronoInstance*>(handle);
    if (!inst || index >= kNumParams) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->target[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

float chrono_get_param(const synaps_dsp_instance_t* handle, uint32_t index) {
    const auto* inst = reinterpret_cast<const ChronoInstance*>(handle);
    if (!inst || index >= kNumParams) return 0.0f;
    return inst->target[index];
}

synaps_dsp_status_t chrono_process(synaps_dsp_instance_t* handle, const synaps_dsp_process_ctx* ctx) {
    auto* inst = reinterpret_cast<ChronoInstance*>(handle);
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

    float mod_pitch  = (ctx->mod_in && ctx->mod_in[0] && num_frames) ? clampf(ctx->mod_in[0][0], -1.0f, 1.0f) : 0.0f;
    float mod_rate   = (ctx->mod_in && ctx->mod_in[1] && num_frames) ? clampf(ctx->mod_in[1][0], -1.0f, 1.0f) : 0.0f;
    float mod_timbre = (ctx->mod_in && ctx->mod_in[2] && num_frames) ? clampf(ctx->mod_in[2][0], -1.0f, 1.0f) : 0.0f;
    float mod_space  = (ctx->mod_in && ctx->mod_in[3] && num_frames) ? clampf(ctx->mod_in[3][0], -1.0f, 1.0f) : 0.0f;

    uint32_t ev_idx = 0;

    for (uint32_t n = 0; n < num_frames; ++n) {
        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= n) {
            const auto& ev = ctx->events[ev_idx++];
            if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON || ev.type == SYNAPS_DSP_EVENT_GATE) {
                if (ev.data1 > 0.0f && ev.data1 < 128.0f) {
                    inst->target_freq = 440.0f * std::pow(2.0f, (ev.data1 - 69.0f) / 12.0f);
                }
                inst->env = 1.0f;
                inst->gate_hold = 0.08f;
            }
        }

        for (uint32_t i = 0; i < kNumParams; ++i) {
            inst->smooth[i] += (inst->target[i] - inst->smooth[i]) * param_alpha;
        }

        float drift_depth = clampf(inst->smooth[P_DRIFT_DEPTH], 0.0f, 1.0f);
        inst->drift_slow += (0.015f + 0.06f * drift_depth) * dt;
        inst->drift_med  += (0.09f  + 0.35f * drift_depth) * dt;
        if (inst->drift_slow >= 1.0f) inst->drift_slow -= 1.0f;
        if (inst->drift_med  >= 1.0f) inst->drift_med  -= 1.0f;
        float macro_drift = 0.7f * std::sin(kTwoPi * inst->drift_slow) + 0.3f * std::sin(kTwoPi * inst->drift_med);

        float div = std::max(1.0f, inst->smooth[P_CLOCK_DIV]);
        float ratchet = clampf(inst->smooth[P_RATCHET], 0.0f, 1.0f);
        float swing = clampf(inst->smooth[P_SWING_DRIFT], 0.0f, 1.0f);
        float clk_hz = clampf((2.133f * (1.0f + ratchet * 2.5f) / (div * 0.25f)) * std::pow(2.0f, mod_rate * 0.5f), 0.35f, 24.0f);
        float swing_mod = 1.0f + 0.22f * swing * std::sin(kTwoPi * inst->drift_med);
        inst->clock_phase += clk_hz * swing_mod * dt;
        if (inst->clock_phase >= 1.0f) {
            inst->clock_phase -= 1.0f;
            inst->trigger_step(macro_drift);
        }

        float slew = 1.0f - std::exp(-dt * (2.5f + 12.0f * (1.0f - swing)));
        inst->note_freq += (inst->target_freq - inst->note_freq) * slew;

        float decay_s = std::max(0.02f, inst->smooth[P_DECAY_MS] * 0.001f);
        if (inst->gate_hold > 0.0f) {
            inst->gate_hold -= dt;
        } else {
            inst->env *= std::exp(-dt / decay_s);
        }
        inst->env = sanitize_denormal(inst->env);

        float wow = clampf(inst->smooth[P_TAPE_WOW], 0.0f, 1.0f);
        float wow_ratio = 1.0f + 0.018f * wow * macro_drift;
        float f_base = clampf(inst->note_freq * std::pow(2.0f, mod_pitch * 0.5f) * wow_ratio, 24.0f, 6000.0f);

        float mod_amt = clampf(inst->smooth[P_MOD] + mod_timbre * 0.35f, 0.0f, 1.5f);
        inst->phase_fm   += kTwoPi * (f_base * 1.5f) * dt;
        inst->phase_main += kTwoPi * (f_base + f_base * 0.28f * mod_amt * std::sin(inst->phase_fm)) * dt;
        inst->phase_sub  += kTwoPi * (f_base * 0.5f) * dt;
        inst->phase_det  += kTwoPi * (f_base * (1.006f + 0.012f * drift_depth * macro_drift)) * dt;
        for (float* ph : {&inst->phase_fm, &inst->phase_main, &inst->phase_sub, &inst->phase_det}) {
            if (*ph >= kTwoPi) *ph -= kTwoPi;
        }

        float core = (0.55f * std::sin(inst->phase_main)
                    + 0.30f * std::sin(inst->phase_det)
                    + 0.35f * std::sin(inst->phase_sub)) * (0.20f + 0.80f * inst->env);
        core = fast_tanh(core * (0.65f + 0.75f * wow));

        float cutoff = clampf(inst->smooth[P_CUTOFF_HZ] * std::pow(2.0f, mod_timbre * 0.7f + 0.35f * macro_drift), 60.0f, 14000.0f);
        float reso = clampf(inst->smooth[P_RESO], 0.0f, 0.9f);
        float dry_l = inst->filt_l.process_lp(core * (0.75f + 0.25f * std::cos(inst->drift_slow * kTwoPi)), cutoff, reso, sr);
        float dry_r = inst->filt_r.process_lp(core * (0.75f + 0.25f * std::sin(inst->drift_slow * kTwoPi)), cutoff * 0.94f, reso, sr);

        // Multi-tap tape echo & depth/ITD
        float depth = clampf(inst->smooth[P_DEPTH_SPREAD] + mod_space * 0.25f, 0.0f, 1.0f);
        float echo_fb = 0.25f + 0.52f * clampf(inst->smooth[P_ECHO_TAPS], 0.0f, 1.0f);
        float wow_d = (1.0f + 0.006f * wow * std::sin(kTwoPi * inst->drift_med)) * sr;
        float d_l = inst->tape_l.read_frac(0.27f * wow_d);
        float d_r = inst->tape_r.read_frac(0.39f * wow_d);
        float tap2_l = inst->tape_l.read_frac(0.61f * wow_d);
        float tap2_r = inst->tape_r.read_frac(0.73f * wow_d);

        inst->tape_l.push(dry_l + (d_r * 0.65f + tap2_l * 0.35f) * echo_fb);
        inst->tape_r.push(dry_r + (d_l * 0.65f + tap2_r * 0.35f) * echo_fb);

        // Metallic resonator comb layer
        float res_mix = clampf(inst->smooth[P_RESONATOR], 0.0f, 1.0f);
        float c_l = inst->comb_l.read_frac(0.017f * sr);
        float c_r = inst->comb_r.read_frac(0.023f * sr);
        inst->comb_lp_l += (c_l - inst->comb_lp_l) * 0.28f;
        inst->comb_lp_r += (c_r - inst->comb_lp_r) * 0.28f;
        inst->comb_l.push(dry_l * 0.5f + inst->comb_lp_r * (0.45f * res_mix));
        inst->comb_r.push(dry_r * 0.5f + inst->comb_lp_l * (0.45f * res_mix));

        float echo_l = (0.65f * d_l + 0.35f * tap2_l) * (0.5f + 0.5f * depth);
        float echo_r = (0.65f * d_r + 0.35f * tap2_r) * (0.5f + 0.5f * depth);

        float layer_mix = clampf(inst->smooth[P_LAYER_MIX], 0.0f, 1.0f);
        float room_mix = clampf(inst->smooth[P_ROOM_MIX], 0.0f, 1.0f);

        float mix_l = dry_l * (1.0f - 0.55f * layer_mix)
                    + (echo_l * (1.0f - 0.45f * room_mix) + inst->comb_lp_l * res_mix * (0.4f + 0.6f * room_mix)) * layer_mix;
        float mix_r = dry_r * (1.0f - 0.55f * layer_mix)
                    + (echo_r * (1.0f - 0.45f * room_mix) + inst->comb_lp_r * res_mix * (0.4f + 0.6f * room_mix)) * layer_mix;

        float y_dc_l = mix_l - inst->dc_xl + (1.0f - dc_alpha) * inst->dc_yl;
        float y_dc_r = mix_r - inst->dc_xr + (1.0f - dc_alpha) * inst->dc_yr;
        inst->dc_xl = mix_l; inst->dc_yl = sanitize_denormal(y_dc_l);
        inst->dc_xr = mix_r; inst->dc_yr = sanitize_denormal(y_dc_r);

        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);
        out_l[n] = sanitize_denormal(fast_tanh(y_dc_l * lvl * 0.95f));
        out_r[n] = sanitize_denormal(fast_tanh(y_dc_r * lvl * 0.95f));
    }

    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    chrono_create,
    chrono_destroy,
    chrono_reset,
    chrono_set_sample_rate,
    chrono_get_io_spec,
    chrono_param_count,
    chrono_get_param_info,
    chrono_set_param,
    chrono_get_param,
    chrono_process
};

} // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
