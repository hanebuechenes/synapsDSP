#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 5;
enum { P_DEPTH = 0, P_ATTACK, P_RELEASE, P_RATE_HZ, P_DRIVE };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"depth","Depth","norm","duck",0.0f,1.0f,0.75f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"attack_ms","Attack MS","ms","env",0.5f,40.0f,4.0f,0.5f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {2,"release_ms","Release MS","ms","env",20.0f,800.0f,220.0f,5.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {3,"rate_hz","Clock Hz","hz","lfo",0.5f,16.0f,2.1667f,0.05f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"drive","Drive","norm","sat",0.0f,1.0f,0.20f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={0.75f,4.0f,220.0f,2.1667f,0.20f};
    float env=0.0f, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0; double ph=0.0;
};
static synaps_dsp_status_t s_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void s_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t s_reset(synaps_dsp_instance_t* i,uint64_t){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->env=x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0.0f; x->ph=0.0; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t s_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void s_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=2; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t s_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t s_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t s_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float s_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t s_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float *il=c->audio_in&&c->audio_in[0]?c->audio_in[0]:nullptr;
    const float *ir=c->audio_in&&c->audio_in[1]?c->audio_in[1]:il;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float atk=static_cast<float>(1.0-std::exp(-1.0/(std::max(0.5f,x->p[P_ATTACK])*0.001*sr)));
    const float rel=static_cast<float>(1.0-std::exp(-1.0/(std::max(10.0f,x->p[P_RELEASE])*0.001*sr)));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    const float drv=1.0f+x->p[P_DRIVE]*2.5f;
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        bool trig=false;
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON||(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f)) trig=true;
        }
        x->ph+=x->p[P_RATE_HZ]/sr;
        if(x->ph>=1.0){ x->ph-=1.0; trig=true; }
        const float side=(c->mod_in&&c->mod_in[0])?std::fabs(c->mod_in[0][n]):0.0f;
        const float target=trig?1.0f:std::min(1.0f,side*1.5f);
        x->env+=(target>x->env?atk:rel)*(target-x->env);
        const float gain=std::clamp(1.0f-x->env*x->p[P_DEPTH],0.02f,1.0f);
        const float l=synaps_dsp::sat_tanh((il?il[n]:0.0f)*gain,drv);
        const float r=synaps_dsp::sat_tanh((ir?ir[n]:0.0f)*gain,drv);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl,0.92f); or_[n]=synaps_dsp::soft_limit(yr,0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,s_create,s_destroy,s_reset,s_set_sr,s_io,s_pcount,s_pinfo,s_pset,s_pget,s_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
