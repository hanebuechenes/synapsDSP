#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_PITCH = 0, P_INHARM, P_DECAY, P_KNOCK, P_SPREAD, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"pitch_hz","Pitch Hz","hz","modal",90.0f,900.0f,265.0f,1.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {1,"inharm","Inharm","norm","modal",0.0f,1.0f,0.38f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"decay_ms","Decay MS","ms","env",12.0f,650.0f,95.0f,2.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {3,"knock","Knock","norm","exc",0.0f,1.0f,0.55f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"spread","Spread","norm","space",0.0f,1.0f,0.60f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024; uint64_t rng=0x9988776655443322ULL;
    float p[kParamCount]={265.0f,0.38f,95.0f,0.55f,0.60f,0.65f};
    double ph[4]={0}; float amp[4]={0}, imp=0.0f, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0;
    double clk=0.0;
};
static synaps_dsp_status_t m_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void m_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t m_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->rng=seed?seed:0x9988776655443322ULL; for(int k=0;k<4;++k){x->ph[k]=0;x->amp[k]=0;}
    x->imp=x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0.0f; x->clk=0.0; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t m_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void m_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t m_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t m_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t m_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float m_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t m_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    static constexpr double kRatio[4]={1.0,1.59,2.14,2.87};
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        bool hit=false;
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON||(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f)) hit=true;
        }
        x->clk+=4.3333/sr;
        if(x->clk>=1.0){ x->clk-=1.0; if((synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f)<0.45f) hit=true; }
        const float mp=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const double f0=std::clamp(x->p[P_PITCH]*(1.0f+mp*0.3f),60.0f,1800.0f);
        if(hit){
            x->imp=0.8f+0.2f*x->p[P_KNOCK];
            for(int k=0;k<4;++k) x->amp[k]=1.0f/(1.0f+k*0.65f);
        }
        float sl=0,sr_=0;
        for(int k=0;k<4;++k){
            const double ratio=1.0+(kRatio[k]-1.0)*(0.35+0.65*x->p[P_INHARM]);
            const double dec=std::exp(-1.0/(std::max(10.0f,x->p[P_DECAY])*(1.0f-k*0.18f)*0.001*sr));
            x->ph[k]+=(f0*ratio)/sr; if(x->ph[k]>=1.0) x->ph[k]-=1.0;
            const float s=static_cast<float>(std::sin(2.0*synaps_dsp::kPi*x->ph[k]))*x->amp[k];
            x->amp[k]*=static_cast<float>(dec);
            const float pan=((k/3.0f)*2.0f-1.0f)*x->p[P_SPREAD];
            sl+=s*(0.5f-0.25f*pan); sr_+=s*(0.5f+0.25f*pan);
        }
        const float nimp=synaps_dsp::noise_bipolar(&x->rng)*x->imp*x->p[P_KNOCK];
        x->imp*=0.985f;
        const float l=sl+nimp, r=sr_+nimp;
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL],0.92f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL],0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,m_create,m_destroy,m_reset,m_set_sr,m_io,m_pcount,m_pinfo,m_pset,m_pget,m_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
