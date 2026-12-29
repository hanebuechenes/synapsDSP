#include "wurmloch.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace synaps::dsp::wurmloch {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

inline float sat_tanh(float x) noexcept {
    const float c = std::clamp(x, -4.f, 4.f);
    const float x2 = c * c;
    return c * (27.f + x2) / (27.f + 9.f * x2);
}

inline float wrap01(float x) noexcept {
    x -= std::floor(x);
    return (x < 0.f) ? (x + 1.f) : x;
}

struct OnePoleLP {
    float z = 0.f;
    float process(float x, float coeff) noexcept {
        z += coeff * (x - z);
        return z;
    }
};

struct SmoothAP {
    std::array<float, 2048> buf{};
    size_t idx = 0;
    float process(float x, size_t delay, float g) noexcept {
        const size_t cap = buf.size();
        const size_t d = std::clamp<size_t>(delay, 16u, cap - 4u);
        const size_t r = (idx + cap - d) % cap;
        const float delayed = buf[r];
        const float v = x - g * delayed;
        buf[idx] = v;
        idx = (idx + 1u) % cap;
        return delayed + g * v;
    }
};

struct WarmPlateTank {
    std::array<float, 16384> buf{};
    size_t idx = 0;
    float lp = 0.f;
    float process(float x, float delay_samples, float fb, float damp_hz, float sr) noexcept {
        const size_t cap = buf.size();
        const float d = std::clamp(delay_samples, 320.f, static_cast<float>(cap - 16u));
        const float rpos = static_cast<float>(idx) - d + static_cast<float>(cap * 4u);
        const size_t i0 = static_cast<size_t>(std::floor(rpos)) % cap;
        const size_t i1 = (i0 + 1u) % cap;
        const float frac = rpos - std::floor(rpos);
        const float tap = buf[i0] * (1.f - frac) + buf[i1] * frac;

        const float a = 1.f - std::exp(-kTwoPi * std::clamp(damp_hz, 300.f, 4500.f) / sr);
        lp += a * (tap - lp);
        buf[idx] = sat_tanh(x + std::clamp(fb, 0.f, 0.38f) * lp);
        idx = (idx + 1u) % cap;
        return lp;
    }
};

struct Ladder4Pole {
    float s[4]{0.f, 0.f, 0.f, 0.f};
    void reset() noexcept { s[0] = s[1] = s[2] = s[3] = 0.f; }
    float process(float x, float cutoff_hz, float res, float drive, float sr) noexcept {
        const float fc = std::clamp(cutoff_hz, 30.f, 0.38f * sr);
        const float g = std::tan(kPi * fc / sr);
        const float G = g / (1.f + g);
        const float k = std::clamp(res, 0.f, 1.65f);

        const float G2 = G * G;
        const float G3 = G2 * G;
        const float G4 = G3 * G;
        const float S = G3 * s[0] + G2 * s[1] + G * s[2] + s[3];
        const float comp = 1.f + 0.12f * k;
        const float u = sat_tanh((x * comp - k * S) / (1.f + k * G4) * drive);

        const float v0 = (u - s[0]) * G;
        const float y0 = v0 + s[0];
        s[0] = y0 + v0;

        const float v1 = (y0 - s[1]) * G;
        const float y1 = v1 + s[1];
        s[1] = y1 + v1;

        const float v2 = (y1 - s[2]) * G;
        const float y2 = v2 + s[2];
        s[2] = y2 + v2;

        const float v3 = (y2 - s[3]) * G;
        const float y3 = v3 + s[3];
        s[3] = y3 + v3;

        return y3;
    }
};

struct EngineState {
    double sr = 48000.0;
    Params params{};
    std::array<float, 4> ph_saw{};
    std::array<float, 4> ph_pls{};
    float ph_sub = 0.f;
    float ph_lfo1 = 0.f;
    float ph_lfo2 = 0.25f;
    float amp_env = 0.f;
    float flt_env = 0.f;
    float sm_pitch = 0.f;
    float sm_gain = 0.8f;
    bool gate_on = false;
    bool initialized = false;
    float vel = 1.f;
    uint32_t rng = 0x57524D31u;

    Ladder4Pole lad_l{}, lad_r{};
    OnePoleLP sub_lp{}, xover_l{}, xover_r{}, os_lp_l{}, os_lp_r{}, tank_in_l{}, tank_in_r{}, dc_l{}, dc_r{};
    SmoothAP ap_l1{}, ap_l2{}, ap_r1{}, ap_r2{};
    WarmPlateTank tank_l{}, tank_r{};
};

EngineState& state_for(const WurmlochModule* mod) noexcept {
    static EngineState states[16];
    const uintptr_t key = reinterpret_cast<uintptr_t>(mod);
    return states[(key >> 4) & 15u];
}

} // namespace

float WurmlochModule::poly_blep(float t, float dt) noexcept {
    if (dt <= 0.f) return 0.f;
    if (t < dt) {
        t /= dt;
        return t + t - t * t - 1.f;
    }
    if (t > 1.f - dt) {
        t = (t - 1.f) / dt;
        return t * t + t + t + 1.f;
    }
    return 0.f;
}

float WurmlochModule::fast_tanh(float x) noexcept { return sat_tanh(x); }

float WurmlochModule::render_osc_saw_pwm(float& phase, float freq, float pwm, float mix_pwm) noexcept {
    (void)phase; (void)freq; (void)pwm; (void)mix_pwm;
    return 0.f;
}

float WurmlochModule::ChorusDelay::process(float x, float rate_hz, float depth_samples, float sr) noexcept {
    (void)x; (void)rate_hz; (void)depth_samples; (void)sr;
    return 0.f;
}

void WurmlochModule::prepare(double sample_rate, uint32_t max_block) noexcept {
    sr_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    max_block_ = std::max<uint32_t>(1u, max_block);
    auto& st = state_for(this);
    st.sr = sr_;
    reset();
}

void WurmlochModule::set_params(const Params& params) noexcept {
    params_ = params;
    auto& st = state_for(this);
    st.params = params;
    if (!st.initialized) {
        st.sm_pitch = params.pitch_semi;
        st.sm_gain = params.gain;
        st.initialized = true;
    }
}

void WurmlochModule::reset() noexcept {
    auto& st = state_for(this);
    st.ph_saw = {0.03f, 0.29f, 0.57f, 0.83f};
    st.ph_pls = {0.17f, 0.43f, 0.71f, 0.92f};
    st.ph_sub = 0.f;
    st.ph_lfo1 = 0.f;
    st.ph_lfo2 = 0.25f;
    st.amp_env = 0.f;
    st.flt_env = 0.f;
    st.sm_pitch = params_.pitch_semi;
    st.sm_gain = params_.gain;
    st.gate_on = false;
    st.initialized = true;
    st.vel = 1.f;
    st.rng = params_.seed_base ? params_.seed_base : 0x57524D31u;

    st.lad_l.reset();
    st.lad_r.reset();
    st.sub_lp = {}; st.xover_l = {}; st.xover_r = {};
    st.os_lp_l = {}; st.os_lp_r = {}; st.tank_in_l = {}; st.tank_in_r = {};
    st.dc_l = {}; st.dc_r = {};
    st.ap_l1 = {}; st.ap_l2 = {}; st.ap_r1 = {}; st.ap_r2 = {};
    st.tank_l = {}; st.tank_r = {};
}

void WurmlochModule::trigger(bool rising, float vel, uint32_t seed) noexcept {
    auto& st = state_for(this);
    if (seed) st.rng = seed;
    if (rising) {
        st.gate_on = true;
        st.vel = std::clamp(vel, 0.25f, 1.0f);
        st.flt_env = std::max(st.flt_env, 0.65f * st.vel);
    } else {
        st.gate_on = false;
    }
}

void WurmlochModule::process_block(float* out_l, float* out_r, size_t num_frames) noexcept {
    auto& st = state_for(this);
    const Params& pr = st.params;
    const float sr = static_cast<float>(st.sr > 1000.0 ? st.sr : sr_);
    const float inv_sr = 1.f / sr;

    if (!st.initialized) {
        st.sm_pitch = pr.pitch_semi;
        st.sm_gain = pr.gain;
        st.initialized = true;
    }

    const float pitch_c = 1.f - std::exp(-1.f / (0.010f * sr));
    const float gain_c  = 1.f - std::exp(-1.f / (0.012f * sr));
    st.sm_pitch += pitch_c * (pr.pitch_semi - st.sm_pitch);
    st.sm_gain  += gain_c  * (pr.gain - st.sm_gain);

    const float note = std::clamp(st.sm_pitch + 60.f, 24.f, 108.f);
    const float base_hz = std::clamp(440.f * std::pow(2.f, (note - 69.f) / 12.f), 32.7f, 4186.f);

    const float spread = std::clamp(pr.paraphony_spread, 0.f, 1.0f);
    const float morph = std::clamp(pr.topo_morph, 0.f, 1.f);
    const float core_mix = std::clamp(pr.core_mix, 0.f, 1.f);
    const float drift = std::clamp(pr.drift_amt, 0.f, 1.f);
    const float plock = std::clamp(pr.plock_depth, 0.f, 1.f);
    const float space = std::clamp(pr.phase_smear, 0.f, 1.f);
    const float width = std::clamp(pr.ms_width, 0.f, 1.15f);
    const float sub_hz = std::clamp(pr.sub_mono_hz, 55.f, 165.f);
    const float gain = std::clamp(st.sm_gain, 0.f, 1.0f) * 0.92f;

    const uint8_t topo = pr.topology_id % 4u;
    const float interval = (topo == 2u) ? 1.498307f : ((topo == 3u) ? 1.189207f : 1.0f);

    const std::array<float, 4> cents = {
        -9.0f * spread - 1.1f,
        -3.0f * spread - 0.35f,
        +3.0f * spread + 0.35f,
        +9.0f * spread + 1.1f,
    };
    const std::array<float, 4> pan_l = {0.84f, 0.66f, 0.42f, 0.24f};
    const std::array<float, 4> pan_r = {0.24f, 0.42f, 0.66f, 0.84f};

    const float atk_c = 1.f - std::exp(-1.f / (0.014f * sr));
    const float rel_c = 1.f - std::exp(-1.f / (0.28f * sr));
    const float flt_dec_c = 1.f - std::exp(-1.f / (0.38f * sr));
    const float xover_c = 1.f - std::exp(-kTwoPi * 185.f * inv_sr);
    const float sub_lp_c = 1.f - std::exp(-kTwoPi * sub_hz * inv_sr);
    const float os_lp_c = 1.f - std::exp(-kTwoPi * 11200.f * inv_sr);
    const float tank_in_c = 1.f - std::exp(-kTwoPi * 2900.f * inv_sr);
    const float dc_c = 1.f - std::exp(-kTwoPi * 6.f * inv_sr);

    const bool active_gate = st.gate_on || (pr.trig_mode == 0u);

    for (size_t i = 0; i < num_frames; ++i) {
        st.ph_lfo1 = wrap01(st.ph_lfo1 + (0.06f + 0.22f * drift) * inv_sr);
        st.ph_lfo2 = wrap01(st.ph_lfo2 + (0.025f + 0.10f * drift) * inv_sr);
        const float lfo1 = std::sin(kTwoPi * st.ph_lfo1);
        const float lfo2 = std::sin(kTwoPi * st.ph_lfo2);

        const float target_amp = active_gate ? st.vel : 0.f;
        st.amp_env += ((target_amp > st.amp_env) ? atk_c : rel_c) * (target_amp - st.amp_env);
        st.flt_env *= (1.f - flt_dec_c);

        float sum_l = 0.f, sum_r = 0.f;
        const float pwm = std::clamp(0.5f + 0.10f * lfo1 * (0.2f + morph), 0.28f, 0.72f);
        const float pls_mix = (topo == 1u) ? 0.42f : (0.12f + 0.24f * core_mix);

        for (size_t v = 0; v < 4u; ++v) {
            const float voice_mult = (v == 3u) ? interval : 1.f;
            const float f_v = std::clamp(base_hz * voice_mult * std::pow(2.f, cents[v] / 1200.f), 32.f, 7800.f);
            const float dt = std::clamp(f_v * inv_sr, 0.0001f, 0.42f);

            st.ph_saw[v] = wrap01(st.ph_saw[v] + dt);
            float saw = 2.f * st.ph_saw[v] - 1.f;
            saw -= poly_blep(st.ph_saw[v], dt);

            st.ph_pls[v] = wrap01(st.ph_pls[v] + dt);
            float pls = (st.ph_pls[v] < pwm) ? 1.f : -1.f;
            pls += poly_blep(st.ph_pls[v], dt);
            const float t2 = wrap01(st.ph_pls[v] + (1.f - pwm));
            pls -= poly_blep(t2, dt);

            const float osc = (1.f - pls_mix) * saw + pls_mix * pls;
            sum_l += osc * pan_l[v];
            sum_r += osc * pan_r[v];
        }
        sum_l *= 0.42f;
        sum_r *= 0.42f;

        const float sub_f = std::clamp(base_hz * 0.5f, 32.7f, sub_hz);
        st.ph_sub = wrap01(st.ph_sub + sub_f * inv_sr);
        const float sub_mono = st.sub_lp.process(std::sin(kTwoPi * st.ph_sub), sub_lp_c);

        const float cutoff_norm = std::clamp(0.08f + 0.34f * morph + 0.28f * st.flt_env + 0.03f * lfo2, 0.03f, 0.74f);
        const float cutoff_hz = 120.f + cutoff_norm * 5600.f;
        const float res = 0.10f + 0.55f * plock * (0.3f + 0.7f * morph);
        const float drive = 1.02f + 0.55f * core_mix;

        const float f_l = st.os_lp_l.process(st.lad_l.process(sum_l + 0.22f * sub_mono, cutoff_hz, res, drive, sr), os_lp_c);
        const float f_r = st.os_lp_r.process(st.lad_r.process(sum_r + 0.22f * sub_mono, cutoff_hz, res, drive, sr), os_lp_c);

        const float env_gate = st.amp_env;
        const float core_l = f_l * env_gate;
        const float core_r = f_r * env_gate;

        const float low_l = st.xover_l.process(core_l, xover_c);
        const float low_r = st.xover_r.process(core_r, xover_c);
        const float low_mono = 0.5f * (low_l + low_r) + 0.68f * sub_mono * env_gate;
        const float high_l = core_l - low_l;
        const float high_r = core_r - low_r;

        const float tin_l = st.tank_in_l.process(high_l, tank_in_c);
        const float tin_r = st.tank_in_r.process(high_r, tank_in_c);

        const float d_l = st.ap_l2.process(st.ap_l1.process(tin_l, 487u, 0.24f), 1031u, 0.22f);
        const float d_r = st.ap_r2.process(st.ap_r1.process(tin_r, 563u, 0.24f), 1217u, 0.22f);

        const float t_l = st.tank_l.process(tin_l + 0.20f * d_l, 5400.f, 0.20f + 0.14f * space, 2500.f, sr);
        const float t_r = st.tank_r.process(tin_r + 0.20f * d_r, 6700.f, 0.20f + 0.14f * space, 2500.f, sr);

        const float wet = 0.14f + 0.30f * space;
        float wet_l = (1.f - wet) * high_l + wet * (0.35f * d_l + 0.65f * t_l);
        float wet_r = (1.f - wet) * high_r + wet * (0.35f * d_r + 0.65f * t_r);

        const float mid_h = 0.5f * (wet_l + wet_r);
        const float side_h = 0.5f * (wet_l - wet_r) * (0.72f + 0.42f * width);
        wet_l = mid_h + side_h;
        wet_r = mid_h - side_h;

        const float y_l = sat_tanh((low_mono + wet_l) * gain);
        const float y_r = sat_tanh((low_mono + wet_r) * gain);

        out_l[i] = y_l - st.dc_l.process(y_l, dc_c);
        out_r[i] = y_r - st.dc_r.process(y_r, dc_c);
    }
}

} // namespace synaps::dsp::wurmloch
