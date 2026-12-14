/* Scene post-processing through the same D3D9 interface on GLES and DXVK. */
#include "host.h"
#include <math.h>
#include <errno.h>
#include <jni.h>
#include "postfx_shaders.inc"
#include "postfx_sgsr1.inc"
#include "../reference/mojoshader/mojoshader.h"
#include <time.h>

extern int void_hlsl_compile(const char *source, size_t size, const char *entry, const char *profile, uint32_t flags,
    const char *const *macro_names, const char *const *macro_values, unsigned macro_count,
    const char *const *include_names, const unsigned char *const *include_data, const uint32_t *include_sizes,
    unsigned include_count, void **code, size_t *code_size, char **messages);

static struct {
    uint32_t device,scratch,texture[4],surface[4],shader[4];
    uint32_t width,height,input_w,input_h;
    int busy,reported,frame_done;
    unsigned profile_frames;
    long long pass_ns[4];
} postfx;

void void_postfx_present(uint32_t device){if(!device||device==postfx.device)postfx.frame_done=0;}

/* The choices of this run: 1 FSR1, 2 FXAA, 4 SGSR1 (wins over FSR1). Read once: every
 * DrawPrimitiveUP asks, and getenv scans per draw cost the game thread time. */
enum { POSTFX_FSR1 = 1, POSTFX_FXAA = 2, POSTFX_SGSR1 = 4 };
static int postfx_profile_on = -1;
static int postfx_profile(void)
{
    if(postfx_profile_on < 0){const char *p = getenv("VOID_POSTFX_PROFILE");postfx_profile_on = p && atoi(p);}
    return postfx_profile_on;
}
static int postfx_choices = -1;
static int postfx_enabled(void)
{
    int choices = __atomic_load_n(&postfx_choices, __ATOMIC_RELAXED);
    if (choices < 0) {
        const char *fsr = getenv("VOID_FSR1"), *aa = getenv("VOID_ANTIALIAS"), *sgsr = getenv("VOID_SGSR1");
        choices = (fsr && atoi(fsr) ? POSTFX_FSR1 : 0) | (aa && atoi(aa) ? POSTFX_FXAA : 0) | (sgsr && atoi(sgsr) ? POSTFX_SGSR1 : 0);
        __atomic_store_n(&postfx_choices, choices, __ATOMIC_RELAXED);
    }
    return choices;
}

JNIEXPORT jint JNICALL PORT_JNI(GameActivity, nativePostfx)(JNIEnv *env,jclass cls,jboolean fsr,jboolean aa)
{
    (void)env;(void)cls;
    __atomic_store_n(&postfx_choices, -1, __ATOMIC_RELAXED);
    return setenv("VOID_FSR1",fsr?"1":"0",1)||setenv("VOID_ANTIALIAS",aa?"1":"0",1)?errno:0;
}

static uint32_t fxcall(uint32_t object,unsigned slot,unsigned count,const uint32_t *values)
{
    uint32_t args[10]={object};
    if(count>9)void_fatal("Post-process COM argument overflow");
    if(count)memcpy(args+1,values,count*4);
    return void_call_guest(MEM32(MEM32(object)+slot*4),count+1,args,1);
}
#define FX(o,s,...) fxcall(o,s,sizeof((uint32_t[]){__VA_ARGS__})/4,(uint32_t[]){__VA_ARGS__})
static void fxrelease(uint32_t *object){if(*object){fxcall(*object,2,0,NULL);*object=0;}}

void void_postfx_reset(uint32_t device)
{
    if(postfx.busy||device!=postfx.device)return;
    postfx.busy=1;
    for(unsigned i=0;i<4;++i){fxrelease(&postfx.surface[i]);fxrelease(&postfx.texture[i]);fxrelease(&postfx.shader[i]);}
    if(postfx.scratch)void_gfree(postfx.scratch);
    memset(&postfx,0,sizeof postfx);
}

static int fxresources(uint32_t device,uint32_t w,uint32_t h,uint32_t iw,uint32_t ih)
{
    if(postfx.device==device&&postfx.width==w&&postfx.height==h&&postfx.input_w==iw&&postfx.input_h==ih&&postfx.texture[2]&&postfx.shader[3])return 1;
    /* The caller has no live scratch data at this point. */
    postfx.busy=0;void_postfx_reset(postfx.device);postfx.busy=1;
    postfx.device=device;postfx.width=w;postfx.height=h;postfx.input_w=iw;postfx.input_h=ih;
    postfx.scratch=void_galloc(4096);
    uint32_t s=postfx.scratch;
    const uint32_t *programs[]={fsr_easu,fsr_rcas,postfx_aa};
    const size_t sizes[]={sizeof fsr_easu,sizeof fsr_rcas,sizeof postfx_aa};
    for(unsigned i=0;i<4;++i){
        uint32_t hr;
        if(i==3){ /* SGSR1 ships as HLSL source and is compiled to bytecode on this first use, so it
                       carries a VPOS input signature like the FSR1 passes (assembled bytecode would
                       lose it, and the texcoord input would never reach the shader). */
            void *compiled=NULL;size_t compiled_size=0;char *messages=NULL;
            int ok=void_hlsl_compile(sgsr1_hlsl,strlen(sgsr1_hlsl),"main","ps_3_0",0,NULL,NULL,0,NULL,NULL,NULL,0,&compiled,&compiled_size,&messages);
            if(ok){const MOJOSHADER_parseData *pd=MOJOSHADER_parse(MOJOSHADER_PROFILE_GLSL,"main",(const unsigned char *)compiled,(unsigned)compiled_size,NULL,0,NULL,0,NULL,NULL,NULL);
                if(!pd||pd->error_count)ok=0;if(pd)MOJOSHADER_freeParseData(pd);}
            if(!ok){if(messages){void_log("[postfx] SGSR1 compile failed: %s",messages);free(messages);}free(compiled);return 0;}
            uint32_t code=void_galloc((uint32_t)compiled_size);memcpy(GPTR(code),compiled,compiled_size);free(compiled);
            hr=FX(device,106,code,s);void_gfree(code);if(hr)return 0;
            postfx.shader[i]=MEM32(s);
            continue; /* SGSR1 reads texture[0]/[1] and writes the real target: no surface of its own. */
        }
        uint32_t code=void_galloc((uint32_t)sizes[i]);memcpy(GPTR(code),programs[i],sizes[i]);
        hr=FX(device,106,code,s);void_gfree(code);if(hr)return 0;
        postfx.shader[i]=MEM32(s);
        if(FX(device,23,i==2?w:iw,i==2?h:ih,1,1,21,0,s,0))return 0;
        postfx.texture[i]=MEM32(s);
        if(FX(postfx.texture[i],18,0,s))return 0;
        postfx.surface[i]=MEM32(s);
    }
    return 1;
}

static int fxpass(uint32_t source,uint32_t target,unsigned shader,uint32_t w,uint32_t h,uint32_t iw,uint32_t ih)
{
    struct timespec pass_t0;clock_gettime(CLOCK_MONOTONIC,&pass_t0);
    uint32_t d=postfx.device,s=postfx.scratch;
    float vertices[]={-.5f,-.5f,0,1,0,0,(float)w-.5f,-.5f,0,1,1,0,
        -.5f,(float)h-.5f,0,1,0,1,(float)w-.5f,(float)h-.5f,0,1,1,1};
    memcpy(GPTR(s+512),vertices,sizeof vertices);
    uint32_t viewport[]={0,0,w,h,0,0x3f800000};memcpy(GPTR(s+384),viewport,24);
    float constants[20]={
        (float)iw/w,(float)ih/h,.5f*iw/w-.5f,.5f*ih/h-.5f,
        1.f/iw,1.f/ih,1.f/iw,-1.f/ih,
        -1.f/iw,2.f/ih,1.f/iw,2.f/ih,0,4.f/ih,0,0,
        (float)iw,(float)ih,1.f/iw,1.f/ih};
    if(shader==1)constants[0]=.5f;
    if(shader==3){ /* SGSR1 constants: c0 input size and inverse, then the kernel parameters. */
        float sgsr[16]={(float)iw,(float)ih,1.f/iw,1.f/ih,-.5f,-.5f,8.f/255.f,2.f,
            .55f,2.181818f,23.f/255.f,1.f,512.f,.5f-512.f*8.f/255.f,0.0001f,0.001f};
        memcpy(constants,sgsr,sizeof sgsr);
        constants[16]=(float)w;constants[17]=(float)h;constants[18]=1.f/w;constants[19]=1.f/h;
    }
    memcpy(GPTR(s+640),constants,sizeof constants);
    uint32_t filter=(shader==3)?2u:1u; /* SGSR1 center tap needs bilinear filtering; its 12 taps land on texel centers. */
    int ok=!(FX(d,37,0,target)||FX(d,47,s+384)||FX(d,65,0,source)||FX(d,69,0,5,filter)||FX(d,69,0,6,filter)||
        FX(d,107,postfx.shader[shader])||FX(d,109,0,s+640,5)||FX(d,83,5,2,s+512,24));
    {struct timespec t1;clock_gettime(CLOCK_MONOTONIC,&t1);
     postfx.pass_ns[shader]+=(long long)(t1.tv_sec-pass_t0.tv_sec)*1000000000LL+(t1.tv_nsec-pass_t0.tv_nsec);}
    return ok;
}

/* Called before the original UP draw. A full-screen scene resolve precedes all HUD draws. */
int void_postfx_draw(uint32_t device,unsigned slot,const uint32_t *a,uint32_t *result)
{
    int choices=postfx_enabled(),fsr=choices&POSTFX_FSR1,aa=choices&POSTFX_FXAA,sgsr=choices&POSTFX_SGSR1;
    if(postfx.busy||postfx.frame_done||!choices)return 0;
    if(!((a[0]==4||a[0]==5)&&a[slot==83?1:3]==2))return 0;
    postfx.busy=1;
    uint32_t s=void_galloc(1024),rt=0,bb=0,tex=0,decl=0,ds=0,state=0;
    int handled=0;
    if(FX(device,58,7,s)||MEM32(s)||FX(device,58,27,s)||MEM32(s))goto done;
    if(FX(device,38,0,s)||(rt=MEM32(s))==0||FX(device,18,0,0,0,s)||(bb=MEM32(s))!=rt)goto done;
    if(FX(bb,12,s+32)||FX(device,48,s+80))goto done;
    uint32_t w=MEM32(s+56),h=MEM32(s+60);
    if(MEM32(s+80)||MEM32(s+84)||MEM32(s+88)!=w||MEM32(s+92)!=h)goto done;
    if(FX(device,64,0,s)||(tex=MEM32(s))==0||fxcall(tex,10,0,NULL)!=3||FX(tex,17,0,s+32)||!(MEM32(s+40)&1))goto done;
    uint32_t tw=MEM32(s+56),th=MEM32(s+60);
    if(FX(device,88,s)||(decl=MEM32(s))==0)goto done;
    MEM32(s+4)=65;if(FX(decl,4,s+128,s+4))goto done;
    uint32_t uv=UINT32_MAX,pos=UINT32_MAX;
    for(unsigned i=0;i<MEM32(s+4)&&i<65;++i){
        const uint8_t *e=GPTR(s+128+i*8);uint16_t stream,offset;memcpy(&stream,e,2);memcpy(&offset,e+2,2);
        if(stream==0&&e[4]==1&&e[6]==5&&e[7]==0)uv=offset;
        if(stream==0&&e[4]<=3&&e[6]==0&&e[7]==0)pos=offset;
    }
    uint32_t data=a[slot==83?2:6],stride=a[slot==83?3:7],count=slot==83?(a[0]==4?6:4):a[2];
    if(uv==UINT32_MAX||pos==UINT32_MAX||stride<uv+8||stride<pos+8||count<4||count>6||!void_vm_readable(data,stride*count))goto done;
    float lo[2]={1.e10f,1.e10f},hi[2]={-1.e10f,-1.e10f},pmin[2]={1.e10f,1.e10f},pmax[2]={-1.e10f,-1.e10f};
    for(unsigned i=0;i<count;++i){
        float p[2];memcpy(p,GPTR(data+i*stride+uv),8);
        for(unsigned j=0;j<2;++j){if(!isfinite(p[j]))goto done;lo[j]=fminf(lo[j],p[j]);hi[j]=fmaxf(hi[j],p[j]);}
        memcpy(p,GPTR(data+i*stride+pos),8);
        for(unsigned j=0;j<2;++j){if(!isfinite(p[j]))goto done;pmin[j]=fminf(pmin[j],p[j]);pmax[j]=fmaxf(pmax[j],p[j]);}
    }
    float spanx=pmax[0]-pmin[0],spany=pmax[1]-pmin[1];
    if(!((fabsf(spanx-2)<.02f&&fabsf(spany-2)<.02f)||(fabsf(spanx-w)<2&&fabsf(spany-h)<2)))goto done;
    uint32_t iw=(uint32_t)lroundf((hi[0]-lo[0])*tw),ih=(uint32_t)lroundf((hi[1]-lo[1])*th);
    if(iw<w/4||ih<h/4||iw>w||ih>h||lo[0]<-.01f||lo[1]<-.01f||hi[0]>1.01f||hi[1]>1.01f)goto done;
    if(!fsr&&!sgsr){iw=w;ih=h;}
    if(!fxresources(device,w,h,iw,ih))goto done;
    if(FX(device,59,1,s)||(state=MEM32(s))==0)goto done;
    if(!FX(device,40,s))ds=MEM32(s);
    uint32_t viewport[]={0,0,iw,ih,0,0x3f800000};memcpy(GPTR(s+32),viewport,24);
    if(FX(device,39,0)||FX(device,37,0,postfx.surface[0])||FX(device,47,s+32))goto restore;
    *result=fxcall(device,slot,slot==83?4:8,a);
    if(*result)goto restore;
    /* Fixed-function POSITIONT quad; the original state is restored before UI continues. */
    if(FX(device,92,0)||FX(device,89,0x104)||FX(device,57,7,0)||FX(device,57,27,0)||
        FX(device,57,15,0)||FX(device,57,52,0)||FX(device,57,174,0)||FX(device,57,168,15)||
        FX(device,57,194,0)||FX(device,57,22,1)||FX(device,69,0,1,3)||FX(device,69,0,2,3)||
        FX(device,69,0,5,1)||FX(device,69,0,6,1)||FX(device,69,0,11,0))goto restore;
    uint32_t input=postfx.texture[0];
    if(aa){if(!fxpass(input,(fsr||sgsr)?postfx.surface[1]:rt,2,iw,ih,iw,ih))goto restore;input=postfx.texture[1];}
    if(sgsr){
        /* One pass replaces EASU+RCAS; SGSR1 wins when both switches are set. */
        if(!fxpass(input,rt,3,w,h,iw,ih))goto restore;
    }else if(fsr){
        /* At 1:1 there is nothing to upscale: EASU would only blur the frame
         * before RCAS sharpens it. Keep the sharpen pass, skip the copy. */
        uint32_t rcas_src=input;
        if(iw!=w||ih!=h){
            if(!fxpass(input,postfx.surface[2],0,w,h,iw,ih))goto restore;
            rcas_src=postfx.texture[2];
        }
        if(!fxpass(rcas_src,rt,1,w,h,w,h))goto restore;
    }
    handled=1;
    postfx.frame_done=1;
    if(postfx_profile()&&++postfx.profile_frames>=240){ /* CPU submit time per pass, not GPU time. */
        double f=(double)postfx.profile_frames;
        void_log("[postfx] submits/frame ms easu %.3f rcas %.3f fxaa %.3f sgsr1 %.3f",
            postfx.pass_ns[0]/f/1e6,postfx.pass_ns[1]/f/1e6,postfx.pass_ns[2]/f/1e6,postfx.pass_ns[3]/f/1e6);
        memset(postfx.pass_ns,0,sizeof postfx.pass_ns);postfx.profile_frames=0;
    }
    if(!postfx.reported++)void_log("[postfx] scene %ux%u -> %ux%u, scaler %s, FXAA %s; HUD follows",iw,ih,w,h,sgsr?"SGSR1":fsr?"FSR1 EASU/RCAS":"none",aa?"on":"off");
restore:
    FX(device,37,0,rt);FX(device,39,ds);
    if(state)FX(state,5);
    FX(device,47,s+80);
    if(handled){FX(device,100,0,0,0,0);if(slot==84)FX(device,104,0);}
done:
    fxrelease(&state);fxrelease(&ds);fxrelease(&decl);fxrelease(&tex);fxrelease(&bb);fxrelease(&rt);
    void_gfree(s);postfx.busy=0;
    return handled;
}
