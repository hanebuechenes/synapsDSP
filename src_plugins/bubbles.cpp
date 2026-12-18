#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_RATE = 0, P_CHIRP, P_VISC, P_JITTER, P_WET, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"rate_hz","Rate Hz","hz","hydro",0.5f,36.0f,6.0f,0.1f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {1,"chirp_oct","Chirp Oct","oct","hydro",0.25f,4.0f,1.6f,0.05f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"viscosity","Viscosity","norm","hydro",0.0f,1.0f,0.45f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"jitter","Jitter","norm","hydro",0.0f,1.0f,0.40f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"wet","Wet","norm","mix",0.0f,1.0f,0.85f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Voice { bool active=false; float ph=0,age=0,life=0.05f,f0=320,f1=980,amp=0,pan=0; };
struct Inst {
    double sr=48000.0; uint32_t mb=1024; uint64_t rng=0x55AA112233445566ULL;
    float p[kParamCount]={6.0f,1.6f,0.45f,0.40f,0.85f,0.65f};
    Voice v[6]; float dc_xl=0,dc_yl=0,dc_xr=0,dc_yr=0,gate=1.0f;
};
static synaps_dsp_status_t b_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void b_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t b_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->rng=seed?seed:0x55AA112233445566ULL; for(auto& v:x->v) v.active=false;
    x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0; x->gate=1.0f; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t b_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void b_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t b_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t b_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t b_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float b_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t b_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON||(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f)) x->gate=1.0f;
        }
        const float mr=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float rate=std::clamp(x->p[P_RATE]*(1.0f+mr*0.5f),0.5f,36.0f);
        const float u=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
        const float j=synaps_dsp::noise_bipolar(&x->rng)*x->p[P_JITTER]*0.75f;
        if(u<static_cast<float>((rate/sr)*(1.0+j))){
            for(auto& v:x->v) if(!v.active){
                v.active=true; v.ph=v.age=0;
                const float u1=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
                const float u2=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
                const float u3=synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f;
                v.life=(0.018f+0.09f*x->p[P_VISC])*(0.6f+0.8f*u1);
                v.f0=180.0f+520.0f*u2; v.f1=v.f0*std::pow(2.0f,x->p[P_CHIRP]*(0.5f+0.5f*u3));
                v.amp=0.35f+0.65f*(synaps_dsp::noise_bipolar(&x->rng)*0.5f+0.5f);
                v.pan=synaps_dsp::noise_bipolar(&x->rng); break;
            }
        }
        float ml=0,mr_=0;
        for(auto& v:x->v){
            if(!v.active) continue;
            const float t=std::clamp(v.age/v.life,0.0f,1.0f);
            const float f=v.f0+(v.f1-v.f0)*t*t;
            const float env=std::sin(3.14159265f*t)*(1.0f-0.65f*t);
            const float s=std::sin(v.ph)*env*v.amp;
            v.ph+=static_cast<float>(2.0*synaps_dsp::kPi*f/sr);
            if(v.ph>6.2831853f) v.ph-=6.2831853f;
            v.age+=static_cast<float>(1.0/sr); if(v.age>=v.life) v.active=false;
            ml+=s*0.5f*(1.0f-v.pan); mr_+=s*0.5f*(1.0f+v.pan);
        }
        const float wet=x->p[P_WET],dry=1.0f-wet;
        const float l=ml*wet+ml*0.15f*dry, r=mr_*wet+mr_*0.15f*dry;
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL]*x->gate,0.90f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL]*x->gate,0.90f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,b_create,b_destroy,b_reset,b_set_sr,b_io,b_pcount,b_pinfo,b_pset,b_pget,b_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
