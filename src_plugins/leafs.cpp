#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_DENS = 0, P_GRAIN, P_TILT, P_RES, P_SPREAD, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"density","Density","norm","grain",0.0f,1.0f,0.55f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"grain_ms","Grain MS","ms","grain",8.0f,180.0f,48.0f,1.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {2,"wind_tilt","Wind Tilt","norm","air",-1.0f,1.0f,-0.25f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"resonator","Resonator","norm","modal",0.0f,1.0f,0.35f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"spread","Spread","norm","space",0.0f,1.0f,0.75f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024; uint64_t rng=0x1A2B3C4D5E6F7788ULL;
    float p[kParamCount]={0.55f,48.0f,-0.25f,0.35f,0.75f,0.65f};
    float lp=0, gphase=0, gamp=0, gfreq=220, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0, gate=1.0f;
    synaps_dsp::SvFilter svf{};
};
static synaps_dsp_status_t l_create(double sr, uint32_t mb, synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024;
    *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void l_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t l_reset(synaps_dsp_instance_t* i, uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->rng=seed?seed:0x1A2B3C4D5E6F7788ULL; x->lp=x->gphase=x->gamp=0; x->svf.reset();
    x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0; x->gate=1.0f; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t l_set_sr(synaps_dsp_instance_t* i, double sr, uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void l_io(const synaps_dsp_instance_t* i, synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=2; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t l_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t l_pinfo(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t l_pset(synaps_dsp_instance_t* i, uint32_t idx, float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float l_pget(const synaps_dsp_instance_t* i, uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t l_proc(synaps_dsp_instance_t* i, const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0], *or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const double gs=std::max(64.0,(x->p[P_GRAIN]*0.001)*sr);
    const float lpa=static_cast<float>(1.0-std::exp(-2.0*synaps_dsp::kPi*900.0/sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    const double rhz=190.0+420.0*(0.5+0.5*x->p[P_TILT]);
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON||(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f)) x->gate=1.0f;
        }
        const float md=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float mt=(c->mod_in&&c->mod_in[1])?c->mod_in[1][n]:0.0f;
        const float dens=std::clamp(x->p[P_DENS]+md*0.35f,0.0f,1.0f);
        const float tilt=std::clamp(x->p[P_TILT]+mt*0.5f,-1.0f,1.0f);
        const float nz=synaps_dsp::noise_bipolar(&x->rng);
        x->lp+=lpa*(nz-x->lp); const float hp=nz-x->lp;
        const float sh=tilt>=0.0f?(x->lp*(1.0f-tilt)+hp*tilt):(x->lp*(1.0f+tilt)-hp*(-tilt));
        x->gphase+=static_cast<float>(1.0/gs);
        if(x->gphase>=1.0f){ x->gphase-=1.0f;
            const float u1=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
            const float u2=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
            const float u3=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
            x->gamp=(u1<(0.15f+0.85f*dens))?(0.3f+0.7f*u2):0.0f;
            x->gfreq=110.0f*std::pow(2.0f,u3*3.0f);
        }
        const float win=0.5f-0.5f*std::cos(6.2831853f*x->gphase);
        const float gr=std::sin(6.2831853f*x->gfreq*(static_cast<float>(n)/static_cast<float>(sr)))*win*x->gamp;
        const double exc=sh*0.4+gr*0.6;
        double lp=0,bp=0,hp_=0; x->svf.step(exc,rhz,5.5,sr,lp,bp,hp_);
        const float l=static_cast<float>(exc*(1.0f-x->p[P_RES])+bp*x->p[P_RES]);
        const float r=static_cast<float>(sh*(1.0f-x->p[P_SPREAD]*0.5f)+gr*(0.5f+x->p[P_SPREAD]*0.5f)+lp*x->p[P_RES]);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL]*x->gate,0.90f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL]*x->gate,0.90f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,l_create,l_destroy,l_reset,l_set_sr,l_io,l_pcount,l_pinfo,l_pset,l_pget,l_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
