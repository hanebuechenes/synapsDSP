#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t DS_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 24.0, 96.0) - 69.0) / 12.0); }

struct DeepSnareState {
    double sr = 48000.0;
    double ph_body = 0.0, ph_ring = 0.0;
    double env_body = 0.0, env_noise = 0.0, env_pit = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 185.0;
    int gate_active = 0;
    double bp_l = 0.0, bp_r = 0.0, lp_n = 0.0, dc_l = 0.0, dc_r = 0.0;
    uint32_t rng = 0xA5A55A5Au;

    float p_pitch = 0.45f, p_decay = 0.42f, p_snap = 0.65f, p_tone = 0.50f;
    float p_drive = 0.35f, p_width = 0.30f, p_sub = 0.25f, p_level = 0.72f;
};

static inline double noise_fast(DeepSnareState* s) {
    uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; s->rng = x;
    return static_cast<double>(x) / 2147483648.0 - 1.0;
}

static inline void sn_reset(DeepSnareState* s, uint64_t seed) {
    if (!s) return;
    s->ph_body = s->ph_ring = 0.0;
    s->env_body = s->env_noise = s->env_pit = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->bp_l = s->bp_r = s->lp_n = s->dc_l = s->dc_r = 0.0;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0xA5A55A5Au) : 0xA5A55A5Au;
}

static inline void sn_trigger(DeepSnareState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 40.0) s->base_hz = clampd(hz, 90.0, 420.0);
    s->env_body = std::max(s->env_body * 0.15, v);
    s->env_noise = std::max(s->env_noise * 0.15, 0.75 + 0.25 * v);
    s->env_pit = 0.8 + 0.2 * v;
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    s->ph_body = s->ph_ring = 0.0;
}

static inline void sn_set_key(DeepSnareState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) { s->p_pitch = cv; s->base_hz = 110.0 + cv * 220.0; }
    else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "snap") || !std::strcmp(k, "snappy")) s->p_snap = cv;
    else if (!std::strcmp(k, "tone") || !std::strcmp(k, "cutoff")) s->p_tone = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "width")) s->p_width = cv;
    else if (!std::strcmp(k, "sub")) s->p_sub = cv;
    else if (!std::strcmp(k, "level")) s->p_level = cv;
}

static void sn_render(DeepSnareState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double body_c = std::exp(-1.0 / ((0.035 + std::pow(s->p_decay, 1.4) * 0.24) * sr));
    const double noise_c = std::exp(-1.0 / ((0.055 + std::pow(s->p_decay, 1.45) * 0.48) * sr));
    const double pit_c = std::exp(-1.0 / (0.012 * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 400.0 : 50.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 25.0 / sr);
    const double bp_a = 1.0 - std::exp(-two_pi * (950.0 + s->p_tone * 4200.0) / sr);
    const double lp_a = 1.0 - std::exp(-two_pi * (2400.0 + s->p_tone * 7500.0) / sr);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double active_env = std::max({s->env_body, s->env_noise, s->gate_active ? 0.08 * s->gate_lvl * s->trig_vel : 0.0});
        if (active_env < 1e-6 && !s->gate_active) {
            s->bp_l *= 0.98; s->bp_r *= 0.98; s->lp_n *= 0.98; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        const double f_body = clampd(s->base_hz + 140.0 * s->env_pit * s->env_pit, 60.0, sr * 0.40);
        s->ph_body += f_body / sr; if (s->ph_body >= 1.0) s->ph_body -= std::floor(s->ph_body);
        s->ph_ring += (f_body * 1.63) / sr; if (s->ph_ring >= 1.0) s->ph_ring -= std::floor(s->ph_ring);

        const double body = (std::sin(two_pi * s->ph_body) * (0.75 + 0.25 * s->p_sub) + 0.25 * std::sin(two_pi * s->ph_ring)) * s->env_body;
        const double n_raw = noise_fast(s) * s->env_noise * (0.25 + 0.95 * s->p_snap);
        s->lp_n += lp_a * (n_raw - s->lp_n);
        const double snap = n_raw - s->lp_n;

        const double drv = 1.0 + 3.5 * s->p_drive;
        const double mix = std::tanh((body * 0.85 + snap * 0.72) * drv);
        s->bp_l += bp_a * (mix - s->bp_l);
        s->bp_r += bp_a * (std::tanh((body * 0.75 + noise_fast(s) * s->env_noise * s->p_snap) * drv) - s->bp_r);

        const double mid = 0.5 * (s->bp_l + s->bp_r);
        const double side = 0.5 * (s->bp_l - s->bp_r) * (0.3 + 1.4 * s->p_width);
        double out_l = (mid + side) * 0.75 * s->p_level;
        double out_r = (mid - side) * 0.75 * s->p_level;

        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;

        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);

        s->env_body *= body_c; s->env_noise *= noise_c; s->env_pit *= pit_c;
    }
}
} // namespace

struct synaps_dsp_instance { DeepSnareState st; double sr = 48000.0; uint32_t max_block = 4096; float params[DS_PARAM_COUNT] = {0.45f,0.42f,0.65f,0.50f,0.35f,0.30f,0.25f,0.72f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[DS_PARAM_COUNT] = {
    {"pitch","Pitch",0.45f},{"decay","Decay",0.42f},{"snap","Snap",0.65f},{"tone","Tone",0.50f},
    {"drive","Drive",0.35f},{"width","Width",0.30f},{"sub","Sub",0.25f},{"level","Level",0.72f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<DS_PARAM_COUNT;++k) sn_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    sn_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; sn_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return DS_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=DS_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"DeepSnare"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=DS_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); sn_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<DS_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ sn_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ sn_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            sn_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) sn_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<DS_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); sn_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) sn_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
