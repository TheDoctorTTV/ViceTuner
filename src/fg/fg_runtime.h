/* fg_runtime.h -- shared ABI between gtavi-unlockfps.elf and the injected
 * position-independent Frame Generation C runtime (fg_runtime.c). */
#pragma once
#include <stdint.h>
#if defined(__has_include)
#  if __has_include("offsets.h")
#    include "offsets.h"
#  else
#    include "../offsets.h"
#  endif
#else
#  include "offsets.h"
#endif

/* Fixed entry-table offsets inside FG_RUNTIME_BLOB (8-byte aligned tail jumps): */
#define FG_ENTRY_REG_BUFS2       0x00u
#define FG_ENTRY_SUBMIT_FLIP     0x08u
#define FG_ENTRY_TAA2U_EXEC      0x10u
#define FG_ENTRY_PSSR_EXEC       0x18u
#define FG_ENTRY_SET_FLIP_RATE   0x20u
#define FG_ENTRY_GET_FLIP_STATUS 0x28u
#define FG_ENTRY_PAD_READ_STATE  0x30u
#define FG_ENTRY_PAD_READ        0x38u
#define FG_ENTRY_SUBMIT_DCB      0x40u
#define FG_ENTRY_DCB_SET_FLIP    0x48u

/* FG_RT_BASE_MAGIC is embedded as a 64-bit immediate (movabsq) in fg_runtime.c
 * and lfc_runtime.c and patched by the host to eboot.bin's 64-bit map base
 * (100% XOM-safe, allowing the blob to execute from any 64-bit PF_X cave such
 * as a game-private app0 PRX .text tail). All fixed eboot.bin RVAs live in
 * offsets.h. */
#define FG_RT_BASE_MAGIC       0x4756464742415345ULL /* 'GVFGBASE' */
#define FG_RT_BASE_MAGIC_ASM   "0x4756464742415345"

/* Layout of the 32 MB FrameGen buffer (c->fg_buf_va):
 *   +0x00000000..+0x01fdffff : 4K R10G10B10A2_UNORM generated frame (buf[2])
 *   +0x01fe0000..+0x01ffffff : 128 KB scratchpad (fence, T# descriptors, shader, CB ring) */
#define FG_SCRATCH_OFF         0x01fe0000ull
#define FG_BUF3_OFF            0x02000000ull   /* +32 MB: 4th swapchain buffer (buf[3]) */
#define FG_VEL_TD_OFF          0x0180ull   /* 32-byte RG16F velocity T# descriptor */
#define FG_DEP_TD_OFF          0x01a0ull   /* 32-byte R32F depth T# descriptor */
#define FG_FENCE_OFF           0x01c0ull   /* GPU release_mem fence dword (64B-aligned, disp8 from sched) */
#define FG_LAST_SKIPS_OFF      0x01c4ull   /* 60 Hz VBlank phase-nudge counter */
#define FG_SCHED_OFF           0x0200ull   /* fg_pace_ctl hardware flip-timing state */
#define FG_DESC0_OFF           0x0500ull   /* 256-byte descriptor table slot 0 */
#define FG_DESC1_OFF           0x0600ull   /* 256-byte descriptor table slot 1 */
#define FG_SLOT_TD_OFF         0x0700ull   /* 4x64 B per-held_q-slot vel_td+dep_td snapshots */
#define FG_SHADER_OFF          0x0800ull   /* 256-byte aligned gfx1013 compute ISA (up to 10 KB) */
#define FG_CB0_OFF             0x3000ull   /* 4 KB PM4 command buffer slot 0 */
#define FG_CB1_OFF             0x4000ull   /* 4 KB PM4 command buffer slot 1 */
#define FG_HIST_OFF            0x5000ull   /* u32 size, frame: what the depth history holds */

/* Depth history (data-only mode): buf[3]'s 32 MB hold the depth of the last two real frames
 * instead of a picture, so Smooth/MOTION 2x then draw into buf[2] only. Never with 3x.
 *   +0 MB, +8 MB: depth as half floats, one frame each;  +16 MB: splat buffer, u32 per texel */
#define FG_PP_DEPTH_HISTORY    (1u << 27)
#define FG_HIST_BYTES          0x00800000u /* one frame, up to 4 M texels */

/* Carried motion: two extra passes on the motion grid run before the blend. Every texel of the
 * newest frame moves itself half a frame back into the splat buffer, the nearest one wins, and
 * the blend reads there what lies over each pixel. Needs the depth history and the PM4 with
 * FG_PM4_CARRY in it. */
#define FG_PP_CARRY            (1u << 28)
#define FG_CLEAR_PGM           0x1c00u     /* in shader_code; .org in fg_blend.s */
#define FG_CARRY_PGM           0x1d00u

struct fg_rt_ctrl {
    uint32_t fg_paused;        /* +0x00: 0 = active, 1 = paused live (no restart) */
    uint32_t atw_disabled;     /* +0x04: 0 = ATW active (default), 1 = ATW off live */
    uint32_t fg_mode;          /* +0x08: 0 = Low-Latency (N+0.5), 1 = Smooth 2x, 2 = Smooth 3x, 3 = MOTION 2x */
    uint32_t pp_flags;         /* +0x0c: [7:0]=sharp, [15:8]=depth_fx, [23:16]=dof_focus, [24]=reflex, [25]=motion, [26]=enhanced HUD, [27]=depth history, [28]=carried motion */
};
_Static_assert(sizeof(struct fg_rt_ctrl) == 16, "fg_rt_ctrl must be 16 bytes");

#define FG_CTX_MAGIC           0x47465647u /* 'GVFG' */
#define FG_BUF_IDX_A           14      /* high VideoOut slot for FG mid frame (t=0.5 / 0.333) */
#define FG_BUF_IDX_B           15      /* high VideoOut slot for FG 3x frame (t=0.667) */
#define FG_BUF_SET_IDX         3       /* dedicated VideoOut buffer set (clear of game's 0..1) */

#define FG_BUFFER_REGISTERED   0x08u
#define FG_BUFFER_REREGISTERED 0x20u
#define FG_BUFFER_SDR          0x40u /* 8-bit SDR swapchain (8_8_8_8_UNORM vs 10-bit HDR) */

#define FG_BUFFER_UNSUPPORTED  0x80u

/* VideoOut attribute 2 is 80 bytes. On PS5 the high byte of the format
 * at +0x20 identifies the layout. Lower flags vary independently of it.
 * Never infer the layout from alpha: opaque SDR and HDR both have bits 31:30 set. */
static inline uint32_t fg_swap_flags(const void *attr) {
    uint8_t format = attr ? ((const uint8_t *)attr)[0x27] : 0u;
    if (format == 0x80u) return FG_BUFFER_SDR;
    if (format == 0x81u) return 0u;
    return FG_BUFFER_UNSUPPORTED;
}

/* Shader flags 19:21 apply only to the 2x midpoint, never the real
 * post-processing pass or either phase of Smooth 3x. Bit 3 selects a buffer.
 * Flag 22 (carried motion) is only ever set in data-only mode, which has no other phases. */
static inline uint32_t fg_shader_flags(uint32_t phase, uint32_t pp, uint32_t sdr) {
    uint32_t word = (phase & 3u) | ((phase & 4u) << 16) | ((pp << 8) & 0xff03ff00u) |
                    ((pp >> 6) & 0x400000u);
    if ((phase & 7u) == 1u && (pp & (1u << 25)))
        word |= ((pp >> 6) & 0x180000u) | (sdr ? 0u : (1u << 21));
    return word;
}

/* Immutable function-pointer & config table placed in RELRO padding (0xa3eda40,
 * untouched by crt0 .bss zeroing). */
struct fg_rt_syms {
    uint32_t magic;            /* +0x00 */
    uint32_t flags;            /* +0x04: bit0=buf2, bit1=gpu_dma, bit2=pace, bit3=rdna2_cs */
    uint64_t base;             /* +0x08: eboot.bin map base */
    uint64_t fn_reg_bufs2;     /* +0x10: sceVideoOutRegisterBuffers2 */
    uint64_t fn_submit_flip;   /* +0x18: sceVideoOutSubmitFlip */
    uint64_t fn_taa2u_exec;    /* +0x20: TAA2U::Execute */
    uint64_t fn_pssr_exec;     /* +0x28: PSSR::Execute */
    uint64_t fn_alloc_dmem;    /* +0x30: sceKernelAllocateDirectMemory */
    uint64_t fn_map_dmem;      /* +0x38: sceKernelMapDirectMemory */
    uint64_t fn_dmem_size;     /* +0x40: sceKernelGetDirectMemorySize */
    uint64_t fn_proc_time_us;  /* +0x48: sceKernelGetProcessTime */
    uint64_t fn_get_flip_st;   /* +0x50: sceVideoOutGetFlipStatus */
    uint64_t fn_set_flip_rate; /* +0x58: sceVideoOutSetFlipRate */
    uint64_t fn_agc_compute;   /* +0x60: libSceAgcDriver async compute submit */
    uint64_t fn_pth_create;    /* +0x68: scePthreadCreate */
    uint64_t fn_usleep;        /* +0x70: sceKernelUsleep */
    char     thr_name[8];      /* +0x78: "fg_pace\0" */
    uint32_t out_w;            /* +0x80: swapchain output width (3840/2560/1920) */
    uint32_t out_h;            /* +0x84: swapchain output height (2160/1440/1080) */
    uint32_t inv_out_w_bits;   /* +0x88: IEEE-754 bits of 1.0f / out_w */
    uint32_t inv_out_h_bits;   /* +0x8c: IEEE-754 bits of 1.0f / out_h */
    uint32_t half_out_w_bits;  /* +0x90: IEEE-754 bits of 0.5f * out_w */
    uint32_t half_out_h_bits;  /* +0x94: IEEE-754 bits of 0.5f * out_h */
    uint32_t shader_size;      /* +0x98: PS5 Oberon gfx1013 shader size (<= 8192) */
    uint32_t tsc_khz;          /* +0x9c: CPU TSC frequency in kHz (for submit_tsc wait) */
    uint8_t  shader_code[8192];/* +0x00a0..+0x209f: PS5 Oberon gfx1013 ISA binary */
    /* +0x20a0..+0x21c7 (296 B): 73-dword GFX10 MEC async compute PM4 template + 1 unused.
     * Runtime patches 9 dynamic dwords per dispatch:
     *   [2]=sh_va>>8, [3]=sh_va>>40, [27]=desc_va lo, [28]=desc_va hi, [33]=desc_va>>8,
     *   [39]/[49]/[59]=clear/carry/blend pass >>8, [61]=out_w>>3, [62]=out_h>>3,
     *   [68]=fence_va lo, [69]=fence_va hi, [70]=seq. */
    uint32_t pm4_init[74];
    /* +0x21c8..+0x226f (168 B): per-resolution shader descriptor d[2..15] table.
     * Row 0 = 4K (3840x2160), Row 1 = 1440p (2560x1440), Row 2 = 1080p (1920x1080).
     * Elements [0..13] map to dt[34..47] (d[2..15]):
     *   [0]=1, [1]=out_w-1, [2]=out_h-1, [3]=0, [4]=right edge of the minimap box, [5]=(out_h*3)>>2,
     *   [6]=1.0f/out_w, [7]=1.0f/out_h, [8]=0.5f*out_w, [9]=0.5f*out_h (IEEE-754 bits),
     *   [10]=out_w, [11]=out_h, [12]=(out_w>>1)-24, [13]=(out_h>>1)-24. */
    uint32_t res_desc[3][14];
    uint64_t fn_pad_read_state;/* +0x2270: libScePad scePadReadState (for ATW) */
    uint64_t fn_unreg_bufs;    /* +0x2278: libSceVideoOut sceVideoOutUnregisterBuffers */
    uint64_t fn_submit_dcb;    /* +0x2280: libSceAgcDriver sceAgcDriverSubmitDcb */
    uint64_t fn_dcb_set_flip;  /* +0x2288: libSceAgc sceAgcDcbSetFlip */
};
_Static_assert(sizeof(struct fg_rt_syms) == 8848, "fg_rt_syms must be 8848 bytes");
_Static_assert(__builtin_offsetof(struct fg_rt_syms, pm4_init) == 0x20a0u,
               "pm4_init must be at +0x20a0");
_Static_assert(__builtin_offsetof(struct fg_rt_syms, res_desc) == 0x21c8u,
               "res_desc must be at +0x21c8");
_Static_assert(__builtin_offsetof(struct fg_rt_syms, fn_pad_read_state) == 0x2270u,
               "fn_pad_read_state must remain at +0x2270");

/* Host-side initializer macros for fg_rt_syms.pm4_init[74] & res_desc[3][14]. */
#define FG_PM4_INIT_TABLE { \
    /* [0..3]   SET_SH_REG COMPUTE_PGM_LO/HI (+0x20c): [2]=sh_va>>8, [3]=sh_va>>40 */ \
    0xc0027602u, 0x0000020cu, 0x00000000u, 0x00000000u, \
    /* [4..7]   SET_SH_REG COMPUTE_PGM_RSRC1/2 (+0x212): VGPRs/SGPRs, USER_SGPR=2 */ \
    0xc0027602u, 0x00000212u, 0xc02c01c7u, 0x00000984u, \
    /* [8..10]  SET_SH_REG COMPUTE_PGM_RSRC3 (+0x228) = 0 */ \
    0xc0017602u, 0x00000228u, 0x00000000u, \
    /* [11..15] SET_SH_REG COMPUTE_NUM_THREAD_X/Y/Z (+0x207) = (8, 8, 1) */ \
    0xc0037602u, 0x00000207u, 0x00000008u, 0x00000008u, 0x00000001u, \
    /* [16..20] SET_SH_REG COMPUTE_RESOURCE_LIMITS / STATIC_THREAD_MGMT_SE0/1 (+0x215) */ \
    0xc0037602u, 0x00000215u, 0x00000000u, 0xffffffffu, 0xffffffffu, \
    /* [21..24] SET_SH_REG COMPUTE_STATIC_THREAD_MGMT_SE2/3 (+0x219) */ \
    0xc0027602u, 0x00000219u, 0xffffffffu, 0xffffffffu, \
    /* [25..28] SET_SH_REG COMPUTE_USER_DATA_0/1 (+0x240): [27]=desc_va lo, [28]=hi */ \
    0xc0027602u, 0x00000240u, 0x00000000u, 0x00000000u, \
    /* [29..36] ACQUIRE_MEM: range-targeted GL2_INV on 1 KB desc_va (GL2_RANGE=2, no GL2_WB)
     *          + fast GL1/GLV/GLK/GLM inv; [33]=desc_va>>8, [34]=desc_va>>40 */ \
    0xc0065800u, 0x00000000u, 0x00000004u, 0x00000000u, \
    0x00000000u, 0x00000000u, 0x0000000au, 0x000053a0u, \
    /* [37..59] room for FG_PM4_CARRY: one NOP over 22 dwords, whatever the runtime puts there */ \
    0xc0151000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, \
    /* [60..64] DISPATCH_DIRECT: [61]=grid_x, [62]=grid_y, [63]=1, [64]=5 (Wave64) */ \
    0xc0031502u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000005u, \
    /* [65..72] RELEASE_MEM (CS_DONE EOP, GL2_WB without GL2_INV, INT_SEL=3 write confirm): */ \
    /*          [68]=fence_va lo, [69]=fence_va hi, [70]=seq */ \
    0xc0064900u, 0x0620e528u, 0x23010000u, 0x00000000u, \
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, \
    0x00000000u \
}

/* Goes over dwords 37..59. Everything set before stays valid for all three dispatches. The grid
 * is 2736 x 1536 texels: every 16:9 motion buffer the depth history takes; the passes skip what
 * lies outside the real one. EVENT_WRITE CS_PARTIAL_FLUSH waits for a pass to finish; their
 * buffer accesses go straight to GL2, so no cache has to be flushed in between. */
#define FG_PM4_CARRY_AT 37u
#define FG_PM4_CARRY { \
    /* [37..39] SET_SH_REG COMPUTE_PGM_LO = clear pass; [40..44] dispatch; [45..46] wait */ \
    0xc0017602u, 0x0000020cu, 0x00000000u, \
    0xc0031502u, 0x00000156u, 0x000000c0u, 0x00000001u, 0x00000005u, \
    0xc0004600u, 0x00000407u, \
    /* [47..49] COMPUTE_PGM_LO = carry pass; [50..54] dispatch; [55..56] wait */ \
    0xc0017602u, 0x0000020cu, 0x00000000u, \
    0xc0031502u, 0x00000156u, 0x000000c0u, 0x00000001u, 0x00000005u, \
    0xc0004600u, 0x00000407u, \
    /* [57..59] COMPUTE_PGM_LO = blend pass */ \
    0xc0017602u, 0x0000020cu, 0x00000000u \
}

#define FG_RES_DESC_TABLE { \
    /* [0] 4K (3840x2160) */ \
    { 1u, 3839u, 2159u, 0u,  940u, 1620u, \
      0x39888889u, 0x39f2b9d6u, 0x44f00000u, 0x44870000u, 3840u, 2160u, 1896u, 1056u }, \
    /* [1] 1440p (2560x1440) */ \
    { 1u, 2559u, 1439u, 0u,  627u, 1080u, \
      0x39cccccdu, 0x3a360b61u, 0x44a00000u, 0x44340000u, 2560u, 1440u, 1256u,  696u }, \
    /* [2] 1080p (1920x1080) */ \
    { 1u, 1919u, 1079u, 0u,  470u,  810u, \
      0x3a088889u, 0x3a72b9d6u, 0x44700000u, 0x44070000u, 1920u, 1080u,  936u,  516u } \
}

/* Writable live telemetry & cross-thread state stored in eboot .bss (0xdc86900,
 * 256 bytes). Safe to be zero-initialized by crt0 on boot. */
struct fg_rt_ctx {
    uint32_t flip_count;       /* +0x00 */
    uint32_t last_flip_mode;   /* +0x04 */
    uint32_t last_buf_idx;     /* +0x08 */
    uint32_t last_dt_us;       /* +0x0c: exec-to-exec dt (us) */
    uint32_t avg_dt_us;        /* +0x10: EMA exec-to-exec dt (us) */
    uint32_t buf_idx_mask;     /* +0x14 */
    uint64_t last_exec_us;     /* +0x18 */
    int32_t  vo_handle;        /* +0x20 */
    uint32_t reg_state;        /* +0x24: bit0=seen,1=alloc,2=map,3=reg,4=enter,5=re-reg */
    int32_t  fg_alloc_rc;      /* +0x28: AllocateDirectMemory rc */
    int32_t  fg_map_rc;        /* +0x2c: MapDirectMemory rc */
    int32_t  fg_buf_rc;        /* +0x30: RegisterBuffers2 rc for buf[2] */
    uint32_t exec_count;       /* +0x34 */
    uint64_t fg_buf_va;        /* +0x38: mapped 32 MB FG output buffer VA */
    uint64_t fg_buf_phys;      /* +0x40: direct memory physical offset */
    uint64_t swap_bufs[2];     /* +0x48: game's buf[0] & buf[1] VAs */
    uint32_t exec_mode;        /* +0x58: 6 = TAA2U, 5 = PSSR */
    int32_t  flip_st_rc;       /* +0x5c: sceVideoOutGetFlipStatus rc */
    uint64_t gpu_ctx_va;       /* +0x60: fs:[-0x28] RAGE AGC GPU context */
    int32_t  game_flip_rate;   /* +0x68: last rate passed to SetFlipRate */
    int32_t  test_flip_rc;     /* +0x6c: rc of last SubmitFlip(buf[2]) */
    uint64_t flip_st_raw[8];   /* +0x70..+0xaf: first 64B of SceVideoOutFlipStatus */
    int32_t  gpu_rc1;          /* +0xb0: last async compute submit rc */
    int32_t  pace_thr_rc;      /* +0xb4: scePthreadCreate rc */
    uint32_t fg_flip_cnt;      /* +0xb8: total paced buf[2] flips issued */
    uint32_t fg_skip_cnt;      /* +0xbc: skipped (queue busy / late / stalled) */
    uint32_t pending_seq;      /* +0xc0: monotonically increasing FG job seq (atomic) */
    uint32_t last_real_buf;    /* +0xc4: last non-buf2 swapchain index (0 or 1) */
    uint64_t frame_ts_us;      /* +0xc8: timestamp of last real upscaler frame */
    int64_t  pending_flip_arg; /* +0xd0: flipArg for next buf[2] flip */
    uint64_t pending_base_ts;  /* +0xd8: real frame N-1 flip ts (0 if not yet landed) */
    uint64_t last_real_flip_ts;/* +0xe0: last observed real flip ts on game thread */
    uint64_t pace_thr_handle;  /* +0xe8: ScePthread handle */
    uint32_t pace_started;     /* +0xf0: 1 once pacing thread spawned */
    uint32_t gpu_done_seq;     /* +0xf4: last observed GPU fence value */
    uint32_t saw_buf2;         /* +0xf8: count of FlipStatus polls with curBuf==2 */
    uint16_t swap_w;           /* +0xfc: actual registered swapchain width from RegisterBuffers2 */
    uint16_t swap_h;           /* +0xfe: actual registered swapchain height from RegisterBuffers2 */
};
_Static_assert(sizeof(struct fg_rt_ctx) == 256, "fg_rt_ctx must be 256 bytes");
