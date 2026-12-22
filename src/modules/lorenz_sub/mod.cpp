#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {

constexpr uint32_t LORENZ_PARAM_COUNT = 7u;

static inline double clampd(double x, double lo, double hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float clampf(float x, float lo, float hi) {
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline double midi_note_to_hz(int32_t note) {
    const double n = clampd(static_cast<double>(note), 12.0, 84.0);
    return 440.0 * std::pow(2.0, (n - 69.0) / 12.0);
}

struct LorenzState {
    double sr = 48000.0;

    // Lorenz-Attraktor
    double lx = 0.1;
    double ly = 0.0;
    double lz = 0.0;

    // Oszillatoren & Hüllkurven
    double phase_sub = 0.0;
    double phase_harm = 0.0;
    double env_amp = 0.0;
    double env_flt = 0.0;
    double gate_level = 0.0;
    double trig_vel = 0.0;
    double base_hz = 48.0;
    int gate_active = 0;

    // Filter & DC
    double lp1 = 0.0;
    double lp2 = 0.0;
    double lp_dc_l = 0.0;
    double lp_dc_r = 0.0;

    // Parameter [0..1]
    float p_pitch = 0.25f;   // 28..140 Hz
    float p_chaos = 0.45f;   // Lorenz-Kopplung / Drift
    float p_decay = 0.52f;   // Decay-Zeit
    float p_drive = 0.40f;   // Asymmetrischer Fold/Drive
    float p_cutoff = 0.48f;  // Filter-Cutoff
    float p_sub = 0.72f;     // Sub-Anteil
    float p_width = 0.28f;   // Stereo-Attraktor-Breite
};

static inline void lorenz_trigger(LorenzState* s, double vel, double hz, bool from_gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 15.0) s->base_hz = clampd(hz, 24.0, 240.0);
    s->env_amp = std::max(s->env_amp * 0.25, v);
    s->env_flt = 0.65 + 0.35 * v;
    s->gate_active = from_gate ? 1 : s->gate_active;
    s->gate_level = from_gate ? 1.0 : std::max(s->gate_level, v);
    s->phase_sub = 0.0;
    s->phase_harm = 0.0;
    // Sanfter Impuls in den Attraktor, damit der Orbit lebendig bleibt ohne zu explodieren
    s->lx += 0.35 * v;
    s->ly -= 0.20 * v;
}

static inline void lorenz_reset(LorenzState* s, uint64_t seed) {
    if (!s) return;
    const uint64_t z = (seed != 0u) ? seed : 0x9E3779B97F4A7C15ULL;
    const double jitter = static_cast<double>((z & 0xFFFFu)) / 65535.0;
    s->lx = 0.10 + 0.05 * jitter;
    s->ly = 0.05 - 0.03 * jitter;
    s->lz = 12.0 + 4.0 * jitter;
    s->phase_sub = 0.0;
    s->phase_harm = 0.0;
    s->env_amp = 0.0;
    s->env_flt = 0.0;
    s->gate_level = 0.0;
    s->trig_vel = 0.0;
    s->gate_active = 0;
    s->lp1 = 0.0;
    s->lp2 = 0.0;
    s->lp_dc_l = 0.0;
    s->lp_dc_r = 0.0;
}

static inline void lorenz_set_param_key(LorenzState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (std::strcmp(k, "pitch") == 0 || std::strcmp(k, "freq") == 0 || std::strcmp(k, "tune") == 0) {
        s->p_pitch = cv;
        s->base_hz = 28.0 * std::pow(5.0, static_cast<double>(cv));
    } else if (std::strcmp(k, "chaos") == 0 || std::strcmp(k, "coupling") == 0) {
        s->p_chaos = cv;
    } else if (std::strcmp(k, "decay") == 0 || std::strcmp(k, "rate") == 0) {
        s->p_decay = cv;
    } else if (std::strcmp(k, "drive") == 0) {
        s->p_drive = cv;
    } else if (std::strcmp(k, "cutoff") == 0 || std::strcmp(k, "tone") == 0) {
        s->p_cutoff = cv;
    } else if (std::strcmp(k, "sub") == 0) {
        s->p_sub = cv;
    } else if (std::strcmp(k, "width") == 0 || std::strcmp(k, "space") == 0) {
        s->p_width = cv;
    }
}

static void lorenz_render_range(LorenzState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = (s->sr > 1000.0) ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;

    const double decay_s = 0.08 + std::pow(static_cast<double>(s->p_decay), 1.6) * 1.45;
    const double amp_coeff = std::exp(-1.0 / (decay_s * sr));
    const double flt_coeff = std::exp(-1.0 / (0.045 * sr));

    const double chaos = static_cast<double>(s->p_chaos);
    const double dt = (0.0012 + 0.0045 * chaos) * (48000.0 / sr);
    const double sigma = 10.0;
    const double rho = 24.0 + 10.0 * chaos;
    const double beta = 8.0 / 3.0;

    const double drv = static_cast<double>(s->p_drive);
    const double sub_mix = static_cast<double>(s->p_sub);
    const double width = static_cast<double>(s->p_width);
    const double base_cut = 75.0 + std::pow(static_cast<double>(s->p_cutoff), 1.7) * 2600.0;

    const double gate_target = s->gate_active ? 1.0 : 0.0;
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 320.0 : 35.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 20.0 / sr);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_level += gate_a * (gate_target - s->gate_level);
        const double sustain = s->gate_active ? (0.30 * s->gate_level * s->trig_vel) : 0.0;
        const double env = std::max(s->env_amp, sustain);

        const bool active = (env > 1e-6) || (s->gate_active != 0);
        if (!active) {
            s->lp1 *= 0.995;
            s->lp2 *= 0.995;
            s->lp_dc_l *= 0.995;
            s->lp_dc_r *= 0.995;
            l[idx] = 0.0f;
            r[idx] = 0.0f;
            continue;
        }

        // RK2-ähnlicher Lorenz-Schritt mit Bounds-Schutz
        const double dx = sigma * (s->ly - s->lx);
        const double dy = s->lx * (rho - s->lz) - s->ly;
        const double dz = s->lx * s->ly - beta * s->lz;
        s->lx = clampd(s->lx + dx * dt, -35.0, 35.0);
        s->ly = clampd(s->ly + dy * dt, -35.0, 35.0);
        s->lz = clampd(s->lz + dz * dt, -10.0, 60.0);

        const double lx_n = clampd(s->lx * 0.055, -1.0, 1.0);
        const double ly_n = clampd(s->ly * 0.055, -1.0, 1.0);
        const double lz_n = clampd((s->lz - 25.0) * 0.04, -0.5, 0.5);

        const double f_hz = clampd(s->base_hz * (1.0 + 0.04 * chaos * lx_n), 22.0, sr * 0.35);
        s->phase_sub += f_hz / sr;
        if (s->phase_sub >= 1.0) s->phase_sub -= std::floor(s->phase_sub);

        s->phase_harm += (f_hz * (1.0 + 0.008 * chaos * ly_n)) / sr;
        if (s->phase_harm >= 1.0) s->phase_harm -= std::floor(s->phase_harm);

        const double sub_osc = std::sin(two_pi * s->phase_sub);
        const double harm_osc = std::tanh(2.2 * std::sin(two_pi * s->phase_harm) + 0.45 * std::sin(4.0 * two_pi * s->phase_harm));

        double raw = (sub_mix * sub_osc + (1.0 - sub_mix * 0.5) * harm_osc) * env;
        const double fold = 0.22 * drv * std::sin(raw * 4.5 + lx_n * 1.4);
        raw = std::tanh((raw + fold) * (1.0 + 3.2 * drv));

        const double cut = clampd(base_cut * (0.45 + 1.8 * s->env_flt * s->env_flt + 0.35 * lz_n), 45.0, sr * 0.40);
        const double a = 1.0 - std::exp(-two_pi * cut / sr);
        s->lp1 += a * (raw - s->lp1);
        s->lp2 += a * (s->lp1 - s->lp2);

        // Bass bleibt im Sub-Kern mono-stabil, Lorenz-Orbit öffnet nur obere Harmonische
        const double core = s->lp2 * 0.72;
        const double orbit_diff = (raw - s->lp2) * (0.25 * width * (0.5 + 0.5 * ly_n));

        double out_l = core + orbit_diff;
        double out_r = core - orbit_diff;

        s->lp_dc_l += dc_a * (out_l - s->lp_dc_l);
        s->lp_dc_r += dc_a * (out_r - s->lp_dc_r);
        out_l -= s->lp_dc_l;
        out_r -= s->lp_dc_r;

        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l * 0.75, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r * 0.75, -1.0, 1.0) : 0.0);

        s->env_amp *= amp_coeff;
        s->env_flt *= flt_coeff;
    }
}

} // namespace

struct synaps_dsp_instance {
    LorenzState st;
    double sr = 48000.0;
    uint32_t max_block = 4096;
    float params[LORENZ_PARAM_COUNT] = {0.25f, 0.45f, 0.52f, 0.40f, 0.48f, 0.72f, 0.28f};
};

namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[LORENZ_PARAM_COUNT] = {
    {"pitch",  "Pitch",        0.25f},
    {"chaos",  "Lorenz Chaos", 0.45f},
    {"decay",  "Decay",        0.52f},
    {"drive",  "Drive / Fold", 0.40f},
    {"cutoff", "Filter Cut",   0.48f},
    {"sub",    "Sub Mix",      0.72f},
    {"width",  "Orbit Width",  0.28f},
};
static void apply_all(synaps_dsp_instance* inst) {
    for (uint32_t i = 0; i < LORENZ_PARAM_COUNT; ++i) lorenz_set_param_key(&inst->st, kParams[i].id, inst->params[i]);
}
} // namespace

extern "C" {

void* synaps_mod_create(double sr) {
    auto* s = new LorenzState();
    s->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    lorenz_reset(s, 1337u);
    return s;
}
void synaps_mod_destroy(void* p) { delete static_cast<LorenzState*>(p); }
void synaps_mod_set_param(void* p, const char* k, float v) { lorenz_set_param_key(static_cast<LorenzState*>(p), k, v); }
void synaps_mod_process_stereo(void* p, float* l, float* r, int n) { lorenz_render_range(static_cast<LorenzState*>(p), l, r, 0, n); }

static synaps_dsp_status_t w5_create(double sr, uint32_t max_block, synaps_dsp_instance** out) {
    if (!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new synaps_dsp_instance();
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    inst->max_block = max_block ? max_block : 4096;
    inst->st.sr = inst->sr;
    lorenz_reset(&inst->st, 1337u);
    apply_all(inst);
    *out = inst;
    return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* inst) { delete inst; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->st.sr = inst->sr;
    lorenz_reset(&inst->st, seed);
    apply_all(inst);
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* inst, double sr, uint32_t max_block) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = (sr > 1000.0 && std::isfinite(sr)) ? sr : 48000.0;
    if (max_block) inst->max_block = max_block;
    return w5_reset(inst, 0);
}
static void w5_get_io(const synaps_dsp_instance* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    out->audio_inputs = 0; out->audio_outputs = 2; out->mod_inputs = 0; out->mod_outputs = 0;
    out->max_block_size = inst ? inst->max_block : 4096;
}
static uint32_t w5_pcount(const synaps_dsp_instance*) { return LORENZ_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* out) {
    if (!out || idx >= LORENZ_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(out, 0, sizeof(*out));
    out->index = idx;
    std::snprintf(out->id, sizeof(out->id), "%s", kParams[idx].id);
    std::snprintf(out->name, sizeof(out->name), "%s", kParams[idx].name);
    std::snprintf(out->group, sizeof(out->group), "LorenzBass");
    out->min_val = 0.0f; out->max_val = 1.0f; out->default_val = kParams[idx].def; out->step_val = 0.01f;
    out->curve = SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* inst, uint32_t idx, float v) {
    if (!inst || idx >= LORENZ_PARAM_COUNT || !std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(v, 0.0f, 1.0f);
    lorenz_set_param_key(&inst->st, kParams[idx].id, inst->params[idx]);
    return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* inst, uint32_t idx) {
    return (inst && idx < LORENZ_PARAM_COUNT) ? inst->params[idx] : 0.0f;
}
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l = ctx->audio_out[0];
    float* r = (ctx->audio_out[1] != nullptr) ? ctx->audio_out[1] : ctx->audio_out[0];
    if (!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n = static_cast<int>(ctx->num_frames);
    std::memset(l, 0, sizeof(float) * static_cast<size_t>(n));
    if (r != l) std::memset(r, 0, sizeof(float) * static_cast<size_t>(n));
    if (!ctx->events || ctx->num_events == 0) {
        lorenz_render_range(&inst->st, l, r, 0, n);
        return SYNAPS_DSP_OK;
    }
    struct Ev { uint32_t off, ord; synaps_dsp_event_t e; };
    const uint32_t cnt = std::min<uint32_t>(ctx->num_events, 256u);
    Ev arr[256];
    for (uint32_t i = 0; i < cnt; ++i) arr[i] = { std::min(ctx->events[i].sample_offset, ctx->num_frames), i, ctx->events[i] };
    std::sort(arr, arr + cnt, [](const Ev& a, const Ev& b){ return a.off != b.off ? a.off < b.off : a.ord < b.ord; });
    uint32_t cur = 0;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (arr[i].off > cur) { lorenz_render_range(&inst->st, l, r, static_cast<int>(cur), static_cast<int>(arr[i].off - cur)); cur = arr[i].off; }
        const auto& ev = arr[i].e;
        if (ev.type == SYNAPS_DSP_EVENT_NOTE_ON) {
            float vel = ev.value > 0.0f ? ev.value : (ev.data2 > 0 ? ev.data2 / 127.0f : 0.85f);
            lorenz_trigger(&inst->st, vel, ev.data1 > 0 ? midi_note_to_hz(ev.data1) : inst->st.base_hz, false);
        } else if (ev.type == SYNAPS_DSP_EVENT_NOTE_OFF) {
            inst->st.gate_active = 0;
        } else if (ev.type == SYNAPS_DSP_EVENT_GATE) {
            float g = ev.value != 0.0f ? ev.value : static_cast<float>(ev.data2);
            if (g > 0.05f) lorenz_trigger(&inst->st, g, ev.data1 > 0 ? midi_note_to_hz(ev.data1) : inst->st.base_hz, true);
            else inst->st.gate_active = 0;
        } else if (ev.type == SYNAPS_DSP_EVENT_PITCH_CV) {
            inst->params[0] = clampf(ev.value, 0.0f, 1.0f);
            lorenz_set_param_key(&inst->st, "pitch", inst->params[0]);
        } else if (ev.type == SYNAPS_DSP_EVENT_CC && ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < LORENZ_PARAM_COUNT) {
            const uint32_t s = static_cast<uint32_t>(ev.data1);
            inst->params[s] = clampf(ev.value, 0.0f, 1.0f);
            lorenz_set_param_key(&inst->st, kParams[s].id, inst->params[s]);
        }
    }
    if (cur < ctx->num_frames) lorenz_render_range(&inst->st, l, r, static_cast<int>(cur), static_cast<int>(ctx->num_frames - cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    static const synaps_dsp_api_t api = {
        SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
        &w5_create, &w5_destroy, &w5_reset, &w5_set_sr, &w5_get_io,
        &w5_pcount, &w5_pinfo, &w5_set_param, &w5_get_param, &w5_process,
    };
    return &api;
}
} // extern "C"
