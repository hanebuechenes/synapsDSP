#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t CH_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 24.0, 108.0) - 69.0) / 12.0); }

struct ClickHatState {
    double sr = 48000.0;
    double ph_metal[6]{};
    double env_click = 0.0, env_metal = 0.0, env_tail = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 7400.0;
    int gate_active = 0;
    double hp_l = 0.0, hp_r = 0.0, lp_l = 0.0, lp_r = 0.0, dc_l = 0.0, dc_r = 0.0;
    double comb_l[1024]{}, comb_r[1024]{};
    int c_idx = 0;
    uint32_t rng = 0xC0FFEE11u;

    float p_pitch = 0.56f, p_decay = 0.24f, p_click = 0.72f, p_metal = 0.60f;
    float p_spread = 0.45f, p_drive = 0.28f, p_choke = 0.35f, p_level = 0.68f;
};

static inline double noise_fast(ClickHatState* s) {
    uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; s->rng = x;
    return static_cast<double>(x) / 2147483648.0 - 1.0;
}

static inline void ch_reset(ClickHatState* s, uint64_t seed) {
    if (!s) return;
    std::memset(s->ph_metal, 0, sizeof(s->ph_metal));
    std::memset(s->comb_l, 0, sizeof(s->comb_l));
    std::memset(s->comb_r, 0, sizeof(s->comb_r));
    s->c_idx = 0;
    s->env_click = s->env_metal = s->env_tail = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->hp_l = s->hp_r = s->lp_l = s->lp_r = s->dc_l = s->dc_r = 0.0;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0xC0FFEE11u) : 0xC0FFEE11u;
}

static inline void ch_trigger(ClickHatState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 80.0) s->base_hz = clampd(hz * 24.0, 2200.0, 14500.0);
    const double choke_damp = 1.0 - 0.65 * s->p_choke;
    s->env_click = std::max(s->env_click * 0.1 * choke_damp, 0.75 + 0.25 * v);
    s->env_metal = std::max(s->env_metal * 0.2 * choke_damp, v);
    s->env_tail  = std::max(s->env_tail  * 0.25 * choke_damp, 0.65 * v);
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    for (int k = 0; k < 6; ++k) s->ph_metal[k] = 0.0;
}

static inline void ch_set_key(ClickHatState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) { s->p_pitch = cv; s->base_hz = 2800.0 * std::pow(4.6, cv); }
    else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "click")) s->p_click = cv;
    else if (!std::strcmp(k, "metal") || !std::strcmp(k, "tone")) s->p_metal = cv;
    else if (!std::strcmp(k, "spread") || !std::strcmp(k, "width")) s->p_spread = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "choke")) s->p_choke = cv;
    else if (!std::strcmp(k, "level")) s->p_level = cv;
}

static void ch_render(ClickHatState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double clk_c = std::exp(-1.0 / (0.0022 * sr));
    const double met_c = std::exp(-1.0 / ((0.012 + std::pow(s->p_decay, 1.45) * 0.28) * sr));
    const double tail_c = std::exp(-1.0 / ((0.030 + std::pow(s->p_decay, 1.65) * 0.68) * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 480.0 : 60.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 35.0 / sr);
    const double hp_a = 1.0 - std::exp(-two_pi * clampd(s->base_hz * 0.55, 1200.0, sr * 0.42) / sr);
    const double lp_a = 1.0 - std::exp(-two_pi * clampd(s->base_hz * 1.45, 3500.0, sr * 0.47) / sr);
    static constexpr double ratios[6] = {0.71, 0.89, 1.00, 1.18, 1.43, 1.79};
    const int tap_l = 48 + static_cast<int>(s->p_spread * 360.0);
    const int tap_r = 79 + static_cast<int>(s->p_spread * 440.0);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double env = std::max({s->env_click, s->env_metal, s->env_tail, s->gate_active ? 0.05 * s->gate_lvl * s->trig_vel : 0.0});
        if (env < 1e-6 && !s->gate_active) {
            s->hp_l *= 0.96; s->hp_r *= 0.96; s->lp_l *= 0.96; s->lp_r *= 0.96; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        double metal = 0.0;
        for (int k = 0; k < 6; ++k) {
            const double f = clampd(s->base_hz * ratios[k], 500.0, sr * 0.46);
            s->ph_metal[k] += f / sr;
            if (s->ph_metal[k] >= 1.0) s->ph_metal[k] -= std::floor(s->ph_metal[k]);
            metal += (s->ph_metal[k] < 0.5 ? 1.0 : -1.0) * (k & 1 ? 0.19 : 0.15);
        }
        const double n = noise_fast(s);
        const double click_imp = n * s->env_click * (0.25 + 1.35 * s->p_click);
        const double sig = click_imp + metal * s->env_metal * (0.2 + 0.95 * s->p_metal) + n * s->env_tail * 0.45;
        const double drv = 1.0 + 3.2 * s->p_drive;
        const double sat = std::tanh(sig * drv);

        s->lp_l += lp_a * (sat - s->lp_l);
        s->lp_r += lp_a * (std::tanh((sig + 0.15 * n * s->p_spread) * drv) - s->lp_r);
        s->hp_l += hp_a * (s->lp_l - s->hp_l);
        s->hp_r += hp_a * (s->lp_r - s->hp_r);
        const double hl = s->lp_l - s->hp_l;
        const double hr = s->lp_r - s->hp_r;

        const double cl = s->comb_l[(s->c_idx + 1024 - tap_l) & 1023];
        const double cr = s->comb_r[(s->c_idx + 1024 - tap_r) & 1023];
        const double fb = (env > 1e-6 || s->gate_active) ? (0.12 + 0.34 * s->p_spread) : 0.0;
        s->comb_l[s->c_idx] = std::tanh(hl * 0.7 + cr * fb);
        s->comb_r[s->c_idx] = std::tanh(hr * 0.7 + cl * fb);
        s->c_idx = (s->c_idx + 1) & 1023;

        double out_l = (hl * 0.72 + cl * 0.35 * s->p_spread) * 0.56 * s->p_level;
        double out_r = (hr * 0.72 + cr * 0.35 * s->p_spread) * 0.56 * s->p_level;
        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;

        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);
        s->env_click *= clk_c; s->env_metal *= met_c; s->env_tail *= tail_c;
    }
}
} // namespace

struct synaps_dsp_instance { ClickHatState st; double sr = 48000.0; uint32_t max_block = 4096; float params[CH_PARAM_COUNT] = {0.56f,0.24f,0.72f,0.60f,0.45f,0.28f,0.35f,0.68f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[CH_PARAM_COUNT] = {
    {"pitch","Pitch",0.56f},{"decay","Decay",0.24f},{"click","Click",0.72f},{"metal","Metal",0.60f},
    {"spread","Spread",0.45f},{"drive","Drive",0.28f},{"choke","Choke",0.35f},{"level","Level",0.68f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<CH_PARAM_COUNT;++k) ch_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    ch_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; ch_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return CH_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=CH_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"ClickHat"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=CH_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); ch_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<CH_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ ch_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ ch_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            ch_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) ch_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<CH_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); ch_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) ch_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
