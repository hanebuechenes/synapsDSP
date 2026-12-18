#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_DENS = 0, P_CLICK, P_DECAY, P_HP, P_SPREAD, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"density","Density","norm","perc",0.0f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"click_mix","Click Mix","norm","perc",0.0f,1.0f,0.45f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"decay_ms","Decay MS","ms","env",4.0f,180.0f,28.0f,1.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {3,"hp_hz","HP Hz","hz","filter",1800.0f,14000.0f,6800.0f,50.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {4,"spread","Spread","norm","space",0.0f,1.0f,0.70f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.60f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024; uint64_t rng=0x7711992244668811ULL;
    float p[kParamCount]={0.65f,0.45f,28.0f,6800.0f,0.70f,0.60f};
    float env=0.0f, pan=0.0f, hp_x=0.0f, hp_y=0.0f, dc_xl=0.0f, dc_yl=0.0f, dc_xr=0.0f, dc_yr=0.0f;
    double step_ph=0.0;
};
static synaps_dsp_status_t h_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void h_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t h_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->rng=seed?seed:0x7711992244668811ULL; x->env=x->pan=x->hp_x=x->hp_y=0.0f;
    x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0.0f; x->step_ph=0.0; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t h_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void h_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t h_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t h_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t h_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float h_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t h_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float dec=static_cast<float>(std::exp(-1.0/(std::max(3.0f,x->p[P_DECAY])*0.001*sr)));
    const float hpa=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*x->p[P_HP]/sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        bool hit=false;
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON||(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f)) hit=true;
        }
        const float md=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float dens=std::clamp(x->p[P_DENS]+md*0.35f,0.0f,1.0f);
        x->step_ph+=8.6667/sr;
        if(x->step_ph>=1.0){
            x->step_ph-=1.0;
            const float u=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
            if(u<dens) hit=true;
        }
        if(hit){
            x->env=0.4f+0.6f*(synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f);
            x->pan=synaps_dsp::noise_bipolar(&x->rng)*x->p[P_SPREAD];
        }
        const float nz=synaps_dsp::noise_bipolar(&x->rng);
        const float hp=nz-x->hp_x+hpa*x->hp_y; x->hp_x=nz; x->hp_y=hp;
        const float click=(x->env>0.82f)?(synaps_dsp::noise_bipolar(&x->rng)*1.6f):0.0f;
        const float sig=(hp*(1.0f-x->p[P_CLICK])+click*x->p[P_CLICK])*x->env;
        x->env*=dec;
        const float l=sig*0.5f*(1.0f-x->pan), r=sig*0.5f*(1.0f+x->pan);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL],0.92f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL],0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,h_create,h_destroy,h_reset,h_set_sr,h_io,h_pcount,h_pinfo,h_pset,h_pget,h_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
