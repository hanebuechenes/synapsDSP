#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t MS_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 24.0, 96.0) - 69.0) / 12.0); }

struct MinimalSnareState {
    double sr = 48000.0;
    double ph_a = 0.0, ph_b = 0.0;
    double env_body = 0.0, env_wire = 0.0, env_pit = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 195.0;
    int gate_active = 0;
    double bp_l = 0.0, bp_r = 0.0, lp_w = 0.0, dc_l = 0.0, dc_r = 0.0;
    uint32_t rng = 0x91911919u;

    float p_pitch = 0.44f, p_decay = 0.30f, p_wire = 0.58f, p_fm = 0.36f;
    float p_tone = 0.52f, p_drive = 0.26f, p_width = 0.28f, p_level = 0.68f;
};

static inline double noise_fast(MinimalSnareState* s) {
    uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; s->rng = x;
    return static_cast<double>(x) / 2147483648.0 - 1.0;
}

static inline void ms_reset(MinimalSnareState* s, uint64_t seed) {
    if (!s) return;
    s->ph_a = s->ph_b = 0.0;
    s->env_body = s->env_wire = s->env_pit = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->bp_l = s->bp_r = s->lp_w = s->dc_l = s->dc_r = 0.0;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x91911919u) : 0x91911919u;
}

static inline void ms_trigger(MinimalSnareState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 40.0) s->base_hz = clampd(hz, 110.0, 440.0);
    s->env_body = std::max(s->env_body * 0.15, v);
    s->env_wire = std::max(s->env_wire * 0.15, 0.7 + 0.3 * v);
    s->env_pit  = 0.85 * v;
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    s->ph_a = s->ph_b = 0.0;
}

static inline void ms_set_key(MinimalSnareState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) { s->p_pitch = cv; s->base_hz = 120.0 + cv * 230.0; }
    else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "wire") || !std::strcmp(k, "snap")) s->p_wire = cv;
    else if (!std::strcmp(k, "fm")) s->p_fm = cv;
    else if (!std::strcmp(k, "tone") || !std::strcmp(k, "cutoff")) s->p_tone = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "width")) s->p_width = cv;
    else if (!std::strcmp(k, "level")) s->p_level = cv;
}

static void ms_render(MinimalSnareState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double body_c = std::exp(-1.0 / ((0.028 + std::pow(s->p_decay, 1.35) * 0.18) * sr));
    const double wire_c = std::exp(-1.0 / ((0.045 + std::pow(s->p_decay, 1.45) * 0.36) * sr));
    const double pit_c  = std::exp(-1.0 / (0.010 * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 420.0 : 50.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 28.0 / sr);
    const double bp_a = 1.0 - std::exp(-two_pi * (1200.0 + s->p_tone * 4500.0) / sr);
    const double lp_a = 1.0 - std::exp(-two_pi * (2800.0 + s->p_tone * 7200.0) / sr);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double env = std::max({s->env_body, s->env_wire, s->gate_active ? 0.05 * s->gate_lvl * s->trig_vel : 0.0});
        if (env < 1e-6 && !s->gate_active) {
            s->bp_l *= 0.97; s->bp_r *= 0.97; s->lp_w *= 0.97; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        const double f_a = clampd(s->base_hz + 110.0 * s->env_pit * s->env_pit, 70.0, sr * 0.40);
        s->ph_a += f_a / sr; if (s->ph_a >= 1.0) s->ph_a -= std::floor(s->ph_a);
        const double fm_mod = std::sin(two_pi * s->ph_a * 2.41) * s->p_fm * 2.2 * s->env_body;
        const double body = std::sin(two_pi * s->ph_a + fm_mod) * s->env_body * 0.85;

        const double n = noise_fast(s);
        s->lp_w += lp_a * (n - s->lp_w);
        const double wire = (n - s->lp_w) * s->env_wire * (0.3 + 1.1 * s->p_wire);
        const double mix = std::tanh((body + wire) * (1.0 + 3.0 * s->p_drive));

        s->bp_l += bp_a * (mix - s->bp_l);
        s->bp_r += bp_a * (std::tanh((body + noise_fast(s) * s->env_wire * s->p_wire) * (1.0 + 3.0 * s->p_drive)) - s->bp_r);
        const double mid = 0.5 * (s->bp_l + s->bp_r);
        const double side = 0.5 * (s->bp_l - s->bp_r) * (0.25 + 1.3 * s->p_width);
        double out_l = (mid + side) * 0.65 * s->p_level;
        double out_r = (mid - side) * 0.65 * s->p_level;
        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;

        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);
        s->env_body *= body_c; s->env_wire *= wire_c; s->env_pit *= pit_c;
    }
}
} // namespace

struct synaps_dsp_instance { MinimalSnareState st; double sr = 48000.0; uint32_t max_block = 4096; float params[MS_PARAM_COUNT] = {0.44f,0.30f,0.58f,0.36f,0.52f,0.26f,0.28f,0.68f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[MS_PARAM_COUNT] = {
    {"pitch","Pitch",0.44f},{"decay","Decay",0.30f},{"wire","Wire",0.58f},{"fm","FM",0.36f},
    {"tone","Tone",0.52f},{"drive","Drive",0.26f},{"width","Width",0.28f},{"level","Level",0.68f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<MS_PARAM_COUNT;++k) ms_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    ms_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; ms_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return MS_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=MS_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"MinimalSnare"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=MS_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); ms_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<MS_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ ms_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ ms_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            ms_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) ms_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<MS_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); ms_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) ms_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
