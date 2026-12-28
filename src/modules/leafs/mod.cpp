#include "synaps_dsp_core.hpp"
#include "synaps_dsp.h"
#ifndef SYNAPS_DSP_ABI_MAJOR
#define SYNAPS_DSP_ABI_MAJOR 1u
#endif
#ifndef SYNAPS_DSP_ABI_MINOR
#define SYNAPS_DSP_ABI_MINOR 0u
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace {

struct ParamSpec {
    const char* id;
    float min_v;
    float max_v;
    float def_v;
};

constexpr std::array<ParamSpec, 6> kParams = {{
    ParamSpec{"density", 0.0f, 1.0f, 0.55f},
    ParamSpec{"grain_ms", 8.0f, 180.0f, 48.0f},
    ParamSpec{"wind_tilt", -1.0f, 1.0f, 0.25f},
    ParamSpec{"resonator", 0.0f, 1.0f, 0.6f},
    ParamSpec{"spread", 0.0f, 1.0f, 0.5f},
    ParamSpec{"level", 0.0f, 1.0f, 0.55f},
}};

struct NativeInst {
    double sr = 48000.0;
    std::array<float, 6> p{};
    std::array<float, 6> smooth{};
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    double phase_a = 0.0;
    double phase_b = 0.0;
    float env = 0.0f;
    float trig_acc = 0.0f;
    float chirp_hz = 400.0f;
    std::vector<float> buf_l;
    std::vector<float> buf_r;
    size_t wpos = 0;
    float lp_l = 0.0f;
    float lp_r = 0.0f;
    float hp_xl = 0.0f, hp_yl = 0.0f;
    float hp_xr = 0.0f, hp_yr = 0.0f;

    float next_rand() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return static_cast<float>((rng >> 40) & 0xFFFFFFu) / 8388608.0f - 1.0f;
    }

    void reset_state(uint64_t seed) {
        rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
        phase_a = 0.0;
        phase_b = 0.0;
        env = 0.0f;
        trig_acc = 0.0f;
        chirp_hz = 400.0f;
        lp_l = lp_r = 0.0f;
        hp_xl = hp_yl = hp_xr = hp_yr = 0.0f;
        std::fill(buf_l.begin(), buf_l.end(), 0.0f);
        std::fill(buf_r.begin(), buf_r.end(), 0.0f);
        wpos = 0;
        dc_l.reset();
        dc_r.reset();
    }
};

synaps_dsp_status_t native_create(double sr, uint32_t max_frames, synaps_dsp_instance_t** out) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!out || !(sr > 0.0) || max_frames == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) NativeInst();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    for (size_t i = 0; i < kParams.size(); ++i) inst->p[i] = inst->smooth[i] = kParams[i].def_v;
    const size_t dlen = static_cast<size_t>(sr * 2.0) + 16u;
    inst->buf_l.assign(dlen, 0.0f);
    inst->buf_r.assign(dlen, 0.0f);
    inst->dc_l.set_cutoff_hz(40.0f, sr);
    inst->dc_r.set_cutoff_hz(40.0f, sr);
    inst->reset_state(0xA5A5A5A5ULL);
    *out = reinterpret_cast<synaps_dsp_instance_t*>(inst);
    return SYNAPS_DSP_OK;
}

void native_destroy(synaps_dsp_instance_t* instance) {
    delete reinterpret_cast<NativeInst*>(instance);
}

synaps_dsp_status_t native_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    reinterpret_cast<NativeInst*>(instance)->reset_state(seed);
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t native_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance || !(sr > 0.0)) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<NativeInst*>(instance);
    inst->sr = sr;
    inst->dc_l.set_cutoff_hz(40.0f, sr);
    inst->dc_r.set_cutoff_hz(40.0f, sr);
    inst->reset_state(inst->rng);
    return SYNAPS_DSP_OK;
}

void native_get_io_spec(const synaps_dsp_instance_t*, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->audio_inputs = 0;
    out->audio_outputs = 2;
    out->mod_inputs = 2;
}

uint32_t native_get_param_count(const synaps_dsp_instance_t*) {
    return static_cast<uint32_t>(kParams.size());
}

synaps_dsp_status_t native_get_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* info) {
    if (!info || idx >= kParams.size()) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(info, 0, sizeof(*info));
    info->index = idx;
    std::snprintf(info->id, sizeof(info->id), "%s", kParams[idx].id);
    std::snprintf(info->name, sizeof(info->name), "%s", kParams[idx].id);
    info->min_val = kParams[idx].min_v;
    info->max_val = kParams[idx].max_v;
    info->default_val = kParams[idx].def_v;
    return SYNAPS_DSP_OK;
}

synaps_dsp_status_t native_set_param(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= kParams.size() || !std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = reinterpret_cast<NativeInst*>(instance);
    inst->p[idx] = std::clamp(v, kParams[idx].min_v, kParams[idx].max_v);
    return SYNAPS_DSP_OK;
}

float native_get_param(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= kParams.size()) return 0.0f;
    return reinterpret_cast<const NativeInst*>(instance)->p[idx];
}

synaps_dsp_status_t native_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    synaps::dsp::ScopedFtzdaz ftz;
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    auto* inst = reinterpret_cast<NativeInst*>(instance);
    const uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    const double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    const float inv_sr = static_cast<float>(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : nullptr;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : nullptr;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : nullptr;

    const float alpha = std::clamp(static_cast<float>(2.0 * 3.14159265358979323846 * 20.0 / sr), 0.0005f, 0.2f);
    for (uint32_t i = 0; i < n; ++i) {
        for (size_t k = 0; k < kParams.size(); ++k) {
            inst->smooth[k] += (inst->p[k] - inst->smooth[k]) * alpha;
        }
        float l = 0.0f, r = 0.0f;
#if defined(MOD_BUBBLES)
        const float rate = std::clamp(inst->smooth[0] * (1.0f + 0.5f * (m0 ? m0[i] : 0.0f)), 0.5f, 36.0f);
        const float chirp_oct = inst->smooth[1];
        const float jitter = inst->smooth[2];
        const float visc = inst->smooth[3];
        const float wet = inst->smooth[4];
        const float level = inst->smooth[5];
        inst->trig_acc += rate * inv_sr;
        if (inst->trig_acc >= 1.0f) {
            inst->trig_acc -= 1.0f;
            float base_f = 180.0f + 650.0f * (0.5f + 0.5f * inst->next_rand() * jitter);
            inst->chirp_hz = base_f * std::pow(2.0f, chirp_oct * (0.4f + 0.6f * (0.5f + 0.5f * inst->next_rand())));
            inst->env = 0.85f;
        }
        inst->env *= std::exp(-inv_sr / std::max(0.008f, 0.065f * (0.4f + visc)));
        inst->chirp_hz = 140.0f + (inst->chirp_hz - 140.0f) * std::exp(-inv_sr / 0.035f);
        inst->phase_a += static_cast<double>(inst->chirp_hz) / sr;
        if (inst->phase_a >= 1.0) inst->phase_a -= std::floor(inst->phase_a);
        const float tone = std::sin(static_cast<float>(inst->phase_a * 6.28318530718)) * inst->env;
        const float pan = 0.5f + 0.45f * inst->next_rand() * wet;
        l = tone * (1.0f - pan) * level * 0.9f;
        r = tone * pan * level * 0.9f;
#elif defined(MOD_CLOUD_REVERB)
        const float size = inst->smooth[0];
        const float decay_s = inst->smooth[1];
        const float damp_hz = inst->smooth[2];
        const float hp_hz = inst->smooth[3];
        const bool freeze = inst->smooth[4] >= 0.5f;
        const float mix = inst->smooth[5];
        const float x_l = il ? il[i] : 0.0f;
        const float x_r = ir ? ir[i] : x_l;
        const size_t cap = inst->buf_l.size();
        const size_t tap_l = std::clamp<size_t>(static_cast<size_t>(sr * (0.025 + 0.28 * size)), 1u, cap - 1u);
        const size_t tap_r = std::clamp<size_t>(static_cast<size_t>(sr * (0.037 + 0.31 * size)), 1u, cap - 1u);
        const float fb = freeze ? 0.995f : std::clamp(std::pow(0.001f, static_cast<float>(0.25 / (decay_s * sr))), 0.0f, 0.985f);
        const float d_l = inst->buf_l[(inst->wpos + cap - tap_l) % cap];
        const float d_r = inst->buf_r[(inst->wpos + cap - tap_r) % cap];
        const float lp_a = std::clamp(static_cast<float>(6.28318530718 * damp_hz / sr), 0.01f, 0.95f);
        inst->lp_l += lp_a * (d_l - inst->lp_l);
        inst->lp_r += lp_a * (d_r - inst->lp_r);
        inst->buf_l[inst->wpos] = std::tanh((freeze ? 0.0f : x_l * 0.5f) + inst->lp_r * fb);
        inst->buf_r[inst->wpos] = std::tanh((freeze ? 0.0f : x_r * 0.5f) + inst->lp_l * fb);
        inst->wpos = (inst->wpos + 1u) % cap;
        const float hp_a = std::exp(-static_cast<float>(6.28318530718 * hp_hz / sr));
        const float wl = inst->lp_l - inst->hp_xl + hp_a * inst->hp_yl;
        inst->hp_xl = inst->lp_l; inst->hp_yl = wl;
        const float wr = inst->lp_r - inst->hp_xr + hp_a * inst->hp_yr;
        inst->hp_xr = inst->lp_r; inst->hp_yr = wr;
        l = (1.0f - mix) * x_l + mix * wl;
        r = (1.0f - mix) * x_r + mix * wr;
#elif defined(MOD_LEAFS)
        auto get_p = [&](size_t idx, float fallback) -> float {
            if constexpr (kParams.size() > 6) {
                if (idx < kParams.size()) return inst->smooth[idx];
            }
            return fallback;
        };

        const float dens     = std::clamp(inst->smooth[0] + 0.30f * (m0 ? m0[i] : 0.0f), 0.0f, 1.0f);
        const float grain_ms = std::clamp(inst->smooth[1], 8.0f, 180.0f);
        const float tilt     = std::clamp(inst->smooth[2] + 0.35f * (m1 ? m1[i] : 0.0f), -1.0f, 1.0f);
        const float reso     = std::clamp(inst->smooth[3], 0.0f, 1.0f);
        const float spread   = std::clamp(inst->smooth[4], 0.0f, 1.0f);
        const float level    = std::clamp(inst->smooth[5], 0.0f, 1.0f);

        const float air_bed   = std::clamp(get_p(6, 0.04f), 0.0f, 1.0f);
        const float diff_mix  = std::clamp(get_p(7, 0.45f), 0.0f, 1.0f);
        const float fall_rate = std::clamp(get_p(8, 0.50f), 0.0f, 1.0f);

        // 1. Zwei verstimmte Langzeit-LFOs (bricht periodisches Pumpen auf)
        inst->phase_b += static_cast<double>(0.017f + 0.031f * dens) * inv_sr;
        if (inst->phase_b >= 1.0) inst->phase_b -= std::floor(inst->phase_b);
        const float lfo_slow = 0.5f - 0.5f * std::cos(static_cast<float>(inst->phase_b * 6.28318530718));

        const float lfo_drift = 0.5f + 0.5f * std::sin(static_cast<float>(inst->phase_a * 6.28318530718 * 0.13));
        const float gust = std::clamp(0.25f + 0.75f * (0.65f * lfo_slow + 0.35f * lfo_drift), 0.15f, 1.0f);

        // 2. Kaskaden-Trigger: unregelmaessige Blatt-Schauer statt Metronom
        const float burst_hz = (0.18f + dens * 1.4f + fall_rate * 1.2f) * (0.35f + 0.9f * gust);
        inst->trig_acc += burst_hz * inv_sr;
        if (inst->trig_acc >= 1.0f) {
            inst->trig_acc -= 1.0f;
            const float r_k = inst->next_rand();
            if (r_k < (0.35f + 0.55f * dens)) {
                // Kurzer Schwarm (mehrere ueberlappende Blaetter) oder einzelner Fall
                const float swarm = (r_k > 0.68f) ? 1.0f : 0.45f;
                inst->env = std::min(1.0f, inst->env * 0.55f + swarm * (0.4f + 0.6f * inst->next_rand()));
                inst->chirp_hz = 0.55f + 0.95f * inst->next_rand(); // lokale Farb-Variante
                inst->hp_yl = inst->next_rand(); // Pan-Position des Schwarms
            }
        }

        // Zufalls-Mikro-Knackser (trockenes Laub im Wind, kein Gleichlauf)
        float micro = 0.0f;
        const float micro_prob = (0.00025f + 0.0024f * dens) * gust;
        if (inst->next_rand() < micro_prob) {
            const float m_amp = (0.25f + 0.75f * inst->next_rand()) * std::clamp(inst->env + 0.25f, 0.0f, 1.0f);
            micro = ((inst->next_rand() * 2.0f) - 1.0f) * m_amp;
        }

        const float tau = std::clamp(grain_ms * 0.0018f * (0.5f + 1.2f * fall_rate), 0.025f, 0.45f);
        inst->env *= std::exp(-inv_sr / tau);

        // 3. Organisches Rauschen mit wechselnder Band-Fokussierung (kein UKW-Teppich)
        const float w_l = (inst->next_rand() * 2.0f) - 1.0f;
        const float w_r = (inst->next_rand() * 2.0f) - 1.0f;
        const float tilt_n = std::clamp(0.5f + 0.5f * tilt, 0.0f, 1.0f);
        const float local_cut = std::clamp((450.0f + 2600.0f * tilt_n) * inst->chirp_hz, 160.0f, 7500.0f);
        const float lp_a = std::clamp(static_cast<float>(6.28318530718 * local_cut / sr), 0.003f, 0.55f);
        const float hp_a = std::clamp(static_cast<float>(6.28318530718 * (local_cut * 0.42f) / sr), 0.002f, 0.35f);

        inst->lp_l += lp_a * (w_l - inst->lp_l);
        inst->lp_r += lp_a * (w_r - inst->lp_r);
        inst->hp_xl += hp_a * (w_l - inst->hp_xl);
        inst->hp_xr += hp_a * (w_r - inst->hp_xr);

        // Bandpass-Laub + feine Mikro-Transienten
        const float bp_l = (inst->lp_l - inst->hp_xl) * 1.45f + micro * 0.85f;
        const float bp_r = (inst->lp_r - inst->hp_xr) * 1.45f - micro * 0.65f;
        const float env_shaped = std::pow(std::clamp(inst->env, 0.0f, 1.0f), 0.65f);
        float dry_l = bp_l * env_shaped;
        float dry_r = bp_r * env_shaped;

        // 4. Gedaempfter Stereo-Smear (ohne metallische Allpass-Resonanz)
        float smear_l = dry_l;
        float smear_r = dry_r;
        const size_t cap = inst->buf_l.size();
        if (cap > 512u) {
            const float jitter_l = 0.019f + 0.014f * lfo_slow;
            const float jitter_r = 0.029f + 0.019f * (1.0f - lfo_drift);
            const size_t d_l = std::clamp<size_t>(static_cast<size_t>(sr * jitter_l), 32u, cap - 1u);
            const size_t d_r = std::clamp<size_t>(static_cast<size_t>(sr * jitter_r), 32u, cap - 1u);
            const size_t wp = inst->wpos;
            const float tap_l = inst->buf_l[(wp + cap - d_l) % cap];
            const float tap_r = inst->buf_r[(wp + cap - d_r) % cap];

            // Stark gedämpftes Feedback (reso steuert eher Weichheit als Klingeln)
            const float fb = 0.12f + 0.22f * reso;
            const float damp_l = 0.35f * tap_l + 0.65f * inst->lp_l * 0.4f;
            const float damp_r = 0.35f * tap_r + 0.65f * inst->lp_r * 0.4f;
            inst->buf_l[wp] = std::tanh(dry_l * 0.75f + damp_l * fb);
            inst->buf_r[wp] = std::tanh(dry_r * 0.75f + damp_r * fb);
            inst->wpos = (wp + 1u) % cap;

            const float mix = diff_mix * 0.55f;
            smear_l = (1.0f - mix) * dry_l + mix * damp_l;
            smear_r = (1.0f - mix) * dry_r + mix * damp_r;
        }

        // 5. Equal-Power-Panning + dezentes Luftbett + M/S-Breite
        const float pan = std::clamp(0.5f + 0.45f * spread * (static_cast<float>(inst->hp_yl) * 2.0f - 1.0f), 0.0f, 1.0f);
        const float g_l = std::sin(pan * 1.57079632679f);
        const float g_r = std::cos(pan * 1.57079632679f);

        const float bed = air_bed * 0.14f * gust;
        const float pre_l = inst->lp_l * bed + smear_l * g_l * 0.9f;
        const float pre_r = inst->lp_r * bed + smear_r * g_r * 0.9f;

        const float mid = 0.5f * (pre_l + pre_r);
        const float side = 0.5f * (pre_l - pre_r);
        const float width = 0.5f + 0.85f * spread;
        l = (mid + side * width) * level;
        r = (mid - side * width) * level;

        if (!std::isfinite(l)) l = 0.0f;
        if (!std::isfinite(r)) r = 0.0f;
#elif defined(MOD_OCTOMOLAR)
        const float semi = inst->smooth[0];
        const float det = inst->smooth[1];
        const float sub_mix = inst->smooth[2];
        const float cutoff = std::clamp(inst->smooth[3] + 0.35f * (m0 ? m0[i] : 0.0f), 0.02f, 0.98f);
        const float decay = inst->smooth[4];
        const float level = inst->smooth[5];
        const float f0 = 440.0f * std::pow(2.0f, (semi - 69.0f) / 12.0f);
        inst->trig_acc += (1.0f / std::max(0.15f, decay * 1.4f)) * inv_sr;
        if (inst->trig_acc >= 1.0f) {
            inst->trig_acc -= 1.0f;
            inst->env = 1.0f;
        }
        inst->env *= std::exp(-inv_sr / std::max(0.05f, decay));
        float sum = 0.0f;
        for (int v = 0; v < 8; ++v) {
            const float spread_v = (static_cast<float>(v) - 3.5f) / 3.5f;
            const float ratio = 1.0f + spread_v * det * 0.035f;
            double ph = inst->phase_a * ratio + static_cast<double>(v) * 0.125;
            ph -= std::floor(ph);
            sum += static_cast<float>(2.0 * ph - 1.0);
        }
        sum *= (0.125f * (1.0f - sub_mix * 0.5f));
        inst->phase_b += static_cast<double>(f0 * 0.5f) / sr;
        if (inst->phase_b >= 1.0) inst->phase_b -= std::floor(inst->phase_b);
        const float sub = std::sin(static_cast<float>(inst->phase_b * 6.28318530718)) * sub_mix * 0.55f;
        const float lp_a = std::clamp(static_cast<float>(6.28318530718 * (120.0 + 7000.0 * cutoff * cutoff) / sr), 0.01f, 0.9f);
        inst->lp_l += lp_a * ((sum + sub) * inst->env - inst->lp_l);
        const float s = std::tanh(inst->lp_l * 1.4f) * level * 0.7f;
        l = s;
        r = s * (0.92f + 0.08f * std::sin(static_cast<float>(inst->phase_a * 6.28318530718 * 0.25)));
#endif
        l = inst->dc_l.process(l);
        r = inst->dc_r.process(r);
        if (l > 0.98f || l < -0.98f) l = 0.98f * std::tanh(l);
        if (r > 0.98f || r < -0.98f) r = 0.98f * std::tanh(r);
        inst->phase_a += static_cast<double>(110.0) / sr;
        if (inst->phase_a >= 1.0) inst->phase_a -= std::floor(inst->phase_a);
        ol[i] = l;
        orr[i] = r;
    }
    return SYNAPS_DSP_OK;
}

const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_MAJOR,
    SYNAPS_DSP_ABI_MINOR,
    native_create,
    native_destroy,
    native_reset,
    native_set_sr,
    native_get_io_spec,
    native_get_param_count,
    native_get_param_info,
    native_set_param,
    native_get_param,
    native_process,
};

} // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
