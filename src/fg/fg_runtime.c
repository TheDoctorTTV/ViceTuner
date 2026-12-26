/* fg_runtime.c -- position-independent C runtime injected into a clean PF_X
 * cave for Frame Generation (RDNA2 MCFG compute shader + adaptive pacing). */
#include "fg_runtime.h"
#include "fg_sched.h"

_Static_assert((FG_DESC0_OFF ^ 0x300ull) == FG_DESC1_OFF, "DESC0/DESC1 xor toggle");
_Static_assert(FG_SCHED_OFF + sizeof(struct fg_pace_ctl) <= FG_DESC0_OFF,
               "fg_pace_ctl overlaps FG_DESC0_OFF");
_Static_assert(FG_SHADER_OFF + sizeof(((struct fg_rt_syms *)0)->shader_code) <= FG_CB0_OFF,
               "shader_code overlaps FG_CB0_OFF");
_Static_assert(FG_RT_SYMS_RVA - FG_RT_CTRL_RVA == sizeof(struct fg_rt_ctrl),
               "fg_rt_ctrl must immediately precede fg_rt_syms in RELRO");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, pad_ry) == __builtin_offsetof(struct fg_pace_ctl, pad_rx) + 4u, "pad_rx/ry adjacent");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, game_ry) == __builtin_offsetof(struct fg_pace_ctl, game_rx) + 4u, "game_rx/ry adjacent");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, atw_calib_y) == __builtin_offsetof(struct fg_pace_ctl, atw_calib_n) + 4u, "atw_calib adjacent");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, atw_sens_y_q8) == __builtin_offsetof(struct fg_pace_ctl, atw_sens_x_q8) + 4u, "atw_sens adjacent");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, skip_gap)  == __builtin_offsetof(struct fg_pace_ctl, skip_fence) + 4u,  "skip_gap contiguous");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, skip_late) == __builtin_offsetof(struct fg_pace_ctl, skip_fence) + 8u,  "skip_late contiguous");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, skip_pend) == __builtin_offsetof(struct fg_pace_ctl, skip_fence) + 12u, "skip_pend contiguous");
_Static_assert(__builtin_offsetof(struct fg_pace_ctl, skip_rc)   == __builtin_offsetof(struct fg_pace_ctl, skip_fence) + 16u, "skip_rc contiguous");

typedef int32_t  (*fn_reg_bufs2_t)(int32_t, int32_t, int32_t, const void *, int32_t, const void *, int32_t, void *);
typedef int32_t  (*fn_unreg_bufs_t)(int32_t, int32_t);
typedef int32_t  (*fn_submit_flip_t)(int32_t, int32_t, int32_t, int64_t);
typedef int32_t  (*fn_get_flip_st_t)(int32_t, void *);
typedef int32_t  (*fn_set_flip_rate_t)(int32_t, int32_t);
typedef void    *(*fn_upscaler_exec_t)(void *, void *, void *);
typedef int32_t  (*fn_alloc_dmem_t)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
typedef int32_t  (*fn_map_dmem_t)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
typedef uint64_t (*fn_dmem_size_t)(void);
typedef uint64_t (*fn_proc_time_us_t)(void);
typedef int32_t  (*fn_agc_compute_t)(uint32_t pipe_id, const void *submit_info);
typedef int32_t  (*fn_pth_create_t)(void **, const void *, void *(*)(void *), void *, const char *);
typedef int32_t  (*fn_usleep_t)(uint32_t);
typedef int32_t  (*fn_pad_read_t)(int32_t, void *, int32_t);
typedef int64_t  (*fn_submit_dcb_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint32_t *(*fn_dcb_set_flip_t)(void *, uint32_t, int32_t, uint32_t, int64_t);

struct agc_submit_info {
    uint64_t cmd_va;
    uint32_t num_dwords;
    uint32_t flags;
};

struct dcb_probe {
    volatile struct fg_held_slot *slot;
    uint64_t eop_va;
    uint32_t eop_val;
};

/* Only use FG_LEAF on strictly zero-call pure leaf functions (x86_64-sie-ps5
 * rejects preserve_most, while no_caller_saved_registers is a standard x86
 * attribute that never fires -Wexcessive-regsave when the callee makes 0 calls). */
#define FG_LEAF __attribute__((noinline, no_caller_saved_registers))
#define FG_NOINLINE __attribute__((noinline))

__asm__(
    ".section .text.entry,\"ax\",@progbits\n"
    ".p2align 3\n"
    "fg_entry_table:\n"
    "  jmp fg_hook_reg_bufs2\n"
    "  .p2align 3\n"
    "  jmp fg_hook_submit_flip\n"
    "  .p2align 3\n"
    "  jmp fg_hook_taa2u_exec\n"
    "  .p2align 3\n"
    "  jmp fg_hook_pssr_exec\n"
    "  .p2align 3\n"
    "  jmp fg_hook_set_flip_rate\n"
    "  .p2align 3\n"
    "  jmp fg_hook_get_flip_status\n"
    "  .p2align 3\n"
    "  jmp fg_hook_pad_read_state\n"
    "  .p2align 3\n"
    "  jmp fg_hook_pad_read\n"
    "  .p2align 3\n"
    "  jmp fg_hook_submit_dcb\n"
    "  .p2align 3\n"
    "  jmp fg_hook_dcb_set_flip\n"
    "  .p2align 3\n"
    ".previous\n"
);

/* PS5 .text is execute-only (XOM): return fg_rt_syms via a single host-patched
 * movabsq immediate of (base + profile->fg_rt_syms_rva) so one blob serves all builds. */
static FG_LEAF const struct fg_rt_syms *fg_syms(void) {
    uintptr_t syms_va;
    __asm__("movabsq $" FG_RT_BASE_MAGIC_ASM ", %0" : "=r"(syms_va));
    return (const struct fg_rt_syms *)syms_va;
}
static inline struct fg_rt_ctx *fg_ctx(const struct fg_rt_syms *s) {
    return (struct fg_rt_ctx *)(uintptr_t)s->base;
}
static inline const volatile struct fg_rt_ctrl *fg_ctrl(const struct fg_rt_syms *s) {
    return (const volatile struct fg_rt_ctrl *)((const char *)s - sizeof(struct fg_rt_ctrl));
}
static FG_NOINLINE struct fg_pace_ctl *fg_sched(const struct fg_rt_ctx *c) {
    uint64_t va = __atomic_load_n(&c->fg_buf_va, __ATOMIC_ACQUIRE);
    return va ? (struct fg_pace_ctl *)(uintptr_t)(va + FG_SCRATCH_OFF + FG_SCHED_OFF) : (struct fg_pace_ctl *)0;
}
static FG_LEAF int valid_va(uint64_t va) {
    return (va >> 20) != 0ull && (va >> 47) == 0ull && (va & 3ull) == 0ull;
}
static inline int is_reg(const struct fg_rt_ctx *c) {
    return (__atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE) & FG_BUFFER_REGISTERED) != 0u;
}
static inline int is_fg_buf(int32_t cb) {
    return (uint32_t)(cb - FG_BUF_IDX_A) <= 1u;
}
static inline int is_60hz_mode(const struct fg_rt_ctx *c, uint32_t base_us) {
    /* True ONLY on real 60 Hz TVs (SetFlipRate(1) at 30 FPS). On 120 Hz HDMI
     * GTA VI requests rate==3 for 30 FPS; use full 120 Hz symmetric pacing there. */
    return __atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED) == 1 && base_us > 28000u;
}
static FG_NOINLINE int pace_active(const struct fg_rt_syms *s, const struct fg_rt_ctx *c) {
    return fg_ctrl(s)->fg_paused == 0u && is_reg(c) &&
           __atomic_load_n(&c->pace_started, __ATOMIC_ACQUIRE) == 1u &&
           c->pace_thr_rc == 0;
}
static FG_NOINLINE int ok_vel_dim(uint32_t w, uint32_t h) {
    return (w - 640u) <= 3200u && (h - 360u) <= 1800u;
}
static FG_LEAF uint32_t td_dim2d(const volatile uint32_t *td, uint32_t *out_h) {
    if (!td || !td[0] || (td[3] >> 28) != 9u) /* SQ_RSRC_IMG_2D */
        return 0u;
    *out_h = ((td[2] >> 14) & 0x3fffu) + 1u;
    return (((td[2] & 0xfffu) << 2) | ((td[1] >> 30) & 3u)) + 1u;
}
static inline void copydw(volatile void *dst, const volatile void *src, uint32_t n) {
    __asm__ volatile("rep movsl" : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
}
static inline void zerodw(volatile void *dst, uint32_t n) {
    uint32_t z = 0u;
    __asm__ volatile("rep stosl" : "+D"(dst), "+c"(n) : "a"(z) : "memory");
}
enum { SKIP_FENCE = 0u, SKIP_GAP = 1u, SKIP_LATE = 2u, SKIP_PEND = 3u, SKIP_RC = 4u };
static inline void note_skip(struct fg_rt_ctx *c, struct fg_pace_ctl *sched, uint32_t why) {
    (&sched->skip_fence)[why]++;
    c->fg_skip_cnt++;
}
static FG_NOINLINE void drain_held_q(const struct fg_rt_syms *s, struct fg_rt_ctx *c) {
    struct fg_pace_ctl *sched = fg_sched(c);
    if (!sched || !s->fn_usleep) return;
    volatile uint32_t *fence = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_FENCE_OFF));
    uint32_t spins = 0u;
    __atomic_store_n(&sched->held_flush, 1u, __ATOMIC_SEQ_CST);
    while (spins++ < 1000u) {
        if (__atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE) ==
            __atomic_load_n(&sched->held_tail, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&sched->pace_busy, __ATOMIC_ACQUIRE) == 0u &&
            *fence >= __atomic_load_n(&c->pending_seq, __ATOMIC_ACQUIRE))
            break;
        ((fn_usleep_t)(uintptr_t)s->fn_usleep)(200u);
    }
    __atomic_store_n(&sched->held_flush, 0u, __ATOMIC_RELEASE);
}
static FG_NOINLINE uint32_t target_frame_us(const struct fg_rt_ctx *c) {
    uint32_t g_us = *(const volatile uint32_t *)((const char *)c + (FG_TARGET_FT_US_RVA - FG_RT_CTX_RVA));
    if (g_us > 0u) {
        if ((g_us - 32000u) <= 3000u)
            return 33367u; /* 30 -> 60 FPS on 59.94/119.88 Hz HDMI */
        if (g_us < FG_SCHED_MIN_FRAME_US)
            return FG_SCHED_MIN_FRAME_US;
        if (g_us > FG_SCHED_MAX_FRAME_US)
            return FG_SCHED_MAX_FRAME_US;
        return g_us;
    }
    int32_t rate = __atomic_load_n(&c->game_flip_rate, __ATOMIC_RELAXED);
    return (rate == 1 || rate == 3) ? 33367u : 25000u;
}
static inline uint32_t select_frame_us(uint32_t base_us, uint32_t paced_us,
                                       uint32_t avg_us, int is_60hz) {
    return fg_sched_select_frame_us(base_us, paced_us, avg_us, is_60hz);
}
static inline void fill_swap_tsharp(uint32_t *t, uint64_t va,
                                    uint32_t w1_hi, uint32_t w2) {
    uint64_t va8 = va >> 8;
    t[0] = (uint32_t)va8;
    t[1] = w1_hi | (uint32_t)(va8 >> 32);
    t[2] = w2;
    t[3] = 0x91b00facu; /* 2D, sw_mode=27, RGBA */
    t[4] = 0u;
    t[5] = 0x00700000u;
    *(uint64_t *)(void *)(t + 6) = 0ull;
}
/* Emit exact 73-dword GFX10 MEC compute PM4 packet stream into cb[0..72]
 * from host-populated fg_rt_syms.pm4_init[] template + 12 dynamic dwords. */
static inline void emit_fg_cb(uint32_t *cb, const uint32_t *tpl, uint64_t sh_va,
                              uint64_t desc_va, uint64_t f_va,
                              uint32_t out_w, uint32_t out_h, uint32_t seq) {
    __asm__("" : "+r"(cb));
    copydw(cb, tpl, 73u);
    *(uint64_t *)(void *)(cb + 2)  = sh_va >> 8;
    *(uint64_t *)(void *)(cb + 27) = desc_va;
    uint32_t *cb2 = cb + 48; /* keeps every offset below in one byte */
    __asm__("" : "+r"(cb2));
    *(uint64_t *)(void *)(cb2 - 15) = desc_va >> 8;
    uint32_t pgm = (uint32_t)(sh_va >> 8);
    cb2[-9] = pgm + (FG_CLEAR_PGM >> 8);
    cb2[1]  = pgm + (FG_CARRY_PGM >> 8);
    cb2[11] = pgm;
    cb2[13] = out_w >> 3;
    cb2[14] = out_h >> 3;
    *(uint64_t *)(void *)(cb2 + 20) = f_va;
    cb2[22] = seq;
}
static FG_NOINLINE uint64_t sleep_until(const struct fg_rt_syms *s, uint64_t target,
                                        const volatile uint32_t *abort_flag) {
    uint64_t now;
    while ((now = ((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)()) < target) {
        if (abort_flag && __atomic_load_n(abort_flag, __ATOMIC_ACQUIRE) != 0u)
            break;
        uint64_t rem = target - now;
        if (rem > 1500ull) {
            uint32_t slp = (uint32_t)(rem - 1000ull);
            if (abort_flag && slp > 400u)
                slp = 400u;
            ((fn_usleep_t)(uintptr_t)s->fn_usleep)(slp);
        } else {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    return now;
}
static FG_NOINLINE int32_t poll_flip_st(const struct fg_rt_syms *s, int32_t vo_h,
                                        uint64_t *out_ts, int32_t *out_cb) {
    uint64_t st[16];
    if (!s->fn_get_flip_st || ((fn_get_flip_st_t)(uintptr_t)s->fn_get_flip_st)(vo_h, st) != 0)
        return -1;
    if (out_ts) *out_ts = st[1];
    if (out_cb) *out_cb = (int32_t)st[7];
    return (int32_t)(uint32_t)(st[6] >> 32);
}
static FG_NOINLINE int32_t wait_buf_idle(const struct fg_rt_syms *s,
                                         const struct fg_pace_ctl *sched,
                                         int32_t target_idx, uint32_t max_spins) {
    int32_t vo_h = __atomic_load_n(&fg_ctx(s)->vo_handle, __ATOMIC_RELAXED);
    uint32_t spins = 0u;
    for (;;) {
        if (__atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) != 0u)
            return -1;
        int32_t cb = -1, pend = poll_flip_st(s, vo_h, 0, &cb);
        if (pend < 0)
            return -1;
        if (cb != target_idx)
            return pend;
        if (spins++ >= max_spins)
            return -1;
        ((fn_usleep_t)(uintptr_t)s->fn_usleep)(200u);
    }
}
static FG_NOINLINE uint64_t try_fg_flip(const struct fg_rt_syms *s,
                                        struct fg_pace_ctl *sched,
                                        int32_t idx, int32_t fmode, int64_t farg) {
    struct fg_rt_ctx *c = fg_ctx(s);
    if (__atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) != 0u || !is_reg(c))
        return 0ull;
    int32_t rc = ((fn_submit_flip_t)(uintptr_t)s->fn_submit_flip)(
        __atomic_load_n(&c->vo_handle, __ATOMIC_RELAXED), idx, fmode, farg);
    c->test_flip_rc = rc;
    if (rc == 0) {
        c->fg_flip_cnt++;
        return ((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)();
    }
    note_skip(c, sched, SKIP_RC);
    return 0ull;
}
static FG_NOINLINE int wait_fence(const struct fg_rt_syms *s,
                                  const volatile uint32_t *fence, uint32_t seq,
                                  uint32_t max_spins) {
    if (!fence || !seq || !s->fn_usleep)
        return 0;
    uint32_t spins = 0u;
    while (*fence < seq && spins < max_spins) {
        spins++;
        ((fn_usleep_t)(uintptr_t)s->fn_usleep)(100u);
    }
    return (*fence >= seq) ? (spins ? 2 : 1) : 0;
}
static FG_NOINLINE void pace_wait_step(const struct fg_rt_syms *s, const struct fg_pace_ctl *sched,
                                       uint64_t t_next, uint64_t t_prev) {
    if (t_next < t_prev + 8100ull)
        t_next = t_prev + 8100ull;
    sleep_until(s, t_next, &sched->held_flush);
}
static FG_NOINLINE uint32_t dispatch_fg_compute(const struct fg_rt_syms *s, struct fg_rt_ctx *c,
                                                uint32_t curr_idx, uint32_t bidi_mode);
static FG_NOINLINE int run_fg_pass(const struct fg_rt_syms *s,
                                   struct fg_pace_ctl *sched,
                                   uint32_t cidx, uint32_t bidi_mode, int32_t max_q) {
    struct fg_rt_ctx *c = fg_ctx(s);
    int32_t target = (bidi_mode >= 3u) ? FG_BUF_IDX_B : FG_BUF_IDX_A;
    int32_t cur_q = wait_buf_idle(s, sched, target, (bidi_mode == 4u) ? 25u : 85u);
    uint32_t why = SKIP_PEND;
    if (cur_q >= 0 && cur_q <= max_q) {
        uint32_t seq = dispatch_fg_compute(s, c, cidx, bidi_mode);
        volatile uint32_t *fence = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_FENCE_OFF));
        int ok = wait_fence(s, fence, seq, (bidi_mode == 4u) ? 40u : 200u);
        __atomic_store_n(&c->gpu_done_seq, *fence, __ATOMIC_RELAXED);
        if (ok)
            return 1;
        why = SKIP_FENCE;
    }
    if (bidi_mode != 4u)
        note_skip(c, sched, why);
    return 0;
}
static FG_NOINLINE void pace_smooth_slot(const struct fg_rt_syms *s, struct fg_rt_ctx *c,
                                         struct fg_pace_ctl *sched) {
    __atomic_store_n(&sched->pace_busy, 1u, __ATOMIC_SEQ_CST);
    uint32_t qh = __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE);
    volatile struct fg_held_slot *slot = &sched->held_q[qh & 3u];
    uint32_t spins = 0u, slot_ready;
    while (!(slot_ready = __atomic_load_n(&slot->ready, __ATOMIC_ACQUIRE)) && is_reg(c) && spins++ < 2000u)
        ((fn_usleep_t)(uintptr_t)s->fn_usleep)(50u);
    if (!slot_ready && !is_reg(c))
        goto done;
    uint32_t sbuf = slot->buf & 1u;
    int32_t smode = (int32_t)slot->mode;
    int64_t sarg = (int64_t)slot->arg;
    int gpu_ready = slot_ready
        ? wait_fence(s, (const volatile uint32_t *)(uintptr_t)slot->eop_va, slot->eop_val, 1500u) : 0;
    const volatile struct fg_rt_ctrl *ctrl = fg_ctrl(s);
    uint32_t fmode_cfg = ctrl->fg_mode;
    uint32_t base_us = target_frame_us(c);
    int is_60hz = is_60hz_mode(c, base_us);
    uint32_t sm_us = base_us;
    if (!is_60hz) {
        uint32_t dt_eop = 0u;
        if (gpu_ready) {
            uint32_t t_eop = (uint32_t)((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)();
            if (sched->last_eop_us)
                dt_eop = t_eop - sched->last_eop_us;
            sched->last_eop_us = t_eop;
        }
        sm_us = fg_sched_smooth_update(sched->smooth_us, base_us, gpu_ready != 1, dt_eop);
        sched->smooth_us = sm_us;
    }
    int do_3x = (fmode_cfg == 2u && !is_60hz && sm_us <= 36000u && base_us >= 22000u);
    uint32_t step_us = do_3x ? (sm_us / 3u) : (sm_us >> 1);
    if (step_us < 8333u)
        step_us = 8333u;
    int64_t fg_arg = (sarg > 0) ? (sarg - 1) : 0;
    int mid_ok = 0, two_ok = 0;
    uint32_t pp_on = (ctrl->pp_flags & 0x3ffu) != 0u;
    uint32_t dst_b = (!do_3x && !(ctrl->pp_flags & (FG_PP_DEPTH_HISTORY | 0x3ffu))) ? (qh & 1u) : 0u;
    if (!ctrl->fg_paused && fmode_cfg >= 1u &&
        !__atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) && is_reg(c)) {
        if (!gpu_ready) {
            note_skip(c, sched, SKIP_FENCE);
        } else {
            /* Render BOTH FG1 and (in 3x) FG2 BEFORE releasing fg_done_head or flipping
             * FG1 so prev=swap[sbuf^1] and G-buffer vel/depth stay 100% pure Frame N. */
            mid_ok = run_fg_pass(s, sched, sbuf, (do_3x ? 2u : 1u) | (dst_b << 3), 1);
            if (mid_ok && do_3x)
                two_ok = run_fg_pass(s, sched, sbuf, 3u, 99);
        }
    }
    /* FG compute for slot qh finished reading vel/depth/prev: unblock next frame's DCBs
     * immediately so the game GPU overlaps with display pacing sleeps (zero GPU bubble). */
    __atomic_store_n(&sched->fg_done_head, qh + 1u, __ATOMIC_RELEASE);
    uint64_t t_prev = 0ull, t_next = c->last_real_flip_ts;
    if (mid_ok) {
        if (!is_60hz && t_next) {
            t_next += (uint64_t)step_us;
            pace_wait_step(s, sched, t_next, 0ull);
        }
        t_prev = try_fg_flip(s, sched, FG_BUF_IDX_A + (int32_t)dst_b, smode, fg_arg);
        if (t_prev > t_next + 1000ull)
            t_next = t_prev;
    }
    int32_t real_idx = (int32_t)sbuf;
    if (t_prev && !is_60hz) {
        if (two_ok) {
            t_next += (uint64_t)step_us;
            pace_wait_step(s, sched, t_next, t_prev);
            uint64_t t2 = try_fg_flip(s, sched, FG_BUF_IDX_B, smode, fg_arg);
            if (t2) {
                t_prev = t2;
                if (t2 > t_next + 1000ull)
                    t_next = t2;
            }
        } else if (fmode_cfg != 2u && pp_on &&
                   run_fg_pass(s, sched, sbuf, 4u, 99)) {
            real_idx = FG_BUF_IDX_B;
        }
        pace_wait_step(s, sched, t_next + (uint64_t)step_us, t_prev);
    }
    if (real_idx == FG_BUF_IDX_B &&
        (__atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) != 0u || !is_reg(c)))
        real_idx = (int32_t)sbuf;
    {
        int32_t vo_h = __atomic_load_n(&c->vo_handle, __ATOMIC_RELAXED);
        uint32_t tries = 0u;
        while (((fn_submit_flip_t)(uintptr_t)s->fn_submit_flip)(vo_h, real_idx, smode, sarg) != 0 &&
               tries++ < 400u && (tries < 40u || is_reg(c)))
            ((fn_usleep_t)(uintptr_t)s->fn_usleep)(250u);
        c->last_real_flip_ts = ((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)();
    }
done:
    __atomic_store_n(&sched->fg_done_head, qh + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&sched->held_head, qh + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&sched->pace_busy, 0u, __ATOMIC_RELEASE);
}
static void *fg_pace_thread(void *arg) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    struct fg_pace_ctl *sched = fg_sched(c);
    if (!sched)
        return 0;
    uint32_t last_rf = __atomic_load_n(&sched->real_flips, __ATOMIC_ACQUIRE);
    uint32_t idle_spins = 0u;
    uint64_t last_fg_flip_us = 0ull;
    (void)arg;
    for (;;) {
        int32_t vo_h = __atomic_load_n(&c->vo_handle, __ATOMIC_RELAXED);
        uint32_t rf = __atomic_load_n(&sched->real_flips, __ATOMIC_ACQUIRE);
        if (vo_h > 0 &&
            __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&sched->held_tail, __ATOMIC_ACQUIRE)) {
            pace_smooth_slot(s, c, sched);
            last_rf = __atomic_load_n(&sched->real_flips, __ATOMIC_ACQUIRE);
            continue;
        }
        uint32_t paused = fg_ctrl(s)->fg_paused;
        uint32_t fmode_cfg = fg_ctrl(s)->fg_mode;
        int smooth_idle = (fmode_cfg >= 1u && __atomic_load_n(&sched->sf_calls, __ATOMIC_RELAXED) > 0u);
        if (smooth_idle || rf == last_rf || vo_h <= 0 || paused != 0u || !is_reg(c)) {
            if (smooth_idle || paused != 0u)
                last_rf = rf;
            ((fn_usleep_t)(uintptr_t)s->fn_usleep)(
                paused ? 5000u : ((!smooth_idle && ++idle_spins >= 10u) ? 1500u : 200u));
            continue;
        }
        __atomic_store_n(&sched->pace_busy, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&sched->held_flush, __ATOMIC_SEQ_CST) != 0u || !is_reg(c)) {
            ((fn_usleep_t)(uintptr_t)s->fn_usleep)(200u);
            goto ll_done;
        }
        idle_spins = 0u;
        last_rf = rf;
        uint64_t base_real_ts = __atomic_load_n(&sched->last_real_us, __ATOMIC_ACQUIRE);
        uint32_t curr_idx = __atomic_load_n(&c->last_real_buf, __ATOMIC_ACQUIRE) & 1u;
        if (__atomic_load_n(&sched->real_flips, __ATOMIC_ACQUIRE) != rf)
            goto ll_done;
        if (wait_buf_idle(s, sched, FG_BUF_IDX_A, 50u) < 0) {
            note_skip(c, sched, SKIP_PEND);
            goto ll_done;
        }
        uint32_t seq = dispatch_fg_compute(s, c, curr_idx, (fmode_cfg == 1u || fmode_cfg == 3u) ? 1u : 0u);
        if (seq == 0u)
            goto ll_done;
        {
            uint32_t base_frame_us = target_frame_us(c);
            int is_60hz = is_60hz_mode(c, base_frame_us);
            uint32_t frame_us = select_frame_us(
                base_frame_us, __atomic_load_n(&sched->paced_frame_us, __ATOMIC_RELAXED),
                __atomic_load_n(&c->avg_dt_us, __ATOMIC_RELAXED), is_60hz);
            uint32_t half_dt = frame_us >> 1;
            uint32_t lead_dt = is_60hz ? 0u : (half_dt - 1000u);
            uint64_t target_us = base_real_ts + (uint64_t)lead_dt;
            uint64_t deadline_us = base_real_ts + (uint64_t)(is_60hz ? 14500u : (frame_us - 1500u));
            uint32_t cur_pending = 1u;
            volatile uint32_t *fence = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_FENCE_OFF));
            uint64_t now_flip = 0ull;
            int wait_ok = 0;
            for (;;) {
                now_flip = ((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)();
                uint32_t fv = *fence;
                __atomic_store_n(&c->gpu_done_seq, fv, __ATOMIC_RELAXED);
                if (__atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) != 0u ||
                    __atomic_load_n(&sched->real_flips, __ATOMIC_ACQUIRE) != rf)
                    break;
                if (is_60hz && cur_pending) {
                    int32_t p = poll_flip_st(s, vo_h, 0, 0);
                    if (p >= 0) cur_pending = (uint32_t)p;
                }
                int rdy = (fv >= seq && (!is_60hz || !cur_pending));
                if ((rdy && now_flip >= target_us) || now_flip >= deadline_us) {
                    wait_ok = rdy;
                    break;
                }
                uint32_t slp = (target_us > now_flip + 1500ull) ? 500u : ((is_60hz && cur_pending) ? 100u : 0u);
                if (slp)
                    ((fn_usleep_t)(uintptr_t)s->fn_usleep)(slp);
                else
                    __asm__ volatile("pause" ::: "memory");
            }
            if (wait_ok) {
                if (last_fg_flip_us && (now_flip - last_fg_flip_us) < (uint64_t)half_dt) {
                    note_skip(c, sched, SKIP_GAP);
                } else {
                    uint64_t fst_ts = 0ull;
                    int32_t cb = -1, pend = poll_flip_st(s, vo_h, &fst_ts, &cb);
                    if (pend >= 0) {
                        int late = ((uint32_t)cb <= 1u && base_real_ts && fst_ts > base_real_ts);
                        if (!late && pend <= (is_60hz ? 0 : 1)) {
                            uint64_t tf = try_fg_flip(s, sched, FG_BUF_IDX_A, 1,
                                                      __atomic_load_n(&sched->last_flip_arg, __ATOMIC_RELAXED));
                            if (tf)
                                last_fg_flip_us = tf;
                        } else {
                            note_skip(c, sched, late ? SKIP_LATE : SKIP_PEND);
                        }
                    } else {
                        c->fg_skip_cnt++;
                    }
                }
            } else {
                note_skip(c, sched, SKIP_FENCE);
            }
        }
    ll_done:
        __atomic_store_n(&sched->pace_busy, 0u, __ATOMIC_RELEASE);
    }
    return 0;
}
static inline void start_fg_pace_thread(const struct fg_rt_syms *s, struct fg_rt_ctx *c) {
    struct fg_pace_ctl *sched = fg_sched(c);
    if (__atomic_load_n(&c->pace_started, __ATOMIC_RELAXED) || c->exec_count < 35u ||
        !sched || !s->fn_pth_create || !s->fn_usleep || !s->fn_proc_time_us ||
        !s->fn_get_flip_st || !s->fn_submit_flip)
        return;
    void *thr = 0;
    *(volatile uint64_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_FENCE_OFF)) = 0ull;
    volatile uint8_t *sh_dst = (volatile uint8_t *)((uintptr_t)sched + (FG_SHADER_OFF - FG_SCHED_OFF));
    copydw(sh_dst, s->shader_code, s->shader_size >> 2);
    __asm__ volatile("sfence" ::: "memory");
    c->pace_thr_rc = ((fn_pth_create_t)(uintptr_t)s->fn_pth_create)(
        &thr, 0, fg_pace_thread, 0, s->thr_name);
    c->pace_thr_handle = (uint64_t)(uintptr_t)thr;
    __atomic_store_n(&c->pace_started, (c->pace_thr_rc == 0) ? 1u : 2u, __ATOMIC_RELEASE);
    if (c->pace_thr_rc == 0 && c->vo_handle > 0 && s->fn_set_flip_rate &&
        fg_ctrl(s)->fg_paused == 0u)
        ((fn_set_flip_rate_t)(uintptr_t)s->fn_set_flip_rate)(c->vo_handle, 0);
}
static inline void run_atw(const struct fg_rt_syms *s, struct fg_pace_ctl *sched,
                           const volatile uint32_t *pd, uint32_t *d) {
    int pd_ok = (pd && ok_vel_dim(pd[0], pd[1]));
    int nudge_on = (fg_ctrl(s)->atw_disabled == 0u);
    int a;
#pragma clang loop unroll(disable)
    for (a = 0; a < 2; a++) {
        int32_t game = (&sched->game_rx)[a];
        int32_t live = __atomic_load_n(&(&sched->pad_rx)[a], __ATOMIC_RELAXED);
        if (pd_ok) {
            int32_t mv_q8 = (fg_f32_bits_to_q8(pd[20 + a]) *
                             (int32_t)(d[12 + a] >> 1)) / (int32_t)pd[a];
            fg_atw_update_axis(&(&sched->atw_sens_x_q8)[a], &(&sched->atw_calib_n)[a],
                               game, mv_q8, a ? 90 : 120);
        }
        if (nudge_on)
            d[16 + a * 2] = fg_atw_axis_nudge_bits((&sched->atw_calib_n)[a], live, game,
                                                   (&sched->atw_sens_x_q8)[a], a ? 18 : 24);
        (&sched->game_rx)[a] = live;
    }
}
static FG_NOINLINE uint32_t dispatch_fg_compute(const struct fg_rt_syms *s, struct fg_rt_ctx *c,
                                                uint32_t curr_idx, uint32_t bidi_mode) {
    struct fg_pace_ctl *sched = fg_sched(c);
    if (!sched || !s->fn_agc_compute || !c->swap_bufs[0] || !c->swap_bufs[1] ||
        !is_reg(c) || __atomic_load_n(&sched->held_flush, __ATOMIC_ACQUIRE) != 0u)
        return 0u;
    uint64_t scratch_va = (uint64_t)(uintptr_t)sched - FG_SCHED_OFF;
    volatile uint32_t *fence = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_FENCE_OFF));
    uint32_t prev_seq = __atomic_load_n(&c->pending_seq, __ATOMIC_RELAXED);
    uint32_t seq = prev_seq + 1u;
    if (seq == 0u)
        seq = 2u; /* skip 0 sentinel while preserving odd/even CB/DESC slot parity */
    if (prev_seq > 1u && !wait_fence(s, fence, prev_seq - 1u, 40u))
        return 0u;
    uint64_t desc_va = scratch_va + FG_DESC0_OFF + ((uint64_t)(seq & 1u) << 8);
    uint32_t *dt = (uint32_t *)(uintptr_t)desc_va;
    uint32_t *d = dt + 32;
    __asm__("" : "+r"(d));
    uint32_t vel_w = 0u, vel_h = 0u, tries = 0u;
    const volatile uint32_t *vel_td = (const volatile uint32_t *)(uintptr_t)(scratch_va +
        ((bidi_mode & 7u)
            ? (FG_SLOT_TD_OFF + ((uint64_t)(__atomic_load_n(&sched->held_head, __ATOMIC_RELAXED) & 3u) << 6))
            : FG_VEL_TD_OFF));
    while (tries++ < 8u) {
        uint32_t s1 = __atomic_load_n(&sched->td_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) {
            __asm__ volatile("pause" ::: "memory");
            continue;
        }
        __asm__ volatile("" ::: "memory");
        copydw(dt + 24, vel_td, 8u);
        copydw(d + 24, vel_td + 8, 8u);
        __asm__ volatile("" ::: "memory");
        if (s1 == __atomic_load_n(&sched->td_seq, __ATOMIC_ACQUIRE)) {
            vel_w = td_dim2d(dt + 24, &vel_h);
            break;
        }
    }
    if (!ok_vel_dim(vel_w, vel_h))
        return 0u;
    uint32_t rs = __atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE);
    if (!(rs & FG_BUFFER_REGISTERED)) return 0u;
    uint32_t sw = __atomic_load_n(&c->swap_w, __ATOMIC_ACQUIRE);
    const uint32_t *rd = s->res_desc[(sw == 2560u) ? 1u : ((sw == 1920u) ? 2u : 0u)];
    {
        uint32_t w1_hi = (rs & FG_BUFFER_SDR) ? 0xc3800000u : 0xc3200000u;
        uint32_t w2 = (rd[1] >> 2) | (rd[2] << 14);
        uint64_t dst = c->fg_buf_va + ((bidi_mode >= 3u) ? FG_BUF3_OFF : 0ull);
        int bi;
#pragma clang loop unroll(disable)
        for (bi = 0; bi < 3; bi++)
            fill_swap_tsharp(dt + bi * 8,
                             (bi == 2) ? dst : c->swap_bufs[(curr_idx ^ (uint32_t)bi) & 1u],
                             w1_hi, w2);
    }
    d[0] = vel_w;
    d[1] = vel_h;
    copydw(d + 2, rd, 14u);
    d[16] = 0u;
    d[18] = 0u;
    {
        uint32_t dh = 0u, dw = td_dim2d(d + 24, &dh);
        uint32_t dep_ok = (dw == vel_w && dh == vel_h);
        d[17] = dep_ok;
        if ((bidi_mode & 7u) == 0u && dep_ok &&
            __atomic_load_n(&sched->pad_calls, __ATOMIC_RELAXED) > 0u) {
            const volatile uint32_t *pd = (prev_seq != 0u && *fence >= prev_seq)
                ? ((const volatile uint32_t *)(uintptr_t)(desc_va ^ 0x300ull) + 32)
                : 0;
            run_atw(s, sched, pd, d);
        }
        uint32_t pp = __atomic_load_n(&fg_ctrl(s)->pp_flags, __ATOMIC_RELAXED);
        d[19] = fg_shader_flags(bidi_mode, pp, rs & FG_BUFFER_SDR);
        /* Where the shader saves this frame's depth and finds the previous one's, as offsets
         * from desc_va; 0 = none. The older half counts only if it is the frame just before. */
        d[22] = 0u;
        d[23] = 0u;
        if (dep_ok && (pp & FG_PP_DEPTH_HISTORY) && vel_w * vel_h <= FG_HIST_BYTES / 2u) {
            uint32_t *hist = (uint32_t *)(uintptr_t)(scratch_va + FG_HIST_OFF);
            uint32_t frame = __atomic_load_n(&sched->held_head, __ATOMIC_RELAXED);
            uint32_t size = (vel_w << 16) | vel_h;
            uint32_t off = (uint32_t)(c->fg_buf_va + FG_BUF3_OFF - desc_va);
            uint32_t half = (frame & 1u) * FG_HIST_BYTES;
            d[22] = off + half;
            if (hist[0] == size && hist[1] + 1u == frame)
                d[23] = off + (half ^ FG_HIST_BYTES);
            hist[0] = size;
            hist[1] = frame;
        }
    }
    uint64_t cb_va = scratch_va + FG_CB0_OFF + ((uint64_t)(seq & 1u) << 12);
    emit_fg_cb((uint32_t *)(uintptr_t)cb_va, s->pm4_init, scratch_va + FG_SHADER_OFF, desc_va,
               (uint64_t)(uintptr_t)fence, d[12], d[13], seq);
    __asm__ volatile("sfence" ::: "memory");
    struct agc_submit_info info;
    info.cmd_va = cb_va;
    info.num_dwords = 73u;
    info.flags = 0u;
    c->gpu_rc1 = ((fn_agc_compute_t)(uintptr_t)s->fn_agc_compute)(0x48u, &info);
    if (c->gpu_rc1 == 0) {
        __atomic_store_n(&c->pending_seq, seq, __ATOMIC_RELEASE);
        return seq;
    }
    return 0u;
}
static FG_NOINLINE const uint32_t *get_param_td(const void *params, int k) {
    uint64_t pk = ((const uint64_t *)params)[k];
    if (!valid_va(pk)) return 0;
    uint64_t sub = *(const uint64_t *)(uintptr_t)(pk + 8u);
    if (!valid_va(sub)) return 0;
    uint64_t tptr = *(const uint64_t *)(uintptr_t)(sub + 0x78u);
    if (!valid_va(tptr)) return 0;
    return (const uint32_t *)(uintptr_t)tptr;
}
static FG_NOINLINE void *run_upscaler_frame(uint32_t mode, void *out, void *ctx, void *params) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    struct fg_pace_ctl *sched = fg_sched(c);
    c->exec_count++;
    c->exec_mode = mode;
    if (sched && params) {
        const uint32_t *vtd = get_param_td(params, 5);
        const uint32_t *dtd = 0;
        uint32_t vh = 0u, vw = td_dim2d(vtd, &vh);
        if (vw == 0u) {
            vtd = 0;
        } else if (vw >= 640u && vh >= 360u) {
            int k;
#pragma clang loop unroll(disable)
            for (k = 0; k < 8; k++) {
                const uint32_t *cand = get_param_td(params, k);
                uint32_t dh = 0u, dw = td_dim2d(cand, &dh);
                if (dw == vw && dh == vh && cand[0] != vtd[0] && ((cand[1] >> 20) & 0x1ffu) == 0x16u) {
                    dtd = cand;
                    break;
                }
            }
        }
        volatile uint32_t *vd = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_VEL_TD_OFF));
        volatile uint32_t *seqp = &sched->td_seq;
        uint32_t seq0 = __atomic_load_n(seqp, __ATOMIC_RELAXED);
        __atomic_store_n(seqp, seq0 + 1u, __ATOMIC_RELEASE);
        __asm__ volatile("" ::: "memory");
        if (vtd) copydw(vd, vtd, 8u); else vd[0] = 0u;
        if (dtd) copydw(vd + 8, dtd, 8u); else vd[8] = 0u;
        __asm__ volatile("" ::: "memory");
        __atomic_store_n(seqp, seq0 + 2u, __ATOMIC_RELEASE);
    }
    if (is_reg(c))
        start_fg_pace_thread(s, c);
    if (s->fn_proc_time_us) {
        uint64_t now = ((fn_proc_time_us_t)(uintptr_t)s->fn_proc_time_us)();
        if (pace_active(s, c) && c->last_exec_us && s->fn_usleep) {
            uint32_t target_us = target_frame_us(c);
            if (target_us > 18000u) {
                uint64_t next_us = c->last_exec_us + (uint64_t)target_us;
                if (is_60hz_mode(c, target_us) && sched) {
                    next_us = c->last_exec_us + 33000ull;
                    volatile uint32_t *last_skips = (volatile uint32_t *)((uintptr_t)sched - (FG_SCHED_OFF - FG_LAST_SKIPS_OFF));
                    uint32_t cur_skips = __atomic_load_n(&c->fg_skip_cnt, __ATOMIC_RELAXED);
                    if (cur_skips > *last_skips) {
                        *last_skips = cur_skips;
                        next_us += 2000ull;
                    }
                }
                if (now < next_us && (next_us - now) <= 50000ull)
                    now = sleep_until(s, next_us, 0);
            }
        }
        if (c->last_exec_us) {
            uint64_t dt64 = now - c->last_exec_us;
            if (dt64 - 1ull < (uint64_t)(FG_SCHED_STALL_US - 1u)) {
                uint32_t dt = (uint32_t)dt64;
                uint32_t prev_avg = __atomic_load_n(&c->avg_dt_us, __ATOMIC_RELAXED);
                c->last_dt_us = dt;
                __atomic_store_n(&c->avg_dt_us, prev_avg ? ((prev_avg * 7u + dt) >> 3) : dt, __ATOMIC_RELAXED);
            }
        }
        c->last_exec_us = now;
    }
    return ((fn_upscaler_exec_t)(uintptr_t)(mode == 6u ? s->fn_taa2u_exec : s->fn_pssr_exec))(out, ctx, params);
}
static inline void teardown_fg_bufs(const struct fg_rt_syms *s, struct fg_rt_ctx *c, int32_t handle) {
    uint32_t was_reg = __atomic_load_n(&c->reg_state, __ATOMIC_ACQUIRE);
    __atomic_fetch_and(&c->reg_state, ~(FG_BUFFER_REGISTERED | FG_BUFFER_SDR | FG_BUFFER_UNSUPPORTED), __ATOMIC_ACQ_REL);
    drain_held_q(s, c);
    if (!s->fn_unreg_bufs || handle < 0)
        return;
    struct fg_pace_ctl *sc = fg_sched(c);
    fn_usleep_t uslp = (fn_usleep_t)(uintptr_t)s->fn_usleep;
    uint32_t tries = 0u;
    int flipped = 0;
    while (tries++ < 100u) {
        int32_t cb = -1, pend = poll_flip_st(s, handle, 0, &cb);
        if (!is_fg_buf(cb) && pend <= 0)
            break;
        if (is_fg_buf(cb) && pend == 0 && !flipped && s->fn_submit_flip) {
            ((fn_submit_flip_t)(uintptr_t)s->fn_submit_flip)(
                handle, (int32_t)(c->last_real_buf & 1u), 1, sc->last_flip_arg);
            flipped = 1;
        }
        if (uslp) uslp(1000u);
    }
    uint32_t n = (was_reg & FG_BUFFER_REGISTERED) ? 5u : 1u;
    while (n-- && ((fn_unreg_bufs_t)(uintptr_t)s->fn_unreg_bufs)(handle, FG_BUF_SET_IDX) != 0)
        if (uslp) uslp(1000u);
}
static FG_NOINLINE void init_fg_dmem(const struct fg_rt_syms *s, struct fg_rt_ctx *c) {
    if (!s->fn_alloc_dmem || !s->fn_map_dmem || !s->fn_dmem_size)
        return;
    int64_t phys = 0;
    void *va = 0;
    uint64_t dmem_sz = ((fn_dmem_size_t)(uintptr_t)s->fn_dmem_size)();
    uint32_t buf_sz = 0x04000000u;
    c->fg_alloc_rc = ((fn_alloc_dmem_t)(uintptr_t)s->fn_alloc_dmem)(0, (int64_t)dmem_sz, buf_sz, 0x200000u, 3, &phys);
    if (c->fg_alloc_rc == 0) {
        __atomic_fetch_or(&c->reg_state, 2u, __ATOMIC_RELAXED);
        c->fg_map_rc = ((fn_map_dmem_t)(uintptr_t)s->fn_map_dmem)(&va, buf_sz, 0x33, 0, phys, 0x200000u);
        if (c->fg_map_rc == 0 && va) {
            __atomic_fetch_or(&c->reg_state, 4u, __ATOMIC_RELAXED);
            c->fg_buf_phys = (uint64_t)phys;
            struct fg_pace_ctl *sc = (struct fg_pace_ctl *)(uintptr_t)((uint64_t)(uintptr_t)va + FG_SCRATCH_OFF + FG_SCHED_OFF);
            __asm__("" : "+r"(sc));
            zerodw(sc, (uint32_t)(sizeof(*sc) / sizeof(uint32_t)));
            *(volatile uint32_t *)&sc->prev_wait_us = FG_SCHED_WAIT_UNKNOWN;
            __atomic_store_n(&c->fg_buf_va, (uint64_t)(uintptr_t)va, __ATOMIC_RELEASE);
        }
    }
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_reg_bufs2(int32_t handle, int32_t set_idx, int32_t start_idx,
                          const void *bufs, int32_t num, const void *attr,
                          int32_t category, void *option) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    fn_reg_bufs2_t orig = (fn_reg_bufs2_t)(uintptr_t)s->fn_reg_bufs2;
    __atomic_fetch_or(&c->reg_state, 0x10u, __ATOMIC_RELAXED);
    /* Fallback 120 Hz negotiation (#82) */
    {
        volatile uint32_t *f120_st = (volatile uint32_t *)((char *)c - (FG_RT_CTX_RVA - FORCE120_STATUS_RVA));
        if (handle >= 0 && *f120_st == 0u) {
            const uint64_t *f120_sym = (const uint64_t *)((const char *)s - (FG_RT_SYMS_RVA - FORCE120_SYM_RVA));
            if (f120_sym[1] && f120_sym[2]) {
                typedef int32_t (*fn_vo_cfg_t)(int32_t, int32_t, int32_t, int32_t, int32_t);
                int32_t ok = (((fn_vo_cfg_t)(uintptr_t)f120_sym[1])(handle, 15, 0, 0, 0) > 0 &&
                              ((fn_vo_cfg_t)(uintptr_t)f120_sym[2])(handle, 15, 0, 0, 0) >= 0);
                *f120_st = ok ? 1u : 2u;
            }
        }
    }
    if (c->fg_buf_va)
        teardown_fg_bufs(s, c, handle);
    int is_swap = ((set_idx | start_idx | (num ^ 2)) == 0 && bufs);
    uint32_t registration = FG_BUFFER_REGISTERED;
    if (is_swap) {
        uint32_t format = fg_swap_flags(attr);
        if (format == FG_BUFFER_UNSUPPORTED) {
            __atomic_fetch_or(&c->reg_state, FG_BUFFER_UNSUPPORTED, __ATOMIC_RELEASE);
            return orig(handle, set_idx, start_idx, bufs, num, attr, category, option);
        }
        __atomic_fetch_and(&c->reg_state, ~FG_BUFFER_UNSUPPORTED, __ATOMIC_RELAXED);
        registration |= format;
        const uint64_t *b = (const uint64_t *)bufs;
        uint64_t b0 = b[0], b1 = b[4];
        __atomic_store_n(&c->vo_handle, handle, __ATOMIC_RELAXED);
        __atomic_store_n(&c->swap_bufs[0], b0, __ATOMIC_RELEASE);
        __atomic_store_n(&c->swap_bufs[1], b1, __ATOMIC_RELEASE);
        uint32_t inf_w = s->out_w ? s->out_w : 3840u;
        if (b0 && b1) {
            uint32_t mb = (uint32_t)(((b1 > b0) ? (b1 - b0) : (b0 - b1)) >> 20);
            if ((mb - 4u) < 36u)
                inf_w = (mb < 12u) ? 1920u : ((mb < 24u) ? 2560u : 3840u);
        }
        __atomic_store_n(&c->swap_w, (uint16_t)inf_w, __ATOMIC_RELEASE);
        __atomic_store_n(&c->swap_h, (uint16_t)((inf_w * 9u) >> 4), __ATOMIC_RELEASE);
        __atomic_fetch_or(&c->reg_state, 1u, __ATOMIC_RELAXED);
        if (c->fg_buf_va) {
            volatile uint32_t *vd = (volatile uint32_t *)(uintptr_t)(c->fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF);
            vd[0] = 0u;
            vd[8] = 0u;
            __asm__ volatile("" ::: "memory");
            registration |= FG_BUFFER_REREGISTERED;
        } else {
            init_fg_dmem(s, c);
        }
    }
    int32_t rc = orig(handle, set_idx, start_idx, bufs, num, attr, category, option);
    if (is_swap && rc >= 0 && c->fg_buf_va) {
        uint64_t fg_b[8];
        zerodw(fg_b, 16u);
        fg_b[0] = c->fg_buf_va;
        fg_b[4] = c->fg_buf_va + FG_BUF3_OFF;
        c->fg_buf_rc = orig(handle, FG_BUF_SET_IDX, FG_BUF_IDX_A, fg_b, 2, attr, category, option);
        if (c->fg_buf_rc >= 0)
            __atomic_fetch_or(&c->reg_state, registration, __ATOMIC_RELEASE);
    }
    return rc;
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_submit_flip(int32_t handle, int32_t buf_idx, int32_t flip_mode, int64_t flip_arg) {
    const struct fg_rt_syms *s = fg_syms();
    fg_ctx(s)->flip_count++;
    return ((fn_submit_flip_t)(uintptr_t)s->fn_submit_flip)(handle, buf_idx, flip_mode, flip_arg);
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_set_flip_rate(int32_t handle, int32_t rate) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    __atomic_store_n(&c->game_flip_rate, rate, __ATOMIC_RELAXED);
    if (pace_active(s, c) && rate > 0) {
        rate = 0;
    } else if (rate > 2) {
        rate = 1; /* keep rate>2->1 clamp to prevent 120 Hz + 30 FPS SetFlipRate(3) boot crash */
    }
    return ((fn_set_flip_rate_t)(uintptr_t)s->fn_set_flip_rate)(handle, rate);
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_get_flip_status(int32_t handle, void *status_ptr) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    int32_t rc = ((fn_get_flip_st_t)(uintptr_t)s->fn_get_flip_st)(handle, status_ptr);
    if (rc == 0 && status_ptr) {
        struct fg_pace_ctl *sched = fg_sched(c);
        if (sched) {
            uint32_t spin = 0u;
            while (__atomic_exchange_n(&sched->busy, 1u, __ATOMIC_ACQUIRE) != 0u && ++spin < 256u)
                __asm__ volatile("pause" ::: "memory");
            if (spin < 256u) {
                const uint64_t *st = (const uint64_t *)status_ptr;
                if (handle != sched->last_vo_handle) {
                    sched->last_vo_handle = handle;
                    sched->last_flip_count = 0ull;
                }
                if (st[0] > sched->last_flip_count) {
                    int32_t cb = (int32_t)st[7];
                    sched->last_flip_count = st[0];
                    copydw(c->flip_st_raw, st, 16u);
                    if (is_fg_buf(cb)) {
                        c->saw_buf2++;
                    } else if ((uint32_t)cb <= 1u) {
                        uint32_t wait_us = fg_sched_wait_us(st[2], st[4], s->tsc_khz);
                        __atomic_store_n(&sched->last_flip_arg, (int64_t)st[3], __ATOMIC_RELAXED);
                        __atomic_store_n(&c->last_real_buf, (uint32_t)cb, __ATOMIC_RELEASE);
                        fg_sched_on_real_flip(sched, st[1], wait_us);
                    }
                }
                __atomic_store_n(&sched->busy, 0u, __ATOMIC_RELEASE);
            }
        }
        uint32_t *cb_out = (uint32_t *)status_ptr + 14;
        if (is_fg_buf((int32_t)*cb_out))
            *cb_out = __atomic_load_n(&c->last_real_buf, __ATOMIC_RELAXED) & 1u;
    }
    return rc;
}
static FG_NOINLINE int32_t pad_hook_common(int32_t handle, void *data, int32_t count, int is_read) {
    const struct fg_rt_syms *s = fg_syms();
    int32_t rc = ((fn_pad_read_t)(uintptr_t)s->fn_pad_read_state)(handle, data, count);
    if ((is_read ? (rc > 0) : (rc == 0)) && data) {
        const uint8_t *b = (const uint8_t *)data;
        struct fg_rt_ctx *c = fg_ctx(s);
        __atomic_store_n((uint32_t *)((char *)c - (FG_RT_CTX_RVA - VT_PAD_BTN_RVA)), *(const uint32_t *)data, __ATOMIC_RELAXED);
        struct fg_pace_ctl *sched = fg_sched(c);
        if (sched) {
            __atomic_store_n(&sched->pad_handle, handle, __ATOMIC_RELAXED);
            __atomic_store_n(&sched->pad_rx, (int32_t)b[6] - 128, __ATOMIC_RELAXED);
            __atomic_store_n(&sched->pad_ry, (int32_t)b[7] - 128, __ATOMIC_RELAXED);
            __atomic_fetch_add(&sched->pad_calls, 1u, __ATOMIC_RELAXED);
        }
    }
    return rc;
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_pad_read_state(int32_t handle, void *data) {
    return pad_hook_common(handle, data, 0, 0);
}
__attribute__((used, visibility("hidden")))
int32_t fg_hook_pad_read(int32_t handle, void *data, int32_t count) {
    return pad_hook_common(handle, data, count, 1);
}
__attribute__((used, visibility("hidden")))
void *fg_hook_taa2u_exec(void *out, void *ctx, void *params) {
    return run_upscaler_frame(6u, out, ctx, params);
}
__attribute__((used, visibility("hidden")))
void *fg_hook_pssr_exec(void *out, void *ctx, void *params) {
    return run_upscaler_frame(5u, out, ctx, params);
}
static inline void dcb_probe_eop(struct dcb_probe *p,
                                 struct fg_pace_ctl *sched, uint64_t a0, uint32_t reflex_on) {
    p->slot = 0;
    p->eop_val = 0u;
    if (!sched)
        return;
    __atomic_fetch_add(&sched->dcb_calls, 1u, __ATOMIC_RELAXED);
    uint32_t qh = __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE);
    uint32_t qn = __atomic_load_n(&sched->held_tail, __ATOMIC_ACQUIRE) - qh;
    if (qn > 4u) qn = 0u;
    if ((!qn && !reflex_on) || !valid_va(a0))
        return;
    const volatile uint64_t *qw = (const volatile uint64_t *)(uintptr_t)a0;
    uint64_t cur_va = qw[0];
    uint32_t cur_dw = (uint32_t)qw[1];
    if (!valid_va(cur_va) || (cur_dw - 4u) > 0xffffcu)
        return;
    volatile struct fg_held_slot *first_unready = 0, *matched = 0;
    uint32_t hop;
#pragma clang loop unroll(disable)
    for (hop = 0u; hop < 8u; hop++) {
        const volatile uint32_t *dw = (const volatile uint32_t *)(uintptr_t)cur_va;
        if (!matched && qn) {
            uint64_t len = (uint64_t)cur_dw * 4ull;
            for (uint32_t i = 0u; i < qn; i++) {
                uint32_t idx = (qh + i) & 3u;
                volatile struct fg_held_slot *cand = &sched->held_q[idx];
                if (!__atomic_load_n(&cand->ready, __ATOMIC_ACQUIRE)) {
                    if (!first_unready) first_unready = cand;
                    uint64_t d = sched->held_dcb[idx];
                    if (d == a0 || (d - cur_va) <= len) {
                        matched = cand;
                        break;
                    }
                }
            }
        }
        uint32_t nl = 0u;
        while (cur_dw >= 4u && nl++ < 16u) {
            uint32_t last = dw[cur_dw - 1u];
            if (last != 0x80000000u && last != 0xffff1000u) break;
            cur_dw--;
        }
        if (cur_dw < 4u)
            break;
        const volatile uint32_t *t4 = dw + (cur_dw - 4u);
        if (t4[0] != 0xc0023f00u)
            break;
        uint64_t ib_va = *(const volatile uint64_t *)(const volatile void *)(t4 + 1) & ~3ull;
        uint32_t ib_dw = t4[3] & 0xfffffu;
        if (!valid_va(ib_va) || ib_dw < 4u)
            break;
        cur_va = ib_va;
        cur_dw = ib_dw;
    }
    if (cur_dw >= 8u && (first_unready || reflex_on)) {
        const volatile uint32_t *base = (const volatile uint32_t *)(uintptr_t)cur_va;
        const volatile uint32_t *rm = (matched || !qn) ? (base + (cur_dw - 8u)) : base;
        for (;;) {
            if (rm[0] == 0xc0064900u && (rm[1] & 0xf00u) == 0x500u &&
                (rm[2] & 0x00020000u) == 0u && (rm[2] - 0x20000000u) < 0x40000000u) {
                uint64_t va = *(const volatile uint64_t *)(const volatile void *)(rm + 3) & ~3ull;
                uint32_t val = rm[5];
                if (valid_va(va) && val) {
                    p->eop_va = va;
                    p->eop_val = val;
                    p->slot = matched ? matched : first_unready;
                    return;
                }
            }
            if (rm == base) break;
            rm = base;
        }
    }
}
__attribute__((used, visibility("hidden")))
int64_t fg_hook_submit_dcb(uint64_t a0, uint64_t a1, uint64_t a2,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_pace_ctl *sched = fg_sched(fg_ctx(s));
    if (sched) {
        uint32_t qh = __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE);
        uint32_t qt = __atomic_load_n(&sched->held_tail, __ATOMIC_ACQUIRE);
        if ((qt - qh) - 1u < 4u) {
            uint32_t sub_qt = qt - (__atomic_load_n(&sched->held_q[(qt - 1u) & 3u].ready, __ATOMIC_ACQUIRE) == 0u);
            wait_fence(s, &sched->fg_done_head, sub_qt, 500u);
        }
    }
    uint32_t reflex_on = (__atomic_load_n(&fg_ctrl(s)->pp_flags, __ATOMIC_RELAXED) >> 24) & 1u;
    struct dcb_probe p;
    dcb_probe_eop(&p, sched, a0, reflex_on);
    int64_t rc = ((fn_submit_dcb_t)(uintptr_t)s->fn_submit_dcb)(a0, a1, a2, a3, a4, a5);
    if (rc == 0 && p.eop_val != 0u) {
        if (p.slot) {
            p.slot->eop_va = p.eop_va;
            p.slot->eop_val = p.eop_val;
            __atomic_store_n(&p.slot->ready, 1u, __ATOMIC_RELEASE);
        }
        if (reflex_on &&
            (p.eop_va != sched->reflex_eop_va || p.eop_val != sched->reflex_eop_val)) {
            uint64_t pva = sched->reflex_eop_va;
            uint32_t pval = sched->reflex_eop_val;
            sched->reflex_prev_val = pval;
            sched->reflex_eop_va = p.eop_va;
            sched->reflex_eop_val = p.eop_val;
            wait_fence(s, (const volatile uint32_t *)(uintptr_t)pva, pval, 350u);
        }
    }
    return rc;
}
__attribute__((used, visibility("hidden")))
uint32_t *fg_hook_dcb_set_flip(void *dcb, uint32_t vo_handle, int32_t buf_idx,
                               uint32_t flip_mode, int64_t flip_arg) {
    const struct fg_rt_syms *s = fg_syms();
    struct fg_rt_ctx *c = fg_ctx(s);
    struct fg_pace_ctl *sched = fg_sched(c);
    uint64_t fn = s->fn_dcb_set_flip;
    if (!fn && sched)
        fn = sched->fn_dcb_set_flip;
    if (!fn)
        return (uint32_t *)0;
    if (sched)
        __atomic_fetch_add(&sched->sf_calls, 1u, __ATOMIC_RELAXED);
    if (sched && (uint32_t)buf_idx <= 1u && pace_active(s, c)) {
        uint32_t ec = __atomic_load_n(&c->exec_count, __ATOMIC_RELAXED);
        uint32_t prev_ec = sched->last_sf_exec;
        sched->last_sf_exec = ec;
        if (ec != prev_ec && ec > 40u) {
            uint32_t fm = fg_ctrl(s)->fg_mode;
            uint32_t wp = 0u, max_wp = fm ? 500u : 90u;
            for (;;) {
                if (fm) {
                    uint32_t qt = __atomic_load_n(&sched->held_tail, __ATOMIC_RELAXED);
                    if ((qt - __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE)) < 2u) {
                        uint32_t idx = qt & 3u;
                        struct fg_held_slot *slot = &sched->held_q[idx];
                        uint64_t cmd_ptr = valid_va((uint64_t)(uintptr_t)dcb) ? *(const uint64_t *)dcb : 0ull;
                        slot->buf = (uint32_t)buf_idx;
                        slot->mode = flip_mode;
                        slot->arg = (uint64_t)flip_arg;
                        slot->eop_va = 0ull;
                        *(uint64_t *)(void *)&slot->eop_val = 0ull;
                        sched->held_dcb[idx] = cmd_ptr;
                        copydw((void *)((uintptr_t)sched + (FG_SLOT_TD_OFF - FG_SCHED_OFF) + (uint64_t)idx * 64ull),
                               (const void *)((uintptr_t)sched - (FG_SCHED_OFF - FG_VEL_TD_OFF)), 16u);
                        __atomic_store_n(&sched->held_tail, qt + 1u, __ATOMIC_RELEASE);
                        return (uint32_t *)(uintptr_t)cmd_ptr;
                    }
                } else {
                    int32_t cb = -1, p = poll_flip_st(s, (int32_t)vo_handle, 0, &cb);
                    if (p <= 0 || (p == 1 && is_fg_buf(cb)))
                        break;
                }
                if (!s->fn_usleep || wp++ >= max_wp)
                    break;
                ((fn_usleep_t)(uintptr_t)s->fn_usleep)(200u);
                if (fg_ctrl(s)->fg_mode != fm || !pace_active(s, c))
                    break;
            }
        }
    }
    if (sched && __atomic_load_n(&sched->held_head, __ATOMIC_ACQUIRE) !=
                 __atomic_load_n(&sched->held_tail, __ATOMIC_ACQUIRE))
        drain_held_q(s, c);
    return ((fn_dcb_set_flip_t)(uintptr_t)fn)(
        dcb, vo_handle, buf_idx, flip_mode, flip_arg);
}
