/* x86 COM/guest memory boundary for native ARM64 DXVK. */
#include "com.h"
#include "d3d9_internal.h"
#include <errno.h>
#include <time.h>
#include "query_wait.inc"          /* android-port-native-libs: dxvk/ */

typedef struct dxvk_object {void_com_object com;void *native;unsigned kind;struct dxvk_object *next;} dxvk_object;
#define DXVK_OBJECT_BUCKETS 1024u
static dxvk_object *dxvk_objects[DXVK_OBJECT_BUCKETS];
static unsigned dxvk_object_bucket(unsigned kind,void *native)
{
    uintptr_t key=(uintptr_t)native>>4;
    return (unsigned)(key^(key>>11)^((uintptr_t)kind*0x9E3779B1u))&(DXVK_OBJECT_BUCKETS-1u);
}
extern uint32_t void_dxvk_native_call(unsigned,void *,unsigned,const uint32_t *);
extern uint32_t void_dxvk_native_create9(uint32_t);
extern uint32_t void_dxvk_native_addref(void *);
extern uint32_t void_dxvk_native_release(void *);
static uint32_t dxvk_guest_call(uint32_t,unsigned,unsigned,const uint32_t *);
/* Direct3D runs outside the host lock (core.c skips the gate of DXVK:: methods): the render thread makes some
 * 15,000 calls a frame and waited ~11 ms a frame for that lock. The bridge's tables and DXVK (not created
 * MULTITHREADED) take this lock instead; host state (guest heap, COM table, postfx, frame hooks) still takes
 * the host lock, always inside this one. Host code reaches Direct3D only through void_call_guest, which drops
 * the host lock first, so the order never inverts. */
/* Recursive, nearly always uncontended (UE3 calls Direct3D from its rendering thread): the owner's thread
 * pointer and a depth, a futex only when another thread waits. Cheaper than a recursive pthread mutex, which
 * cost the render thread 2% in trylock/unlock. */
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef SYS_membarrier
#define SYS_membarrier 283
#endif
#define DXVK_MB_PRIVATE_EXPEDITED 8
#define DXVK_MB_REGISTER_PRIVATE_EXPEDITED 16
static uint32_t dxvk_lock_word;            /* 0 free, 1 held, 2 held with waiters */
static void *dxvk_lock_owner;
static unsigned dxvk_lock_depth;            /* slow-path owner's recursion depth */
/* Asymmetric biased lock for the UE3 render thread: zero atomics / zero barriers on the
 * fast-owner thread; rare cross-thread callers synchronize via SYS_membarrier. Falls back
 * transparently to the futex lock above if membarrier is unavailable. */
static int dxvk_mb_ready;                   /* 0 uninit, 1 active, -1 unavailable */
static void *dxvk_fast_owner;
static uint32_t dxvk_fast_in_cs;
static uint32_t dxvk_slow_want;
static unsigned dxvk_fast_depth;
static inline void *dxvk_self(void){return __builtin_thread_pointer();}
static __attribute__((noinline)) void dxvk_lock_slow(void)
{
    uint32_t c=__atomic_exchange_n(&dxvk_lock_word,2,__ATOMIC_ACQUIRE);
    while(c){syscall(SYS_futex,&dxvk_lock_word,FUTEX_WAIT|FUTEX_PRIVATE_FLAG,2,NULL,NULL,0);
             c=__atomic_exchange_n(&dxvk_lock_word,2,__ATOMIC_ACQUIRE);}
}
static __attribute__((noinline)) int dxvk_lock_enter_slow(void *self)
{
    if(__atomic_load_n(&dxvk_lock_owner,__ATOMIC_RELAXED)==self){++dxvk_lock_depth;return 1;}
    uint32_t c=0;int fast=__atomic_compare_exchange_n(&dxvk_lock_word,&c,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
    if(!fast)dxvk_lock_slow();
    __atomic_store_n(&dxvk_lock_owner,self,__ATOMIC_RELAXED);dxvk_lock_depth=1;
    if(dxvk_mb_ready==1&&self!=dxvk_fast_owner){
        __atomic_store_n(&dxvk_slow_want,1u,__ATOMIC_RELAXED);
        syscall(SYS_membarrier,DXVK_MB_PRIVATE_EXPEDITED,0,0);
        while(__atomic_load_n(&dxvk_fast_in_cs,__ATOMIC_RELAXED)!=0u){
            fast=0;
            syscall(SYS_futex,&dxvk_fast_in_cs,FUTEX_WAIT|FUTEX_PRIVATE_FLAG,1u,NULL,NULL,0);
        }
        syscall(SYS_membarrier,DXVK_MB_PRIVATE_EXPEDITED,0,0);
    }
    return fast;
}
static __attribute__((noinline)) void dxvk_lock_leave_slow(void)
{
    if(--dxvk_lock_depth)return;
    if(dxvk_mb_ready==1&&__atomic_load_n(&dxvk_slow_want,__ATOMIC_RELAXED)!=0u){
        syscall(SYS_membarrier,DXVK_MB_PRIVATE_EXPEDITED,0,0);
        __atomic_store_n(&dxvk_slow_want,0u,__ATOMIC_RELAXED);
    }
    __atomic_store_n(&dxvk_lock_owner,NULL,__ATOMIC_RELAXED);
    if(__atomic_exchange_n(&dxvk_lock_word,0,__ATOMIC_RELEASE)==2)
        syscall(SYS_futex,&dxvk_lock_word,FUTEX_WAKE|FUTEX_PRIVATE_FLAG,1,NULL,NULL,0);
}
/* Must be called while holding the slow lock (dxvk_lock_word) on the render thread. */
static __attribute__((noinline)) void dxvk_mb_init_owner(void)
{
    if(dxvk_mb_ready!=0)return;
    if(syscall(SYS_membarrier,DXVK_MB_REGISTER_PRIVATE_EXPEDITED,0,0)==0){
        dxvk_fast_owner=dxvk_self();
        __atomic_store_n(&dxvk_mb_ready,1,__ATOMIC_RELEASE);
        void_log("[dxvk] asymmetric membarrier lock active for render thread");
    } else {
        __atomic_store_n(&dxvk_mb_ready,-1,__ATOMIC_RELEASE);
        void_log("[dxvk] membarrier unavailable (errno=%d); keeping futex lock",errno);
    }
}
/* Returns 0 if it had to wait. */
static __attribute__((always_inline)) inline int dxvk_lock_enter(void)
{
    void *self=dxvk_self();
    if(__builtin_expect(self==dxvk_fast_owner,1)){
        if(__builtin_expect(dxvk_fast_depth!=0,0)){++dxvk_fast_depth;return 1;}
        if(__builtin_expect(__atomic_load_n(&dxvk_lock_owner,__ATOMIC_RELAXED)!=self,1)){
            __atomic_store_n(&dxvk_fast_in_cs,1u,__ATOMIC_RELAXED);
            __asm__ __volatile__("":::"memory");
            if(__builtin_expect(__atomic_load_n(&dxvk_slow_want,__ATOMIC_RELAXED)==0u,1)){
                dxvk_fast_depth=1;
                return 1;
            }
            __atomic_store_n(&dxvk_fast_in_cs,0u,__ATOMIC_RELEASE);
            syscall(SYS_futex,&dxvk_fast_in_cs,FUTEX_WAKE|FUTEX_PRIVATE_FLAG,1,NULL,NULL,0);
        }
    }
    return dxvk_lock_enter_slow(self);
}
static __attribute__((always_inline)) inline void dxvk_lock_leave(void)
{
    if(__builtin_expect(dxvk_self()==dxvk_fast_owner&&dxvk_fast_depth!=0,1)){
        if(__builtin_expect(--dxvk_fast_depth!=0,0))return;
        __asm__ __volatile__("":::"memory");
        __atomic_store_n(&dxvk_fast_in_cs,0u,__ATOMIC_RELAXED);
        __asm__ __volatile__("":::"memory");
        if(__builtin_expect(__atomic_load_n(&dxvk_slow_want,__ATOMIC_RELAXED)!=0u,0)){
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            syscall(SYS_futex,&dxvk_fast_in_cs,FUTEX_WAKE|FUTEX_PRIVATE_FLAG,1,NULL,NULL,0);
        }
        return;
    }
    dxvk_lock_leave_slow();
}
static void dxvk_return_float(uint32_t bits)
{
    float value;memcpy(&value,&bits,4);
#ifdef RECOMP_X87_WINDOW
    fp_window_push(value);
#else
    fp_push_impl(g_st,&g_fp_top,value);
#endif
}
#include "guest_methods.inc"   /* android-port-native-libs: build/dxvk/, made by tools/generate_dxvk_bridge.py */

void *void_dxvk_guest_memory(uint32_t va,uint32_t bytes,int write)
{
    if(!va||!(write?void_vm_writable(va,bytes):void_vm_readable(va,bytes)))
        void_lift_trap(g_cur_func,"DXVK invalid guest memory span");
    return GPTR(va);
}
uint32_t void_dxvk_guest_alloc(uint32_t bytes){int t=void_host_gate_enter();uint32_t va=void_galloc(bytes);void_host_gate_leave(t);return va;}
void void_dxvk_guest_free(uint32_t va){int t=void_host_gate_enter();void_gfree(va);void_host_gate_leave(t);}

/* Sidecar texture lookup for the Vulkan backend: maps a DXT level the guest
 * just uploaded to its pre-transcoded native block payload in the pack.
 * Pure mmap reads after the one-time init (no host lock), so this is safe
 * to call with the backend device lock held. The returned data stays valid
 * for the process lifetime (the pack is never unmapped); the caller copies
 * it synchronously. Block formats are Vulkan enum values (ASTC UNORM/SRGB
 * pairs), image format always UNORM with sRGB as the second view format. */
typedef struct VoidDxvkTextureHit {
    uint32_t vkFormat;
    uint32_t vkFormatSrgb;
    uint32_t width;
    uint32_t height;
    uint32_t size;
    const uint8_t *data;
} VoidDxvkTextureHit;
int void_dxvk_texture_lookup(uint32_t d3dFormat, uint32_t width, uint32_t height,
        const uint8_t *dxt, uint32_t bytes, VoidDxvkTextureHit *out)
{
    if (!out || !dxt || !bytes || !width || !height) return 0;
    memset(out, 0, sizeof(*out));
    texture_cache_hit hit;
    uint64_t key = void_texture_key(d3dFormat, width, height, dxt, bytes);
    static uint32_t astc_hits, astc_misses;
    if (!void_texture_cache_find_any(key, &hit)) {
        if (++astc_misses % 10000u == 0) void_log("[astc-sidecar] hits=%u misses=%u", astc_hits, astc_misses);
        return 0;
    }
    if (++astc_hits % 5000u == 0) void_log("[astc-sidecar] hits=%u misses=%u", astc_hits, astc_misses);
    if (hit.width != width || hit.height != height) return 0;
    uint32_t vk = 0, vks = 0;
    switch (hit.native->fourcc) {
    case FOURCC('H', '5', 'A', '4'): vk = 157; vks = 158; break;
    case FOURCC('H', '5', 'A', '5'): vk = 161; vks = 162; break;
    case FOURCC('H', '5', 'A', '6'): vk = 165; vks = 166; break;
    default: return 0;
    }
    out->vkFormat = vk;
    out->vkFormatSrgb = vks;
    out->width = hit.width;
    out->height = hit.height;
    out->size = hit.size;
    out->data = hit.data;
    return 1;
}
void void_dxvk_host_log(const char *text){void_log("[dxvk] %s",text);}
void *void_dxvk_unwrap_guest(uint32_t guest)
{
    if(!guest)return NULL;
    void_com_object *base=void_com_host(guest);
    uintptr_t off=(uintptr_t)base->cls-(uintptr_t)dxvk_classes;
    if(__builtin_expect(off<sizeof(dxvk_classes)&&(off%sizeof(*dxvk_classes))==0,1)){
        dxvk_object *object=(dxvk_object*)base;
        unsigned kind=(unsigned)(off/sizeof(*dxvk_classes));
        if(__builtin_expect(object->kind==kind,1))return object->native;
        void_lift_trap(g_cur_func,"DXVK object kind mismatch");
    }
    void_lift_trap(g_cur_func,"DXVK object has another COM owner");
    return NULL;
}
#define DXVK_BOUND_UNKNOWN UINT32_MAX
static uint32_t dxvk_last_dev_guest;
static void *dxvk_last_dev_native;
static int dxvk_recording_sb;
static uint8_t dxvk_rs_valid[256];
static uint32_t dxvk_rs_val[256];
static uint8_t dxvk_ss_valid[20][16];
static uint32_t dxvk_ss_val[20][16];
static uint32_t dxvk_bound_tex[20];
static uint32_t dxvk_bound_stream[16];
static uint32_t dxvk_bound_stream_off[16];
static uint32_t dxvk_bound_stream_stride[16];
static uint32_t dxvk_bound_indices, dxvk_bound_decl, dxvk_bound_vs, dxvk_bound_ps;

static inline int dxvk_sampler_slot(uint32_t sampler)
{
    if(sampler<16u)return (int)sampler;
    if(sampler>=256u&&sampler<=260u)return 16+(int)(sampler-257u<4u?sampler-257u:0u);
    return -1;
}
static void dxvk_state_cache_reset(void)
{
    memset(dxvk_rs_valid,0,sizeof dxvk_rs_valid);
    memset(dxvk_ss_valid,0,sizeof dxvk_ss_valid);
    for(unsigned i=0;i<20u;++i)dxvk_bound_tex[i]=DXVK_BOUND_UNKNOWN;
    for(unsigned i=0;i<16u;++i)dxvk_bound_stream[i]=DXVK_BOUND_UNKNOWN;
    dxvk_bound_indices=dxvk_bound_decl=dxvk_bound_vs=dxvk_bound_ps=DXVK_BOUND_UNKNOWN;
}
static void dxvk_destroy(void_com_object *base)
{
    dxvk_object *object=(dxvk_object*)base,**at=&dxvk_objects[dxvk_object_bucket(object->kind,object->native)];
    uint32_t g=object->com.guest;
    if(object->kind==2u&&g==dxvk_last_dev_guest){
        dxvk_last_dev_guest=0;dxvk_last_dev_native=NULL;dxvk_recording_sb=0;dxvk_state_cache_reset();
    } else if(object->kind>=4u&&object->kind<=7u){
        for(unsigned i=0;i<20u;++i)if(dxvk_bound_tex[i]==g)dxvk_bound_tex[i]=DXVK_BOUND_UNKNOWN;
    } else if(object->kind==10u){
        for(unsigned i=0;i<16u;++i)if(dxvk_bound_stream[i]==g)dxvk_bound_stream[i]=DXVK_BOUND_UNKNOWN;
    } else if(object->kind==11u&&dxvk_bound_indices==g){
        dxvk_bound_indices=DXVK_BOUND_UNKNOWN;
    } else if(object->kind==12u&&dxvk_bound_decl==g){
        dxvk_bound_decl=DXVK_BOUND_UNKNOWN;
    } else if(object->kind==13u&&dxvk_bound_vs==g){
        dxvk_bound_vs=DXVK_BOUND_UNKNOWN;
    } else if(object->kind==14u&&dxvk_bound_ps==g){
        dxvk_bound_ps=DXVK_BOUND_UNKNOWN;
    }
    while(*at&&*at!=object)at=&(*at)->next;
    if(*at)*at=object->next;
    free(object);
}
/* Each incoming native pointer already owns one reference. */
static uint32_t dxvk_wrap_native(unsigned,void *);
uint32_t void_dxvk_wrap_native(unsigned kind,void *native)
{
    int t=void_host_gate_enter();uint32_t guest=dxvk_wrap_native(kind,native);void_host_gate_leave(t);return guest;
}
static uint32_t dxvk_wrap_native(unsigned kind,void *native)
{
    if(!native)return 0;
    if(kind>=sizeof(dxvk_classes)/sizeof(*dxvk_classes))void_lift_trap(g_cur_func,"DXVK unknown COM interface");
    unsigned bucket=dxvk_object_bucket(kind,native);
    for(dxvk_object *object=dxvk_objects[bucket];object;object=object->next)
        if(object->native==native&&object->kind==kind){void_com_addref(&object->com);return object->com.guest;}
    dxvk_object *object=calloc(1,sizeof(*object));
    if(!object)void_fatal("DXVK object allocation failed");
    object->native=native;object->kind=kind;object->com.destroy=dxvk_destroy;
    uint32_t guest=void_com_wrap(&object->com,&dxvk_classes[kind],0);
    object->next=dxvk_objects[bucket];dxvk_objects[bucket]=object;
    return guest;
}
static uint32_t dxvk_guest_call_locked(uint32_t,unsigned,unsigned,const uint32_t *,int *);
static inline int dxvk_is_hot_device_slot(unsigned slot)
{
    switch(slot){
        case 57u: case 65u: case 69u: case 82u: case 87u:
        case 92u: case 94u: case 100u: case 104u: case 107u: case 109u:
            return 1;
        default:
            return 0;
    }
}
static uint32_t dxvk_guest_call(uint32_t guest,unsigned kind,unsigned slot,const uint32_t *args)
{
    if(!dxvk_lock_enter()){
        /* Lock order is Direct3D, then host: a caller holding the host lock here could deadlock. */
        static int said;
        if(void_host_gate_owned()&&!__atomic_exchange_n(&said,1,__ATOMIC_RELAXED))
            void_log("[dxvk] Direct3D call kind %u slot %u waited with the host lock held",kind,slot);
    }
    if(__builtin_expect(kind==2u&&dxvk_is_hot_device_slot(slot),1)){
        void *native;
        if(__builtin_expect(guest==dxvk_last_dev_guest&&dxvk_last_dev_native!=NULL,1)){
            native=dxvk_last_dev_native;
        } else {
            dxvk_object *object=void_com_host(guest);
            if(object->kind!=2u||object->com.cls!=&dxvk_classes[2u])void_lift_trap(g_cur_func,"DXVK vtable/interface mismatch");
            dxvk_last_dev_guest=guest;
            dxvk_last_dev_native=native=object->native;
            dxvk_recording_sb=0;
            dxvk_state_cache_reset();
        }
        uint32_t result=0u;
        /* Guest-side redundant state/bind filter: avoids void_dxvk_native_call,
         * void_com_host L3 misses, and DXVK state validation on unchanged binds. */
        if(__builtin_expect(!dxvk_recording_sb,1)){
            switch(slot){
                case 57u:{
                    uint32_t st=args[0],val=args[1];
                    if(st<256u&&st!=154u&&st!=181u&&dxvk_rs_valid[st]&&dxvk_rs_val[st]==val)goto hot_done;
                    result=void_dxvk_native_call(2u,native,57u,args);
                    if(result==0u&&st<256u&&st!=154u&&st!=181u){dxvk_rs_valid[st]=1;dxvk_rs_val[st]=val;}
                    goto hot_done;
                }
                case 65u:{
                    int s=dxvk_sampler_slot(args[0]);
                    if(s>=0&&dxvk_bound_tex[s]==args[1])goto hot_done;
                    result=void_dxvk_native_call(2u,native,65u,args);
                    if(result==0u&&s>=0)dxvk_bound_tex[s]=args[1];
                    goto hot_done;
                }
                case 69u:{
                    int s=dxvk_sampler_slot(args[0]);uint32_t ty=args[1],val=args[2];
                    if(s>=0&&ty<16u&&dxvk_ss_valid[s][ty]&&dxvk_ss_val[s][ty]==val)goto hot_done;
                    result=void_dxvk_native_call(2u,native,69u,args);
                    if(result==0u&&s>=0&&ty<16u){dxvk_ss_valid[s][ty]=1;dxvk_ss_val[s][ty]=val;}
                    goto hot_done;
                }
                case 87u:{
                    if(dxvk_bound_decl==args[0])goto hot_done;
                    result=void_dxvk_native_call(2u,native,87u,args);
                    if(result==0u)dxvk_bound_decl=args[0];
                    goto hot_done;
                }
                case 92u:{
                    if(dxvk_bound_vs==args[0])goto hot_done;
                    result=void_dxvk_native_call(2u,native,92u,args);
                    if(result==0u)dxvk_bound_vs=args[0];
                    goto hot_done;
                }
                case 100u:{
                    uint32_t st=args[0];
                    if(st<16u&&dxvk_bound_stream[st]==args[1]&&dxvk_bound_stream_off[st]==args[2]&&dxvk_bound_stream_stride[st]==args[3])goto hot_done;
                    result=void_dxvk_native_call(2u,native,100u,args);
                    if(result==0u&&st<16u){dxvk_bound_stream[st]=args[1];dxvk_bound_stream_off[st]=args[2];dxvk_bound_stream_stride[st]=args[3];}
                    goto hot_done;
                }
                case 104u:{
                    if(dxvk_bound_indices==args[0])goto hot_done;
                    result=void_dxvk_native_call(2u,native,104u,args);
                    if(result==0u)dxvk_bound_indices=args[0];
                    goto hot_done;
                }
                case 107u:{
                    if(dxvk_bound_ps==args[0])goto hot_done;
                    result=void_dxvk_native_call(2u,native,107u,args);
                    if(result==0u)dxvk_bound_ps=args[0];
                    goto hot_done;
                }
                default:break;
            }
        }
        result=void_dxvk_native_call(2u,native,slot,args);
    hot_done:
        dxvk_lock_leave();
        return result;
    }
    /* IDirect3D9 (device creation), Present, Reset and the device's Release run whole under the host lock: they
     * are rare and reach the frame hooks, the guest heap and postfx. Other Releases (shaders, every draw) take it
     * only for the last reference (void_com_release). */
    int whole=kind==1u||(kind==2u&&(slot==2u||slot==16u||slot==17u))||(kind==17u&&slot==3u);
    int gate=whole?void_host_gate_enter():0;
    uint32_t result=dxvk_guest_call_locked(guest,kind,slot,args,&gate);
    void_host_gate_leave(gate);
    dxvk_lock_leave();
    return result;
}
/* IDirect3D9 GetAdapterModeCount 6 / EnumAdapterModes 7: DXVK lists one mode, the Android display, and a game
 * may snap its fullscreen resolution to the listed modes. List the 16:9 sizes up to the display as well, so
 * the game's own resolution setting applies; the surface scales the
 * frame to the screen. On a wider display each of those heights is also listed in the display's own shape (width
 * rounded up to a multiple of 8, like the render size), so a frame that fills the screen is a listed mode too. The display
 * itself comes last, as the largest. At most 13 modes. */
#define DXVK_MODE_MAX 13u
static unsigned dxvk_modes(uint32_t *w,uint32_t *h)
{
    static const uint32_t sizes[][2]={{854,480},{960,540},{1024,576},{1280,720},{1366,768},{1600,900}};
    const char *dw=getenv("VOID_RENDER_WIDTH"),*dh=getenv("VOID_RENDER_HEIGHT");
    uint32_t width=dw?(uint32_t)atoi(dw):0,height=dh?(uint32_t)atoi(dh):0;
    unsigned n=0;
    for(unsigned i=0;i<sizeof sizes/sizeof*sizes;++i){
        if(!(sizes[i][0]<width&&sizes[i][1]<height))continue;
        if(w){w[n]=sizes[i][0];h[n]=sizes[i][1];}++n;
        uint32_t shaped=(uint32_t)((((uint64_t)sizes[i][1]*width+height/2)/height+7)/8*8);
        if(shaped>sizes[i][0]+8u&&shaped<width){   /* a 16:9 display only rounds: list nothing new */if(w){w[n]=shaped;h[n]=sizes[i][1];}++n;}
    }
    if(width&&height){if(w){w[n]=width;h[n]=height;}++n;}
    return n;
}
static uint32_t dxvk_guest_call_locked(uint32_t guest,unsigned kind,unsigned slot,const uint32_t *args,int *gate)
{
    if(kind==1u&&(slot==6u||slot==7u)){
        dxvk_object *d3d=void_com_host(guest);
        uint32_t native_count=void_dxvk_native_call(1u,d3d->native,6u,args);
        uint32_t w[DXVK_MODE_MAX],h[DXVK_MODE_MAX];unsigned n=dxvk_modes(w,h);
        if(!native_count||!n)return slot==6u?native_count:void_dxvk_native_call(1u,d3d->native,7u,args);
        if(slot==6u)return n;
        if(args[2]>=n||!args[3]||!void_vm_writable(args[3],16))return 0x8876086Cu;   /* D3DERR_INVALIDCALL */
        MEM32(args[3])=w[args[2]];MEM32(args[3]+4u)=h[args[2]];MEM32(args[3]+8u)=60u;MEM32(args[3]+12u)=args[1];
        return 0;
    }
    dxvk_object *object=void_com_host(guest);
    if(object->kind!=kind||object->com.cls!=&dxvk_classes[kind])void_lift_trap(g_cur_func,"DXVK vtable/interface mismatch");
    /* Verified guest_methods.inc: Device9 kind 2/Present 17; SwapChain9 kind 17/Present 3. */
    if((kind==2u&&slot==17u)||(kind==17u&&slot==3u)) {
        extern void void_adpf_dxvk_present(void);
        extern void void_postfx_present(uint32_t);
        if(dxvk_mb_ready==0)dxvk_mb_init_owner();
        void_postfx_present(kind==2u?guest:0);
        void_adpf_dxvk_present();
    }
    if(slot==1){void_dxvk_native_addref(object->native);return void_com_addref(&object->com);}
    if(slot==2){
        if(kind==2u&&object->com.refs==1){extern void void_postfx_reset(uint32_t);void_postfx_reset(guest);}
        void_dxvk_native_release(object->native);return void_com_release(&object->com);
    }
    extern int void_postfx_draw(uint32_t,unsigned,const uint32_t*,uint32_t*);
    extern void void_postfx_reset(uint32_t);
    if(kind==2u&&slot==16u){void_postfx_reset(guest);dxvk_recording_sb=0;dxvk_state_cache_reset();}
    if(kind==2u&&slot==60u){dxvk_recording_sb=1;dxvk_state_cache_reset();}
    if(kind==2u&&slot==61u)dxvk_recording_sb=0;
    if(kind==2u&&slot==89u)dxvk_bound_decl=DXVK_BOUND_UNKNOWN;
    if(kind==15u&&slot==5u)dxvk_state_cache_reset();
    uint32_t result;
    /* DrawPrimitiveUP 83 / DrawIndexedPrimitiveUP 84: postfx allocates guest memory. */
    if(kind==2u&&(slot==83u||slot==84u)&&!void_host_gate_owned())*gate=void_host_gate_enter();
    if(!(kind==2u&&(slot==83u||slot==84u)&&void_postfx_draw(guest,slot,args,&result)))
        result=void_dxvk_native_call(kind,object->native,slot,args);
    /* Verified guest_methods.inc: Query9 kind 16/GetData slot 7. No native
     * query or guest output pointer remains live across the machine unlock. */
    if(kind==16u&&slot==7u)dxvk_query_wait(result,args[2]);
    /* Games may ask GetData of queries DXVK holds unanswerable (begun, not ended, or never issued) and treat
     * D3DERR_INVALIDCALL as fatal (e.g. UE3's D3D9Query.cpp), where Windows drivers answer. Answer "done, visible": an
     * occlusion count that culls nothing, TRUE for an event query. */
    if(kind==16u&&slot==7u&&result==0x8876086Cu){
        if(args[0]&&args[1]>=4u&&void_vm_writable(args[0],4))MEM32(args[0])=args[1]==4u?100000u:1u;
        if(args[0]&&args[1]==8u&&void_vm_writable(args[0],8)){MEM32(args[0])=100000u;MEM32(args[0]+4u)=0;}
        result=0;
    }
    /* Bring-up diagnostics: a failing query call (Query9, or Device9 CreateQuery 118) and its arguments. */
    if((int32_t)result<0&&(kind==16u||(kind==2u&&slot==118u))){
        static int said;
        if(said++<32)void_log("[dxvk] call kind %u slot %u failed %08X (args %08X %08X %08X)",kind,slot,result,args[0],args[1],args[2]);
    }
    return result;
}
uint32_t void_dxvk_create9(uint32_t sdk){return void_dxvk_native_create9(sdk);}
