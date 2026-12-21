/* Adapted from Fsasdddd/lmi-uefi-touch-gpu cc95b64, MIT. See LICENSE. */
#include "xnu-bindings.h"

/* lmi A650 backend for the AnnibaleGPU user client. Explicit opt-in
 * follows authenticated normal mode AND exact GPU tile pixels. Serialized,
 * bounded submissions keep failed DMA dependencies until the RAM-run reboot.
 * The old board's power/stop/recovery code is never entered by this profile. */
#include "lmi-gpu-boot-regs.h"
typedef unsigned int u32;
typedef unsigned long long u64;
#define DESK __attribute__((noinline,unused))
#define DD __attribute__((unused))
extern u64 g_phys_base,g_phys_size;
extern int lmi_adreno_bind_space(u64);
extern int lmi_adreno_update_page(u64,u64,u64);
extern void lmi_adreno_commit_space(void);
extern void lmi_adreno_start_service(void);
extern u64 pa_of(u64),io_map(u64,u64),mach_absolute_time(void);
extern void *memset(void *,int,__SIZE_TYPE__);
extern int cache_sync(u64,u32,int),boot_arg(const char *,void *,int);
extern u32 rsc_read(volatile u32 *);
extern void rsc_write(volatile u32 *,u32),delay(u32,u32),log_line(const char *),log_hex(u64);
extern int lmi_gpu_cp_complete(volatile u32 *,volatile u32 *,volatile u32 *,u32);
extern int lmi_gpu_tile(u64,u32,volatile u32 *);
static const u32 canary DD=0x65065050;
struct desk_state {u64 pool;volatile u32 *gpu,*s,*g;u32 at,fence,done,failed,ready,async;};
static struct desk_state desktop;
static struct desk_state *DESK state(void) {
    return desktop.pool ? &desktop : 0;
}
u32 DESK lmi_gpu_desktop_canary(u32 v) {return v^*(volatile const u32 *)&canary;}
#ifdef LMI_GPU_POLL_HOST
extern u64 lmi_gpu_counter(void),lmi_gpu_counter_frequency(void);
#else
static u64 DESK lmi_gpu_counter(void) {
    u64 value;__asm__ volatile("isb\n\tmrs %0, cntvct_el0":"=r"(value)::"memory");return value;
}
static u64 DESK lmi_gpu_counter_frequency(void) {
    u64 value;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(value));return value;
}
#endif
/* Return -1 on a hardware fault, zero while busy and one when the ring is idle. */
static int DESK ring_idle(const struct desk_state *d) {
    if(rsc_read(d->s+0x9058/4)!=0x400 || rsc_read(d->s+0x48/4) ||
       rsc_read(d->gpu+0x821) || rsc_read(d->gpu+0x823) ||
       rsc_read(d->g+BOOT_GMU_AHB_FENCE_STATUS/4))return -1;
    return rsc_read(d->gpu+0x806)==d->at && rsc_read(d->gpu+0x807)==d->at &&
        !(rsc_read(d->gpu+0x210)&~1u);
}

static int DESK idle(struct desk_state *d) {
    if(d->failed)return 0;
    for(u32 n=0;n<1000;n++) {
        int status=ring_idle(d);
        if(status<0)break;
        if(status>0)return 1;
        /* Short submissions must not yield the single CPU for a scheduler
         * quantum at every 100us poll. Spin only the first 2ms, with interrupts
         * enabled; long waits retain the original yielding/fault path. */
        if(n<20) {
            u64 began=lmi_gpu_counter();
            while(lmi_gpu_counter()-began<1920) {}
        } else delay(100,1000);
    }
    d->failed=1;
    log_line("LMI_GPU_DESKTOP_FAULT_HELD\n");
    return 0;
}
static int DESK fail(struct desk_state *d) {
    d->failed=1;
    log_line("LMI_GPU_DESKTOP_RELEASE_HELD\n");
    return 0;
}
int DESK lmi_desktop_bound(void) {return state()!=0;}
int DESK lmi_desktop_ready(void) {struct desk_state *d=state();return d && d->ready && !d->failed;}

/* The hardware owns this word. A software submission does not finish a fence. */
static int DESK retire(struct desk_state *d) {
    volatile u32 *scratch=(void *)(d->pool+65536+64);
    if(!cache_sync((u64)scratch,64,0) || scratch[0]!=d->fence)return fail(d);
    if(d->done!=d->fence) {
        d->done=d->fence;
        if(d->done<=4 || !(d->done&15)) {
            log_line("LMI_GPU_DESKTOP_COMPLETED\n");
            log_hex(d->done);
            log_hex(d->at);
            log_hex(scratch[0]);
        }
    }
    return 1;
}

static int DESK drain(struct desk_state *d) {
    return !d->failed && (d->done==d->fence || (idle(d) && retire(d)));
}

/* For the rare full deferred-release list, where the caller holds a BO
 * pointer and must keep the service lock until it has disposed of it. */
int lmi_desktop_wait_pending(void);
int DESK lmi_desktop_wait_pending(void) {
    struct desk_state *d=state();
    return d && drain(d);
}

/* Fsasdddd/lmi-uefi-touch-gpu v58 keeps at most one batch in flight. */
u32 lmi_desktop_queue_depth(void);
u32 DESK lmi_desktop_queue_depth(void) {
    struct desk_state *d=state();
    return d && d->async ? 1 : 0;
}
int DESK lmi_desktop_parameter(u32 key,u64 *v) {
    if(!v)return 0;
    switch(key) {
    case 1:case 6:case 8:case 9:case 10:case 17:*v=0;break;
    case 2:*v=1152*1024;break;
    case 3:*v=0x06050002;break;
    case 4:*v=865000000;break;
    case 5:*v=mach_absolute_time();break;
    case 7:case 19:*v=1;break;
    case 16:*v=16;break;
    case 18:*v=6;break;
    default:return 0;
    }
    return 1;
}
int DESK lmi_desktop_map(u64 address,u64 phys,int ro) {
    struct desk_state *d=state();
    if(!d || !d->ready || d->failed || (address|phys)&4095 || address<0x20000000 || address>=0x100000000ull ||
       !phys || phys>>36 || phys<g_phys_base || g_phys_size<4096 || phys-g_phys_base>g_phys_size-4096)return 0;
    return drain(d) && lmi_adreno_update_page(address,phys,0xe40|(ro?128:0));
}
int DESK lmi_desktop_mapped(void) {
    struct desk_state *d=state();
    if(!d || !drain(d))return 0;
    lmi_adreno_commit_space();
    return 1;
}
int DESK lmi_desktop_unmap(u64 address,u64 bytes) {
    struct desk_state *d=state();
    if(!d || d->failed)return 0;
    if(!bytes || (address|bytes)&4095 || address<0x20000000 || address>=0x100000000ull ||
       bytes>0x100000000ull-address || !drain(d))return fail(d);
    for(u64 n=0;n<bytes;n+=4096)if(!lmi_adreno_update_page(address+n,0,0))return fail(d);
    lmi_adreno_commit_space();
    rsc_write(d->s+0x9610/4,2);rsc_write(d->s+0x97f0/4,0);
    for(u32 n=0;n<1000;n++) {
        if(!(rsc_read(d->s+0x97f4/4)&1))return 1;
        delay(1,1000);
    }
    return fail(d);
}
#ifndef LMI_GPU_POLL_HOST
static int DESK cache_clean_invalidate(u64 address,u32 bytes) {
    u64 ctr;
    __asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    u32 line=4u<<((ctr>>16)&15);
    if(line!=64 && line!=128)return 0;
    __asm__ volatile("dsb sy":::"memory");
    for(u64 at=address&~((u64)line-1);at<address+bytes;at+=line)
        __asm__ volatile("dc civac, %0"::"r"(at):"memory");
    __asm__ volatile("dsb sy":::"memory");
    return 1;
}
#endif
void DESK lmi_desktop_to_memory(void *p,u64 bytes) {
    struct desk_state *d=state();if(!d || d->failed)return;
    if(!bytes) {
#ifndef LMI_GPU_POLL_HOST
        __asm__ volatile("dsb sy":::"memory");
#endif
        return;
    }
    if(bytes>0xffffffffu || !p || (u64)p+bytes<(u64)p || !drain(d)) {fail(d);return;}
#ifndef LMI_GPU_POLL_HOST
    if(!cache_clean_invalidate((u64)p,(u32)bytes))fail(d);
#else
    if(!cache_sync((u64)p,(u32)bytes,1) || !cache_sync((u64)p,(u32)bytes,0))fail(d);
#endif
}
static void DESK word(struct desk_state *d,u32 value) {
    ((volatile u32 *)d->pool)[d->at]=value;d->at=(d->at+1)&8191;
}
/* Fixed known type7 headers retain parity. All user command streams are IBs;
 * their addresses/sizes are checked by the existing service before this ABI. */
u32 DESK lmi_desktop_submit(const u64 *addresses,const u32 *words,u32 count) {
    struct desk_state *d=state();
    if(!d || !d->ready || !addresses || !words || !count || count>128 || !drain(d))return 0;
    for(u32 i=0;i<count;i++)if(addresses[i]<0x20000000 || addresses[i]>=0x100000000ull ||
        addresses[i]&3 || !words[i] || words[i]>(0x100000000ull-addresses[i])/4)return 0;
    if(!d->async && (!idle(d) || !retire(d)))return 0;
    u32 fence=d->fence+1;if(!fence) {d->failed=1;return 0;}
    word(d,0x70460001);word(d,0x18);
    word(d,0x70460001);word(d,0x19);
    for(u32 i=0;i<count;i++) {word(d,0x70bf8003);word(d,(u32)addresses[i]);word(d,0);word(d,words[i]);}
    word(d,0x70268000);
    word(d,0x70460004);word(d,4);word(d,0x1010040);word(d,0);word(d,fence);
    if(!cache_sync(d->pool,32768,1)) {d->failed=1;return 0;}
    d->fence=fence;rsc_write(d->gpu+0x807,d->at);
    /* Once queued, return its real nonzero fence even on failure: the service
     * must mark every BO and IOSurface as outstanding, so it retains backing. */
    if(!d->async && idle(d))retire(d);
    return fence;
}
int DESK lmi_desktop_done(u32 fence) {
    struct desk_state *d=state();
    if(!d)return 0;
    if(fence<=d->done)return 1;
    if(fence>d->fence || d->failed)return 0;
    int status=ring_idle(d);
    if(status<0)return fail(d);
    return status>0 && retire(d);
}
u32 DESK lmi_desktop_last(void) {struct desk_state *d=state();return d?d->fence:0;}
void DESK lmi_desktop_worked(u64 *us,u32 *count,u32 by[7]) {
    /* No fabricated GPU time measurement; this backend has no timing packets. */
    *us=0;*count=0;for(u32 n=0;n<7;n++)by[n]=0;
}
void DESK lmi_desktop_report(const char *why) {
    struct desk_state *d=state();if(!d)return;
    log_line("LMI_GPU_DESKTOP_REPORT\n");log_line(why);log_line("\n");log_hex(d->fence);log_hex(d->done);log_hex(d->failed);
}
int DESK lmi_desktop_recover(void) {return 0;}
void DESK lmi_desktop_stop(void) {
    struct desk_state *d=state();if(d) {d->failed=1;log_line("LMI_GPU_DESKTOP_PARENTS_HELD\n");}
}

/* Called after the other kernel cores have stopped. Poll the published batch
 * even if the service has already stopped taking requests. */
int lmi_desktop_return_quiesce(void);
int DESK lmi_desktop_return_quiesce(void) {
    struct desk_state *d=state();
    if(!d || !d->async)return 1;
    const u64 started=lmi_gpu_counter();
    do {
        int status=ring_idle(d);
        if(status<0)return 0;
        if(status>0)return retire(d);
    } while(lmi_gpu_counter()-started<192000); /* 10 ms at the checked 19.2 MHz */
    return 0;
}
/* Linux v6.12 a6xx_hw_init and a6xx_set_ubwc_config, A650 branch.
 * The all-ones UCHE bases disable L2 bypass; they are not DMA allocations. */
static const u32 nc[][2] DD={
    {0x8e08,0x816},{0xb604,6},{0xae02,0x26},{0xe01,0x600000},{0x534,1},
    {0xe05,0xffffffc0},{0xe06,0x1ffff},{0xe07,0xfffff000},{0xe08,0x1ffff},
    {0xe09,0xfffff000},{0xe0a,0x1ffff},{0xe18,0x804},{0xe17,4}};
int DESK lmi_gpu_desktop(u64 pool,u32 bytes,volatile u32 *g) {
    u32 fetched=lmi_gpu_desktop_canary(0x1badb002);
    log_line("LMI_GPU_DESKTOP_BEGIN\n");log_hex(fetched);
    if(fetched!=0x7eabe052 || lmi_gpu_counter_frequency()!=19200000 || !pool || pool&4095 || bytes!=81920 || !g ||
       state())return 0;
    volatile u32 *gpu=(void *)io_map(0x3d00000,0x40000),*s=(void *)io_map(0x3da0000,0x10000);
    if(!gpu || !s || rsc_read(gpu+0x806)!=68 || rsc_read(gpu+0x807)!=68 || rsc_read(gpu+0x808)!=1 ||
       !lmi_gpu_cp_complete(gpu,s,g,68))return 0;
    u64 root=pa_of(pool+17*4096),l2=pa_of(pool+18*4096),l3=pa_of(pool+19*4096);
    if(!root || !l2 || !l3 || (root|l2|l3)&4095 || (root|l2|l3)>>36 ||
       rsc_read(s+0x9020/4)!=(u32)root || rsc_read(s+0x9024/4)!=((root>>32)|0x20000) ||
       rsc_read(s+0x9000/4)!=0xc000e7 || rsc_read(s+0x9010/4)!=0x38071 || rsc_read(s+0x9030/4)!=0x803519)return 0;
    for(u32 n=0;n<512;n++)if(((u64 *)(pool+17*4096))[n]!=(n==0?(l2|3):0) ||
       ((u64 *)(pool+18*4096))[n]!=(n==8?(l3|3):0) ||
       ((u64 *)(pool+19*4096))[n]!=(n<17?(pa_of(pool+4096*n)|(n>=8 && n<16?0xec3:0xe43)):0))return 0;
    if(!cache_sync(pool+65536+64,64,0))return 0;
    for(u32 n=16;n<32;n++)if(((volatile u32 *)(pool+65536))[n])return 0;
    for(u32 n=68;n<72;n++)if(((volatile u32 *)pool)[n])return 0;
    if(!lmi_adreno_bind_space(pool))return 0;
    struct desk_state *d=&desktop;
    d->pool=pool;d->gpu=gpu;d->s=s;d->g=g;d->at=68;
    log_line("LMI_GPU_DESKTOP_TABLES\n");log_hex(root);log_hex(l2);log_hex(l3);
    log_line("LMI_GPU_DESKTOP_NC\n");
    for(u32 n=0;n<sizeof(nc)/sizeof(nc[0]);n++) {
        rsc_write(gpu+nc[n][0],nc[n][1]);u32 v=rsc_read(gpu+nc[n][0]);
        log_hex(((u64)(0x3d00000+4*nc[n][0])<<32)|v);if(v!=nc[n][1]) {d->failed=1;return 0;}
    }
    const u32 packet[]={0x703d8003,0x1010044,0,0x650c0de4};
    for(u32 n=0;n<4;n++)word(d,packet[n]);
    if(!cache_sync(pool,384,1)) {d->failed=1;return 0;}
    rsc_write(gpu+0x807,72);
    if(!idle(d) || !cache_sync(pool+65536+64,64,0)) {d->failed=1;return 0;}
    u32 fence=((volatile u32 *)(pool+65536))[17];
    log_line("LMI_GPU_DESKTOP_BIND_FENCE\n");log_hex(72);log_hex(fence);
    if(fence!=0x650c0de4 || ((volatile u32 *)(pool+65536))[16]) {d->failed=1;return 0;}
    u32 async=0;
    d->async=boot_arg("lmi_gpu_async",&async,sizeof(async)) && async==1;
    if(d->async)log_line("LMI_GPU_DESKTOP_ASYNC_ENABLED\n");
    d->ready=1;log_line("LMI_GPU_DESKTOP_READY\n");log_hex(0x06050002);log_hex(1152*1024);log_hex(16);log_hex(1);log_hex(2);
    lmi_adreno_start_service();return 1;
}
/* Replaces the tile-only wrapper only in a compiled desktop profile. */
int DESK lmi_gpu_tile_opt(u64 pool,u32 bytes,volatile u32 *g) {
    u32 tile=0,desktop=0;
    int good=boot_arg("lmi_gpu_tile",&tile,4) && tile==1 && lmi_gpu_tile(pool,bytes,g);
    log_line("LMI_GPU_TILE_RESULT\n");log_hex(good);
    if(good) {
        good=boot_arg("lmi_gpu_desktop",&desktop,4) && desktop==1 && lmi_gpu_desktop(pool,bytes,g);
        log_line("LMI_GPU_DESKTOP_RESULT\n");log_hex(good);
    }
    return good;
}
