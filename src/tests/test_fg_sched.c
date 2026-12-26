/* Host self-check for fg_sched.h & fg_runtime.h ABI invariants:
 *   cc -Wall -Wextra -Werror -Os -fsanitize=address,undefined -fno-omit-frame-pointer \
 *      -Isrc/fg src/tests/test_fg_sched.c -o /tmp/test_fg_sched && /tmp/test_fg_sched */
#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "fg_runtime.h"
#include "fg_sched.h"

/* ABI & scratchpad layout static invariants */
_Static_assert(sizeof(struct fg_rt_ctrl) == 16u, "fg_rt_ctrl must be 16 B");
_Static_assert(sizeof(struct fg_rt_syms) == 8848u, "fg_rt_syms must be 8848 B");
_Static_assert(offsetof(struct fg_rt_syms, shader_code) == 0x00a0u, "shader_code must be at +0x00a0");
_Static_assert(sizeof(((struct fg_rt_syms *)0)->shader_code) == 8192u, "shader_code must be 8192 B");
_Static_assert(offsetof(struct fg_rt_syms, pm4_init) == 0x20a0u, "pm4_init must be at +0x20a0");
_Static_assert(offsetof(struct fg_rt_syms, res_desc) == 0x21c8u, "res_desc must be at +0x21c8");
_Static_assert(offsetof(struct fg_rt_syms, fn_pad_read_state) == 0x2270u, "fn_pad_read_state must be at +0x2270");
_Static_assert(sizeof(struct fg_rt_ctx) == 256u, "fg_rt_ctx must be 256 B");
_Static_assert(sizeof(struct fg_held_slot) == 32u, "fg_held_slot must be 32 B");
_Static_assert(FG_SCHED_OFF + sizeof(struct fg_pace_ctl) <= FG_DESC0_OFF,
               "fg_pace_ctl must not overlap FG_DESC0_OFF");
_Static_assert(FG_DEP_TD_OFF + 32u <= FG_FENCE_OFF && FG_FENCE_OFF + 8u <= FG_SCHED_OFF,
               "FG_FENCE_OFF/FG_LAST_SKIPS_OFF must sit cleanly between FG_DEP_TD_OFF and FG_SCHED_OFF");
_Static_assert(FG_DESC1_OFF + 256u <= FG_SLOT_TD_OFF && FG_SLOT_TD_OFF + 256u <= FG_SHADER_OFF,
               "FG_SLOT_TD_OFF (4x64 B) must sit cleanly between FG_DESC1_OFF and FG_SHADER_OFF");
_Static_assert(FG_SHADER_OFF + sizeof(((struct fg_rt_syms *)0)->shader_code) <= FG_CB0_OFF,
               "shader_code must fit before FG_CB0_OFF");
_Static_assert(FG_RT_SYMS_RVA - FG_RT_CTRL_RVA == sizeof(struct fg_rt_ctrl),
               "fg_rt_ctrl must immediately precede fg_rt_syms");
_Static_assert(offsetof(struct fg_pace_ctl, pad_ry) == offsetof(struct fg_pace_ctl, pad_rx) + 4u,
               "pad_rx/pad_ry must be adjacent");
_Static_assert(offsetof(struct fg_pace_ctl, game_ry) == offsetof(struct fg_pace_ctl, game_rx) + 4u,
               "game_rx/game_ry must be adjacent");
_Static_assert(offsetof(struct fg_pace_ctl, atw_calib_y) == offsetof(struct fg_pace_ctl, atw_calib_n) + 4u,
               "atw_calib_n/atw_calib_y must be adjacent");
_Static_assert(offsetof(struct fg_pace_ctl, atw_sens_y_q8) == offsetof(struct fg_pace_ctl, atw_sens_x_q8) + 4u,
               "atw_sens_x_q8/atw_sens_y_q8 must be adjacent");
_Static_assert(offsetof(struct fg_pace_ctl, skip_gap)  == offsetof(struct fg_pace_ctl, skip_fence) + 4u &&
               offsetof(struct fg_pace_ctl, skip_late) == offsetof(struct fg_pace_ctl, skip_fence) + 8u &&
               offsetof(struct fg_pace_ctl, skip_pend) == offsetof(struct fg_pace_ctl, skip_fence) + 12u &&
               offsetof(struct fg_pace_ctl, skip_rc)   == offsetof(struct fg_pace_ctl, skip_fence) + 16u,
               "skip_fence..skip_rc must be contiguous");

/* Verify pp_flags -> shader dt[51] (d[19]) bit layout has zero field overlap. */
static uint32_t pack_shader_pp_word(uint32_t bidi_mode, uint32_t pp_flags) {
    return (bidi_mode & 3u)
         | ((bidi_mode & 4u) << 16)
         | ((pp_flags & 0xffu) << 8)
         | (((pp_flags >> 8) & 0x3u) << 16)
         | (((pp_flags >> 16) & 0xffu) << 24);
}

int main(void) {
    /* Re-registration changes layout, scene content never does. */
    uint8_t attr[80] = {0};
    assert(fg_swap_flags(NULL) == FG_BUFFER_UNSUPPORTED);
    assert(fg_swap_flags(attr) == FG_BUFFER_UNSUPPORTED);
    attr[0x23] = 0x22;
    attr[0x27] = 0x80;
    assert(fg_swap_flags(attr) == FG_BUFFER_SDR);
    attr[0x27] = 0x81;
    assert(fg_swap_flags(attr) == 0u);
    attr[0x27] = 0xc0;
    assert(fg_swap_flags(attr) == FG_BUFFER_UNSUPPORTED);
    attr[0x27] = 0x80;
    assert(fg_swap_flags(attr) == FG_BUFFER_SDR);
    struct fg_pace_ctl ctl;
    uint64_t t = 1000000ull;
    unsigned i;

    assert(fg_sched_median3(1u, 2u, 3u) == 2u && fg_sched_median3(3u, 1u, 2u) == 2u &&
           fg_sched_median3(2u, 3u, 1u) == 2u && fg_sched_median3(5u, 5u, 1u) == 5u);

    /* TSC wait conversion at 3.5 GHz (tsc_khz = 3500000): 70M ticks == 20000 us. */
    assert(fg_sched_wait_us(100000000ull + 70000000ull, 100000000ull, 3500000u) == 20000u);
    assert(fg_sched_wait_us(100ull, 200ull, 3500000u) == FG_SCHED_WAIT_UNKNOWN);
    assert(fg_sched_wait_us(100ull, 100ull, 0u) == FG_SCHED_WAIT_UNKNOWN);
    /* >= 1 second boundary returns FG_SCHED_WAIT_UNKNOWN. */
    assert(fg_sched_wait_us(3500000000ull, 0ull, 3500000u) == FG_SCHED_WAIT_UNKNOWN);
    assert(fg_sched_wait_us(3499999999ull, 0ull, 3500000u) == 999999u);

    /* Steady 40 FPS (25.0 ms): after 3 intervals (4 real flips), paced_frame_us == 25000. */
    fg_sched_reset(&ctl);
    for (i = 0; i < 6; i++) {
        t += 25000ull;
        fg_sched_on_real_flip(&ctl, t, 100u);
    }
    assert(ctl.real_flips == 6u && ctl.paced_frame_us == 25000u);
    assert(fg_sched_select_frame_us(25000u, ctl.paced_frame_us, 25000u, 0) == 25000u);

    /* P1-8 monotonicity / rollback guard: equal or backwards timestamp must NOT
     * increment real_flips, alter last_real_us, or disturb paced_frame_us. */
    {
        uint32_t flips_before = ctl.real_flips;
        uint64_t ts_before = ctl.last_real_us;
        uint32_t paced_before = ctl.paced_frame_us;
        assert(fg_sched_on_real_flip(&ctl, ts_before, 100u) == paced_before);
        assert(ctl.real_flips == flips_before && ctl.last_real_us == ts_before);
        assert(fg_sched_on_real_flip(&ctl, ts_before - 5000ull, 100u) == paced_before);
        assert(ctl.real_flips == flips_before && ctl.last_real_us == ts_before);
    }

    /* Single 80 ms hitch must NOT move the 3-frame median off 25.0 ms. */
    t += 80000ull;
    fg_sched_on_real_flip(&ctl, t, 100u);
    assert(ctl.paced_frame_us == 25000u);
    t += 25000ull;
    fg_sched_on_real_flip(&ctl, t, 100u);
    assert(ctl.paced_frame_us == 25000u);

    /* Sustained dip from 40 FPS to 34 FPS (29.4 ms): shifts smoothly in 2-3 frames
     * so buf[2] midpoint tracks 14.7 ms on 120 Hz VRR. */
    for (i = 0; i < 4; i++) {
        t += 29400ull;
        fg_sched_on_real_flip(&ctl, t, 50u);
    }
    assert(ctl.paced_frame_us == 29400u);
    assert(fg_sched_select_frame_us(25000u, ctl.paced_frame_us, 25000u, 0) == 29400u);
    /* 60 Hz TV mode must stay locked to base_frame_us (33367 us). */
    assert(fg_sched_select_frame_us(33367u, ctl.paced_frame_us, 29400u, 1) == 33367u);

    /* P1-6 120 Hz VRR selection: trust paced_frame_us directly even when faster
     * than base_frame_us (e.g. 50/60 FPS real on 120 Hz VRR), clamp to [MIN, MAX],
     * and fall back to avg_dt_us when paced_frame_us == 0. */
    assert(fg_sched_select_frame_us(33367u, 16667u, 33367u, 0) == 16667u);
    assert(fg_sched_select_frame_us(25000u, 20000u, 25000u, 0) == 20000u);
    assert(fg_sched_select_frame_us(25000u, 8000u, 25000u, 0) == FG_SCHED_MIN_FRAME_US);
    assert(fg_sched_select_frame_us(25000u, 60000u, 25000u, 0) == FG_SCHED_MAX_FRAME_US);
    assert(fg_sched_select_frame_us(25000u, 0u, 20000u, 0) == 20000u);
    assert(fg_sched_select_frame_us(25000u, 0u, 70000u, 0) == FG_SCHED_MAX_FRAME_US);
    assert(fg_sched_select_frame_us(25000u, 0u, 0u, 0) == 25000u);

    /* Wait-compensated render time: display alternates 33.0 / 21.0 ms due to a 6.0 ms
     * VBlank wait on every odd frame, while true render time is a steady 27.0 ms. */
    fg_sched_reset(&ctl);
    t = 5000000ull;
    fg_sched_on_real_flip(&ctl, t, 100u);
    for (i = 0; i < 10; i++) {
        uint32_t dt = (i & 1u) ? 21000u : 33000u;
        uint32_t w  = (i & 1u) ? 100u : 6100u;
        t += dt;
        fg_sched_on_real_flip(&ctl, t, w);
    }
    assert(ctl.paced_frame_us == 27000u);

    /* fg_sched_reset_pacing clears pacing history without touching real_flips. */
    {
        uint32_t flips_before = ctl.real_flips;
        fg_sched_reset_pacing(&ctl);
        assert(ctl.seen == 0u && ctl.paced_frame_us == 0u &&
               ctl.prev_wait_us == FG_SCHED_WAIT_UNKNOWN && ctl.real_flips == flips_before);
        fg_sched_reset_pacing((struct fg_pace_ctl *)0);
    }

    /* Stall (>= 250 ms) resets history cleanly and falls back to avg_dt_us until 3 new flips. */
    t += 400000ull;
    assert(fg_sched_on_real_flip(&ctl, t, 100u) == 0u);
    assert(ctl.paced_frame_us == 0u);
    assert(fg_sched_select_frame_us(25000u, ctl.paced_frame_us, 28000u, 0) == 28000u);
    for (i = 0; i < 3; i++) {
        t += 26000ull;
        fg_sched_on_real_flip(&ctl, t, 100u);
    }
    assert(ctl.paced_frame_us == 26000u);

    /* Clamping bounds: never below 12.5 ms or above 45.0 ms. */
    for (i = 0; i < 4; i++) {
        t += 8000ull;
        fg_sched_on_real_flip(&ctl, t, 100u);
    }
    assert(ctl.paced_frame_us == FG_SCHED_MIN_FRAME_US);
    for (i = 0; i < 4; i++) {
        t += 60000ull;
        fg_sched_on_real_flip(&ctl, t, 100u);
    }
    assert(ctl.paced_frame_us == FG_SCHED_MAX_FRAME_US);

    /* ATW auto-calibration & delta right-stick nudge (pure integer Q8, XOM-safe): */
    fg_sched_reset(&ctl);
    {
        uint32_t dx_bits = 0u, dy_bits = 0u;
        /* Q8 <-> IEEE-754 float32 round-trip + INT32_MIN / NaN / Inf edge cases (P2-3) */
        assert(fg_q8_to_f32_bits(0) == 0u);
        assert(fg_q8_to_f32_bits(256) == 0x3f800000u);       /* +1.0f */
        assert(fg_q8_to_f32_bits(-2560) == 0xc1200000u);     /* -10.0f */
        assert(fg_q8_to_f32_bits(INT32_MIN) == 0xcb000000u); /* -8388608.0f (no signed UB) */
        assert(fg_q8_to_f32_bits(1) == 0x3b800000u);         /* 1/256.0f */
        assert(fg_q8_to_f32_bits(-1) == 0xbb800000u);        /* -1/256.0f */
        assert(fg_f32_bits_to_q8(0xc1a00000u) == -20 * 256); /* -20.0f */
        assert(fg_f32_bits_to_q8(0x3b800000u) == 1);         /* +1/256.0f (exp=-8) */
        assert(fg_f32_bits_to_q8(0x3b000000u) == 0);         /* +1/512.0f (exp=-9 -> 0) */
        assert(fg_f32_bits_to_q8(0x45800000u) == 4096 * 256);/* +4096.0f (exp=12) */
        assert(fg_f32_bits_to_q8(0x46000000u) == 0);         /* +8192.0f (exp=13 -> 0) */
        assert(fg_f32_bits_to_q8(0xc61c4000u) == 0);         /* -10000 sentinel -> 0 */
        assert(fg_f32_bits_to_q8(0x00000000u) == 0);         /* +0.0f -> 0 */
        assert(fg_f32_bits_to_q8(0x00000001u) == 0);         /* subnormal -> 0 */
        assert(fg_f32_bits_to_q8(0x7f800000u) == 0);         /* +Inf -> 0 */
        assert(fg_f32_bits_to_q8(0x7fc00000u) == 0);         /* NaN -> 0 */

        /* Before 8 calibration samples, ATW nudge must be 0. */
        fg_atw_compute_nudge_bits(&ctl, 100, 0, &dx_bits, &dy_bits);
        assert(dx_bits == 0u && dy_bits == 0u);
        /* Feed 12 steady right-stick pans: rx=+64 (0.5 stick) -> mv_dx=-20 px => sens_x ~ -40 px. */
        for (i = 0; i < 12; i++)
            fg_atw_update_calib(&ctl, 64, 0, -20 * 256, 0);
        assert(ctl.atw_calib_n >= 8u && ctl.atw_sens_x_q8 == -40 * 256);
        ctl.game_rx = 0;
        ctl.game_ry = 0;
        /* Live right-stick jumps to +64 (delta +0.5): nudge = 64 * (-40*256) / 256 = -10.0 px. */
        fg_atw_compute_nudge_bits(&ctl, 64, 0, &dx_bits, &dy_bits);
        assert(dx_bits == 0xc1200000u && dy_bits == 0u);
        /* Within deadzone (|drx| <= 6): nudge stays 0. */
        fg_atw_compute_nudge_bits(&ctl, 4, -3, &dx_bits, &dy_bits);
        assert(dx_bits == 0u && dy_bits == 0u);
        /* Vertical-only calibration must work independently of X axis. */
        fg_sched_reset(&ctl);
        for (i = 0; i < 12; i++)
            fg_atw_update_calib(&ctl, 0, 64, 0, -16 * 256);
        assert(ctl.atw_calib_n == 0u && ctl.atw_calib_y >= 8u && ctl.atw_sens_y_q8 == -32 * 256);
        ctl.game_rx = 0;
        ctl.game_ry = 0;
        fg_atw_compute_nudge_bits(&ctl, 64, 64, &dx_bits, &dy_bits);
        assert(dx_bits == 0u && dy_bits == 0xc1000000u); /* -8.0 px */
        /* INT32_MIN mv_q8 must not cause signed overflow in fg_atw_update_calib. */
        fg_atw_update_calib(&ctl, 64, 64, INT32_MIN, INT32_MIN);
    }

    /* pp_flags <-> shader dt[51] bit-layout non-overlap verification:
     *   dt[51][1:0]   = bidi_mode[1:0]
     *   dt[51][15:8]  = pp_flags[7:0]   (RCAS sharp)
     *   dt[51][17:16] = pp_flags[9:8]   (depth_fx)
     *   dt[51][18]    = bidi_mode[2]    (real-frame RCAS passthrough = 4)
     *   dt[51][31:24] = pp_flags[23:16] (dof_focus)
     *   pp_flags[24]  = reflex (CPU-only, must NOT bleed into dt[51]) */
    {
        uint32_t pp = 0x01a5035au; /* reflex=1, dof=0xa5, depth_fx=3, sharp=0x5a */
        for (uint32_t phase = 0; phase <= 12; ++phase) {
            uint32_t legacy = pack_shader_pp_word(phase, pp);
            for (uint32_t flags = 0; flags < 4; ++flags) {
                for (uint32_t sdr = 0; sdr < 2; ++sdr) {
                    uint32_t actual = fg_shader_flags(phase, pp | (flags << 25), sdr);
                    uint32_t expected = legacy;
                    if ((phase == 1 || phase == 9) && (flags & 1))
                        expected |= ((flags | (sdr ? 0u : 4u)) << 19);
                    assert(actual == expected);
                }
            }
        }
        uint32_t w0 = pack_shader_pp_word(0u, pp);
        uint32_t w3 = pack_shader_pp_word(3u, pp);
        uint32_t w4 = pack_shader_pp_word(4u, pp);
        assert((w0 & 0x3u) == 0u && ((w0 >> 8) & 0xffu) == 0x5au &&
               ((w0 >> 16) & 0x3u) == 3u && ((w0 >> 18) & 1u) == 0u &&
               ((w0 >> 24) & 0xffu) == 0xa5u && (w0 & 0x00fc0000u) == 0u);
        assert((w3 & 0x3u) == 3u && ((w3 >> 18) & 1u) == 0u &&
               ((w3 >> 16) & 0x3u) == 3u);
        assert((w4 & 0x3u) == 0u && ((w4 >> 18) & 1u) == 1u &&
               ((w4 >> 16) & 0x3u) == 3u && ((w4 >> 24) & 0xffu) == 0xa5u);
    }

    /* Verify host-populated pm4_init[74] & res_desc[3][14] tables (P2-1 + 4K/1440p/1080p). */
    {
        static const uint32_t pm4[74] = FG_PM4_INIT_TABLE;
        static const uint32_t rd[3][14] = FG_RES_DESC_TABLE;
        static const uint32_t widths[3] = { 3840u, 2560u, 1920u };
        static const uint32_t mm_x[3] = { 940u, 627u, 470u }; /* minimap ends at 900, its icons at 932 (4K) */
        assert(pm4[0] == 0xc0027602u && pm4[1] == 0x20cu);
        assert(pm4[25] == 0xc0027602u && pm4[26] == 0x240u);
        assert(pm4[29] == 0xc0065800u && pm4[31] == 0x4u && pm4[36] == 0x53a0u);
        assert(pm4[37] == 0xc0151000u); /* NOP over 38..59 */
        assert(pm4[60] == 0xc0031502u && pm4[63] == 1u && pm4[64] == 5u);
        assert(pm4[65] == 0xc0064900u && pm4[66] == 0x0620e528u && pm4[67] == 0x23010000u);
        for (i = 0; i < 3; i++) {
            uint32_t w = widths[i], h = (w * 9u) >> 4;
            assert(rd[i][0] == 1u && rd[i][1] == w - 1u && rd[i][2] == h - 1u && rd[i][3] == 0u);
            assert(rd[i][4] == mm_x[i] && rd[i][5] == (h * 3u) >> 2);
            assert(rd[i][8] == fg_q8_to_f32_bits((int32_t)(w << 7)));
            assert(rd[i][9] == fg_q8_to_f32_bits((int32_t)(h << 7)));
            assert(rd[i][10] == w && rd[i][11] == h);
            assert(rd[i][12] == (w >> 1) - 24u && rd[i][13] == (h >> 1) - 24u);
        }
    }

    /* Smooth 2x/3x GPU-adaptive pacing (fg_sched_smooth_update):
     *   - zero upward ratchet when GPU keeps up (eop_waited == 0)
     *   - tracks genuine GPU overload smoothly, ignores pause spikes (>= 42 ms)
     *   - decays all the way back to exact base_us once GPU finishes early again */
    {
        uint32_t sm = 0u;
        for (i = 0; i < 10; i++)
            sm = fg_sched_smooth_update(sm, 25000u, 0, 29000u);
        assert(sm == 25000u);
        /* Genuine 29.0 ms GPU load climbs smoothly without exceeding 29000. */
        for (i = 0; i < 16; i++)
            sm = fg_sched_smooth_update(sm, 25000u, 1, 29000u);
        assert(sm >= 28900u && sm <= 29000u);
        /* Huge pause/hitch spike (>= 42 ms) or 0 dt must not disturb sm. */
        assert(fg_sched_smooth_update(sm, 25000u, 1, 120000u) == sm);
        assert(fg_sched_smooth_update(sm, 25000u, 1, 0u) == sm);
        /* Traffic clears (eop_waited == 0): must decay all the way to exact 25000 us. */
        for (i = 0; i < 40; i++)
            sm = fg_sched_smooth_update(sm, 25000u, 0, 29000u);
        assert(sm == 25000u);
        /* Live switch 40 -> 30 FPS snaps immediately to 33367; 30 -> 40 decays back to 25000. */
        sm = fg_sched_smooth_update(sm, 33367u, 0, 0u);
        assert(sm == 33367u);
        for (i = 0; i < 40; i++)
            sm = fg_sched_smooth_update(sm, 25000u, 0, 0u);
        assert(sm == 25000u);
        /* Ceiling clamp at 40000 us even for 41500 us GPU load. */
        for (i = 0; i < 40; i++)
            sm = fg_sched_smooth_update(sm, 25000u, 1, 41500u);
        assert(sm <= 40000u && sm >= 39990u);
    }

    /* Smooth fg_done_head DCB gate formula (sub_qt = qt - (held_q[(qt-1)&3].ready == 0)):
     *   - Frame 0 DCB #2 (qh=0, qt=1, slot0.ready=0): sub_qt==0 (never self-blocks)
     *   - Frame 1 DCB #1 (qh=0, qt=1, slot0.ready=1): sub_qt==1 (waits for FG(0) done)
     *   - Frame 1 DCB #2 (qh=0, qt=2, slot1.ready=0): sub_qt==1 (proceeds once FG(0) done)
     *   - Frame 2 DCB #1 (qh=0, qt=2, slot1.ready=1): sub_qt==2 (protects vel/depth(1) until FG(1) done!) */
    {
        fg_sched_reset(&ctl);
        ctl.held_head = 0u; ctl.held_tail = 1u; ctl.held_q[0].ready = 0u;
        assert(ctl.held_tail - (ctl.held_q[(ctl.held_tail - 1u) & 3u].ready == 0u) == 0u);
        ctl.held_q[0].ready = 1u;
        assert(ctl.held_tail - (ctl.held_q[(ctl.held_tail - 1u) & 3u].ready == 0u) == 1u);
        ctl.held_tail = 2u; ctl.held_q[1].ready = 0u;
        assert(ctl.held_tail - (ctl.held_q[(ctl.held_tail - 1u) & 3u].ready == 0u) == 1u);
        ctl.held_q[1].ready = 1u;
        assert(ctl.held_tail - (ctl.held_q[(ctl.held_tail - 1u) & 3u].ready == 0u) == 2u);
    }

    puts("all FG pacing scheduler checks passed");
    return 0;
}
