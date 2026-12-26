/* Native PS5 Oberon (gfx1013) Compute Shader: Forward MCFG (N+0.5) + Disocclusion & HUD Guard.
 * Warps ONLY the latest real frame (curr) forward by +0.5*MV so there is zero double-image
 * ghosting and strictly monotonic forward motion (N -> N+0.5 -> N+1).
 * Resolution-independent (supports 3840x2160, 2560x1440, 1920x1080 swapchains).
 *
 * Dispatch: Wave64, 8x8 threads/group, (out_w/8)x(out_h/8) groups.
 *   s[0:1] = desc_table_va:
 *     +0x00: T# curr (out_w x out_h R10G10B10A2_UNORM)
 *     +0x20: T# prev (out_w x out_h R10G10B10A2_UNORM)
 *     +0x40: T# out  (out_w x out_h R10G10B10A2_UNORM, buf[2])
 *     +0x60: T# vel  (vel_w x vel_h RG16F)
 *     +0x80: u32 vel_w, vel_h, vel_ok, max_x (out_w - 1)
 *     +0x90: u32 max_y (out_h - 1), hud_top_y, hud_mm_x, hud_mm_y
 *     +0xa0: f32 inv_out_w, inv_out_h, half_out_w, half_out_h
 *     +0xb0: u32 hud_br_x, hud_br_y, ret_x0, ret_y0
 *     +0xd8: u32 depth history offsets from desc_table_va: this frame (write), previous (read),
 *            half floats. The splat buffer of fg_carry_main follows 16 MB after the first half.
 *     +0xcc: shader flags, see fg_shader_flags()
 *   s2     = workgroup_id_x
 *   s3     = workgroup_id_y
 *   v0     = local_id_x (0..7)
 *   v1     = local_id_y (0..7)
 */
.text
.globl fg_blend_main
.p2align 8
fg_blend_main:
    s_load_dwordx8 s[4:11],  s[0:1], 0x00 glc dlc
    s_load_dwordx8 s[12:19], s[0:1], 0x20 glc dlc
    s_load_dwordx8 s[20:27], s[0:1], 0x40 glc dlc
    s_load_dwordx8 s[28:35], s[0:1], 0x60 glc dlc
    s_load_dwordx4 s[36:39], s[0:1], 0x80 glc dlc
    s_load_dwordx4 s[52:55], s[0:1], 0x90 glc dlc
    s_load_dwordx4 s[56:59], s[0:1], 0xa0 glc dlc
    s_load_dwordx4 s[60:63], s[0:1], 0xb0 glc dlc
    s_load_dword   s42,      s[0:1], 0xc4 glc dlc
    s_load_dwordx2 s[72:73], s[0:1], 0xd8 glc dlc /* depth history: write / read offset, 0 = none */
    s_waitcnt lgkmcnt(0)

    /* Output pixel coordinates: v2 = px (0..max_x), v3 = py (0..max_y) */
    s_lshl_b32 s2, s2, 3
    s_lshl_b32 s3, s3, 3
    v_add_nc_u32 v2, s2, v0
    v_add_nc_u32 v3, s3, v1
    v_mov_b32 v0, v2                    /* v0 = source x for RCAS/DoF (updated if warped) */
    v_mov_b32 v1, v3                    /* v1 = source y for RCAS/DoF (updated if warped) */
    v_cvt_f32_u32 v4, v2
    v_cvt_f32_u32 v5, v3

    /* Load ATW background-only right-stick nudge (atw_dx, atw_dy) into freed s2, s3 */
    s_load_dword s2, s[0:1], 0xc0 glc dlc
    s_load_dword s3, s[0:1], 0xc8 glc dlc

    /* Sample unwarped curr(p) and prev(p) for static HUD/UI & Guard D */
    image_load v[16:19], v[2:3], s[4:11]  dmask:0xf dim:SQ_RSRC_IMG_2D glc dlc
    s_load_dword s41, s[0:1], 0xcc glc dlc
    s_waitcnt lgkmcnt(0)
    s_bitcmp1_b32 s41, 18               /* bit 18 = RCAS/DoF-only pass on real frame (Smooth 2x) */
    s_cbranch_scc1 .Lpp_real_only
    image_load v[20:23], v[2:3], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)

    /* If Velocity T# not yet captured, output clean curr(p) */
    s_cmp_eq_u32 s38, 0
    s_cbranch_scc1 .Lstore
    s_branch .Lfg_start
.Lpp_real_only:
    s_waitcnt vmcnt(0)
    s_branch .Lstore
.Lfg_start:
    s_mov_b32 s70, 0x3cb43958           /* 0.022: foreground cutoff & HUD strip threshold */

    /* Static pixel / HUD check: diff_p = |curr.r-prev.r| + |curr.g-prev.g| + |curr.b-prev.b| */
    s_mov_b32 s44, 0x7fffffff
    v_sub_f32 v24, v20, v16
    v_sub_f32 v25, v21, v17
    v_sub_f32 v26, v22, v18
    v_add_f32_e64 v27, |v24|, |v25|
    v_add_f32_e64 v27, v27, |v26|
    v_mov_b32 v30, v27                  /* save diff_p = |curr(p) - prev(p)| for Guard D */

    /* Enhanced MOTION: compare screen-space RGB strokes across frames.
     * Sample two pixels away along each axis inside the same 8x8 tile.
     * XOR keeps both taps in bounds for every supported resolution.
     * A stable edge marks only this pixel static, never its whole box.
     * The minimap box stays: a turning map has no stable edges to find. */
    s_bitcmp1_b32 s41, 20
    s_cbranch_scc0 .Lstroke_done
    s_lshr_b32 s40, s52, 2
    v_cmp_gt_u32 vcc, s40, v3
    s_sub_u32 s43, s55, s40
    s_lshr_b32 s43, s43, 2
    s_sub_u32 s43, s55, s43           /* start near 62.5% for expanded map */
    v_cmp_lt_u32_e64 s[46:47], s43, v3
    s_or_b64 vcc, vcc, s[46:47]
    s_cbranch_vccz .Lstroke_done
    v_xor_b32 v6, 2, v2
    v_mov_b32 v7, v3
    s_mov_b32 s40, 2
.Lstroke_axis:
    image_load v[8:10], v[6:7], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    image_load v[11:13], v[6:7], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)
    v_sub_f32 v8, v16, v8
    v_sub_f32 v9, v17, v9
    v_sub_f32 v10, v18, v10
    v_sub_f32 v11, v20, v11
    v_sub_f32 v12, v21, v12
    v_sub_f32 v13, v22, v13
    v_max3_f32 v14, |v8|, |v9|, |v10|
    v_max3_f32 v15, |v11|, |v12|, |v13|
    v_min_f32 v14, v14, v15
    v_sub_f32 v8, v8, v11
    v_sub_f32 v9, v9, v12
    v_sub_f32 v10, v10, v13
    v_max3_f32 v8, |v8|, |v9|, |v10|
    v_cmp_lt_f32 vcc, 0x3d3851ec, v14   /* contrast > 0.045 */
    v_mul_f32 v14, 0x3eb33333, v14
    v_cmp_gt_f32_e64 s[46:47], v14, v8 /* edge change < 35% */
    s_and_b64 vcc, vcc, s[46:47]
    v_cndmask_b32 v30, v30, 0, vcc
    v_mov_b32 v6, v2
    v_xor_b32 v7, 2, v3
    s_sub_u32 s40, s40, 1
    s_cmp_lg_u32 s40, 0
    s_cbranch_scc1 .Lstroke_axis
    v_mov_b32 v27, v30
.Lstroke_done:
    /* Map output (px, py) -> Velocity (vx, vy) = (px * vel_w / out_w, py * vel_h / out_h) */
    v_cvt_f32_u32 v6, s36
    v_cvt_f32_u32 v7, s37
    v_mul_f32 v24, s56, v6              /* vel_w / out_w (reused for q) */
    v_mul_f32 v25, s57, v7              /* vel_h / out_h (reused for q) */
    v_mul_f32 v10, v4, v24
    v_mul_f32 v11, v5, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11

    /* FSR 3-style Depth-aware 5-tap Foreground MV Dilation (+/-1 texel, reversed-Z):
     * Saves exact center depth(p) in v15 for Depth Disocclusion Guard and picks the nearest
     * foreground texel in a +/-1 cross without creating a wide 4 px halo around hair. */
    v_mov_b32 v15, 0                    /* default depth(p) = 0.0 when depth_ok == 0 */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lno_depth
    s_load_dwordx8 s[20:27], s[0:1], 0xe0 glc dlc
    s_sub_u32 s40, s36, 1               /* vel_w - 1 */
    s_sub_u32 s43, s37, 1               /* vel_h - 1 */
    v_sub_nc_u32 v12, v10, 1
    v_cmp_gt_u32 vcc, v10, 0
    v_cndmask_b32 v12, 0, v12, vcc      /* x_l = max(vx - 1, 0) */
    v_mov_b32 v13, v11                  /* (x_l, vy) */
    v_add_nc_u32 v14, v10, 1
    v_min_u32 v14, s40, v14             /* x_r = min(vx + 1, vel_w - 1) */
    v_mov_b32 v15, v11                  /* (x_r, vy) */
    v_mov_b32 v26, v10
    v_sub_nc_u32 v27, v11, 1
    v_cmp_gt_u32 vcc, v11, 0
    v_cndmask_b32 v27, 0, v27, vcc      /* (vx, y_u) */
    v_mov_b32 v28, v10
    v_add_nc_u32 v29, v11, 1
    v_min_u32 v29, s43, v29             /* (vx, y_d) */
    s_waitcnt lgkmcnt(0)
    /* Fetch center + 4 cross neighbors in parallel from R32_FLOAT reversed-Z depth */
    image_load v20, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_c */
    image_load v21, v[12:13], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_l */
    image_load v22, v[14:15], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_r */
    image_load v23, v[26:27], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_u */
    image_load v31, v[28:29], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_d */
    s_waitcnt vmcnt(0)
    v_mov_b32 v15, v20                  /* preserve exact center depth(p) in v15 */
    /* Keep this frame's depth for the next one. Output pixels outnumber texels, so every
     * texel gets written; pixels that share one write the same value. */
    s_cmp_eq_u32 s72, 0
    s_cbranch_scc1 .Lhist_saved
    v_mad_u32_u24 v8, v11, s36, v10
    v_lshl_add_u32 v8, v8, 1, s72
    v_cvt_f16_f32 v9, v15
    global_store_short v8, v9, s[0:1]
.Lhist_saved:
    /* Pick coordinate (v10, v11) with maximum depth (nearest foreground surface) */
    v_cmp_gt_f32 vcc, v21, v20
    v_cndmask_b32 v20, v20, v21, vcc
    v_cndmask_b32 v10, v10, v12, vcc
    v_cmp_gt_f32 vcc, v22, v20
    v_cndmask_b32 v20, v20, v22, vcc
    v_cndmask_b32 v10, v10, v14, vcc
    v_cmp_gt_f32 vcc, v23, v20
    v_cndmask_b32 v20, v20, v23, vcc
    v_cndmask_b32 v10, v10, v26, vcc
    v_cndmask_b32 v11, v11, v27, vcc
    v_cmp_gt_f32 vcc, v31, v20
    v_cndmask_b32 v20, v20, v31, vcc
    v_cndmask_b32 v10, v10, v28, vcc
    v_cndmask_b32 v11, v11, v29, vcc
    /* MOTION 2x: Prism5 five-tap cross, using the existing center + axial winner.
     * Adapted from opti_fg_motion.comp (Swordpdf and Prism5 contributors). */
    s_bitcmp1_b32 s41, 19
    s_cbranch_scc1 .Lcross_done
    /* Full 3x3 diagonal taps (ul, ur, dl, dr) to catch diagonal character/hair/pillar silhouettes */
    v_mov_b32 v13, v27                  /* v[12:13] = (x_l, y_u) */
    v_mov_b32 v26, v14                  /* v[26:27] = (x_r, y_u) */
    v_mov_b32 v28, v12                  /* v[28:29] = (x_l, y_d) */
    v_mov_b32 v8,  v14                  /* v[8:9]   = (x_r, y_d) */
    v_mov_b32 v9,  v29
    image_load v21, v[12:13], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_ul */
    image_load v22, v[26:27], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_ur */
    image_load v23, v[28:29], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_dl */
    image_load v31, v[8:9],   s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* d_dr */
    s_waitcnt vmcnt(0)
    v_cmp_gt_f32 vcc, v21, v20
    v_cndmask_b32 v20, v20, v21, vcc
    v_cndmask_b32 v10, v10, v12, vcc
    v_cndmask_b32 v11, v11, v13, vcc
    v_cmp_gt_f32 vcc, v22, v20
    v_cndmask_b32 v20, v20, v22, vcc
    v_cndmask_b32 v10, v10, v26, vcc
    v_cndmask_b32 v11, v11, v27, vcc
    v_cmp_gt_f32 vcc, v23, v20
    v_cndmask_b32 v20, v20, v23, vcc
    v_cndmask_b32 v10, v10, v28, vcc
    v_cndmask_b32 v11, v11, v29, vcc
    v_cmp_gt_f32 vcc, v31, v20
    v_max_f32 v20, v20, v31             /* v20 = exact 3x3 max depth */
    v_cndmask_b32 v10, v10, v8,  vcc
    v_cndmask_b32 v11, v11, v9,  vcc
.Lcross_done:
    v_mov_b32 v27, v30                  /* restore diff_p in v27 */
.Lno_depth:

    image_load v[8:9], v[10:11], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)

    /* Record raw (mvx, mvy) at (1600, 1000) to desc_va+0xd0: run_atw() reads it back */
    v_cmp_eq_u32_e64 s[46:47], 1600, v2
    v_cmp_eq_u32_e64 s[48:49], 1000, v3
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_and_saveexec_b64 s[48:49], s[46:47]
    s_cbranch_execz .Lskip_dbg1
    v_mov_b32 v12, 0
    global_store_dwordx2 v12, v[8:9], s[0:1] offset:0xd0
    s_waitcnt_vscnt null, 0             /* retire store before restoring EXEC (gfx1013 VMEM->SALU hazard) */
.Lskip_dbg1:
    s_mov_b64 exec, s[48:49]

    /* Convert internal-res pixel MV (RG16F) to half-frame output pixel offset:
     * dx = mvx * (half_out_w / vel_w), dy = mvy * (half_out_h / vel_h) */
    v_rcp_f32 v6, v6
    v_rcp_f32 v7, v7
    v_mul_f32 v6, s58, v6
    v_mul_f32 v7, s59, v7
    v_mul_f32 v8, v8, v6
    v_mul_f32 v9, v9, v7

    /* Reject RAGE -10000 sentinels & single-component NaN (> 1200 px); full-stick 4K pans exceed 400 px half-frame */
    s_waitcnt lgkmcnt(0)
    v_and_b32 v10, s44, v8
    v_and_b32 v11, s44, v9
    s_mov_b32 s40, 0x44960000           /* 1200.0 px max valid pan displacement */
    v_mov_b32 v14, 0
    v_cmp_nge_f32 vcc, s40, v10         /* true if |dx| > 1200.0 or NaN */
    v_cmp_nge_f32_e64 s[46:47], s40, v11 /* true if |dy| > 1200.0 or NaN */
    s_or_b64 vcc, vcc, s[46:47]         /* reject if either axis > 1200.0 or NaN */
    v_cndmask_b32 v8, v8, v14, vcc
    v_cndmask_b32 v9, v9, v14, vcc

    /* ATW @ 120 Hz: add delta right-stick nudge (s2, s3) ONLY on background pixels
     * (depth_ok != 0 && reversed-Z depth(p) < 0.022 -> locks character/hair/foreground at all camera distances). */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lno_atw
    v_cmp_gt_f32_e64 s[46:47], s70, v15 /* true if depth(p) < 0.022 (background) */
    s_andn2_b64 s[46:47], s[46:47], vcc /* skip sentinel lanes */
    v_add_f32 v10, s2, v8
    v_add_f32 v11, s3, v9
    v_cndmask_b32_e64 v8, v8, v10, s[46:47]
    v_cndmask_b32_e64 v9, v9, v11, s[46:47]
.Lno_atw:

    /* Lock static HUD/UI pixels (0.006 globally so slow camera pans & dark asphalt stay 100%
     * smooth (#96), and 0.022 in the top 12.5% prompt strip + bright bottom 12.5% subtitle text)
     * plus minimap corner & center reticle. Repurpose dead hud_top_y (s53) for bot_y = max_y - top_y. */
    s_mov_b32 s45, 0x3bc49ba6           /* 0.006 global static threshold */
    v_cmp_gt_f32 vcc, s45, v27
    s_lshr_b32 s43, s52, 3              /* top_y = max_y >> 3 (top 12.5% prompt/wanted strip) */
    s_sub_u32  s53, s52, s43            /* bot_y = max_y - top_y (bottom 12.5% subtitle strip) */
    v_cmp_lt_u32_e64 s[48:49], s53, v3  /* py > bot_y */
    v_cmp_lt_f32_e64 s[50:51], 0.5, v17 /* curr(p).g > 0.5 (bright text/UI; never dark asphalt) */
    s_and_b64 s[48:49], s[48:49], s[50:51]
    v_cmp_gt_u32_e64 s[50:51], s43, v3  /* py < top_y (top 12.5%) */
    s_or_b64 s[48:49], s[48:49], s[50:51]
    v_cmp_gt_f32_e64 s[46:47], s70, v27 /* diff_p < 0.022 */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_or_b64 vcc, vcc, s[46:47]

    s_mov_b64 s[82:83], vcc             /* unchanged, for the carry step below */

    /* Plain sky does not change between frames either. Where it looks like p on both sides
     * along the motion, this is flat background and not UI: keep its motion, so an object that
     * passes over it is not dropped. Such an object is itself at prev(p + d) and curr(p - d),
     * so look at the opposite pair. Off-screen reads as black and stays locked. */
    s_and_b32 s40, s41, 3               /* midpoint passes only */
    s_cbranch_scc0 .Lsky_done
    s_bitcmp1_b32 s41, 22
    s_cbranch_scc0 .Lsky_along
    /* With carried motion: flat in at least three of four directions, 29 px away at 4K. Letters
     * and bars are thinner than that one way or the other, sky and walls are not, and one side
     * may well be the object that passes. */
    s_lshr_b32 s40, s39, 7
    v_add_nc_u32 v10, s40, v2
    v_sub_nc_u32 v11, v2, s40
    v_add_nc_u32 v12, s40, v3
    v_sub_nc_u32 v13, v3, s40
    v_mov_b32 v20, v10
    v_mov_b32 v21, v3
    v_mov_b32 v22, v11
    v_mov_b32 v23, v3
    v_mov_b32 v26, v2
    v_mov_b32 v27, v12
    v_mov_b32 v28, v2
    v_mov_b32 v29, v13
    image_load v[10:12], v[20:21], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* right */
    image_load v[20:22], v[22:23], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* left */
    s_waitcnt vmcnt(0)
    v_sub_f32 v10, v10, v16
    v_sub_f32 v11, v11, v17
    v_sub_f32 v12, v12, v18
    v_max3_f32 v10, |v10|, |v11|, |v12|
    v_cmp_gt_f32_e64 s[46:47], 0x3d23d70a, v10
    v_sub_f32 v20, v20, v16
    v_sub_f32 v21, v21, v17
    v_sub_f32 v22, v22, v18
    v_max3_f32 v20, |v20|, |v21|, |v22|
    v_cmp_gt_f32_e64 s[48:49], 0x3d23d70a, v20
    image_load v[10:12], v[26:27], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* below */
    image_load v[20:22], v[28:29], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* above */
    s_waitcnt vmcnt(0)
    v_sub_f32 v10, v10, v16
    v_sub_f32 v11, v11, v17
    v_sub_f32 v12, v12, v18
    v_max3_f32 v10, |v10|, |v11|, |v12|
    v_cmp_gt_f32_e64 s[50:51], 0x3d23d70a, v10
    v_sub_f32 v20, v20, v16
    v_sub_f32 v21, v21, v17
    v_sub_f32 v22, v22, v18
    v_max3_f32 v20, |v20|, |v21|, |v22|
    v_cmp_gt_f32_e64 s[60:61], 0x3d23d70a, v20
    s_and_b64 s[76:77], s[46:47], s[48:49]
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 s[48:49], s[50:51], s[60:61]
    s_or_b64 s[50:51], s[50:51], s[60:61]
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 s[76:77], s[76:77], s[50:51]
    s_or_b64 s[46:47], s[46:47], s[76:77]
    s_andn2_b64 vcc, vcc, s[46:47]
    s_branch .Lsky_done
.Lsky_along:
    v_sub_f32 v10, v4, v8
    v_sub_f32 v11, v5, v9
    v_add_f32 v12, v4, v8
    v_add_f32 v13, v5, v9
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    v_cvt_u32_f32 v12, v12
    v_cvt_u32_f32 v13, v13
    image_load v[20:22], v[10:11], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* prev(p - d) */
    image_load v[26:28], v[12:13], s[4:11]  dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* curr(p + d) */
    s_waitcnt vmcnt(0)
    v_sub_f32 v20, v20, v16
    v_sub_f32 v21, v21, v17
    v_sub_f32 v22, v22, v18
    v_sub_f32 v26, v26, v16
    v_sub_f32 v27, v27, v17
    v_sub_f32 v28, v28, v18
    v_max3_f32 v20, |v20|, |v21|, |v22|
    v_max3_f32 v26, |v26|, |v27|, |v28|
    v_max_f32 v20, v20, v26
    v_cmp_gt_f32_e64 s[46:47], 0x3d23d70a, v20 /* both within 0.04 */
    s_andn2_b64 vcc, vcc, s[46:47]
.Lsky_done:
    v_cmp_gt_u32_e64 s[46:47], s54, v2  /* px < hud_mm_x */
    v_cmp_lt_u32_e64 s[48:49], s55, v3  /* py > hud_mm_y */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_or_b64 vcc, vcc, s[46:47]
    v_sub_nc_u32 v26, v2, s62
    v_sub_nc_u32 v27, v3, s63
    v_max_u32 v26, v26, v27
    v_cmp_gt_u32_e64 s[46:47], 48, v26
    s_or_b64 vcc, vcc, s[46:47]
    s_mov_b64 s[80:81], vcc             /* held: UI, minimap or reticle */
    v_cndmask_b32 v8, v8, v14, vcc
    v_cndmask_b32 v9, v9, v14, vcc

    /* Mode selector at desc_va+0xcc: bits[1:0] = 0 (Low-Latency), 1 (Smooth 2x t=0.5),
     * 2 (Smooth 3x t=0.333), 3 (Smooth 3x t=0.667); bits[15:8]=RCAS, [17:16]=depth_fx, [31:24]=dof_focus. */
    /* Preserve MOTION, Enhanced HUD and PQ bits only for the midpoint pass. */
    s_and_b32 s78, s41, 0x400000        /* bit 22: the carry pass ran, use its result */
    s_and_b32 s41, s41, 0x380003
    s_cbranch_scc1 .Lbidi_path

    /* Forward-extrapolated sub-pixel coord qf = clamp(p + d, 0, [max_x, max_y]),
     * split into integer base (x0, y0) in (v10, v11) and bilinear frac (fx, fy) in (v4, v5) */
    v_add_f32 v10, v4, v8
    v_add_f32 v11, v5, v9
    v_max_f32 v10, 0.0, v10
    v_max_f32 v11, 0.0, v11
    v_cvt_f32_u32 v12, s39
    v_cvt_f32_u32 v13, s52
    v_min_f32 v10, v12, v10
    v_min_f32 v11, v13, v11
    v_floor_f32 v12, v10
    v_floor_f32 v13, v11
    v_sub_f32 v4, v10, v12              /* fx in [0, 1) */
    v_sub_f32 v5, v11, v13              /* fy in [0, 1) */
    v_cvt_u32_f32 v10, v12              /* x0 */
    v_cvt_u32_f32 v11, v13              /* y0 */

    /* Map q -> Velocity texel coord (v12, v13) and fetch vel(q), curr(q), prev(q) */
    v_cvt_f32_u32 v12, v10
    v_cvt_f32_u32 v13, v11
    v_mul_f32 v12, v12, v24
    v_mul_f32 v13, v13, v25
    v_cvt_u32_f32 v12, v12
    v_cvt_u32_f32 v13, v13

    image_load v[28:29], v[12:13], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* vel(q) */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lno_depth_q
    image_load v31, v[12:13], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(q) */
.Lno_depth_q:
    image_load v[20:23], v[10:11], s[4:11]  dmask:0xf dim:SQ_RSRC_IMG_2D glc dlc /* curr(q) */
    image_load v[12:14], v[10:11], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* prev(q) */
    s_waitcnt vmcnt(0)

    /* Guard A: Velocity consistency |d_q - d_p| <= max(1.5, 0.09 * |d_p|); -10000 sentinels at q rejected */
    v_mul_f32 v28, v28, v6
    v_mul_f32 v29, v29, v7
    v_sub_f32 v28, v28, v8
    v_sub_f32 v29, v29, v9
    v_add_f32_e64 v28, |v28|, |v29|

    /* Guard B: Destination static HUD check |curr(q) - prev(q)| >= 0.008 (blocks HUD smear into sky) */
    v_sub_f32 v24, v20, v12
    v_sub_f32 v25, v21, v13
    v_sub_f32 v26, v22, v14
    v_add_f32_e64 v27, |v24|, |v25|
    v_add_f32_e64 v27, v27, |v26|

    v_add_f32_e64 v26, |v8|, |v9|
    v_mul_f32 v24, 0x3e0f5c29, v26
    v_max_f32 v24, 2.0, v24
    v_cmp_ge_f32_e64 s[46:47], v24, v28 /* max(2.0, 0.14*|d_p|) >= |d_q - d_p| */
    v_mov_b32 v24, s45                  /* 0.006 global Guard B */
    s_lshr_b32 s43, s52, 3              /* top_y = max_y >> 3 */
    v_cmp_lt_u32_e64 s[48:49], s53, v11 /* qy > bot_y (bottom 12.5%) */
    v_cmp_lt_f32_e64 s[50:51], 0.5, v21 /* curr(q).g > 0.5 (bright text/UI) */
    s_and_b64 s[48:49], s[48:49], s[50:51]
    v_cmp_gt_u32_e64 s[50:51], s43, v11 /* qy < top_y */
    s_or_b64 s[48:49], s[48:49], s[50:51]
    v_cndmask_b32_e64 v24, v24, s70, s[48:49]
    v_cmp_le_f32 vcc, v24, v27          /* thresh <= diff_q */
    s_and_b64 vcc, vcc, s[46:47]

    /* Depth Disocclusion Guard (reversed-Z): reject warp across character/hair/pole silhouettes
     *   max(d_p, d_q) <= 1.35 * min(d_p, d_q) + 0.0005 */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lno_depth_guard
    s_load_dwordx8 s[20:27], s[0:1], 0x40 glc dlc /* restore T# out asynchronously */
    v_max_f32 v24, v15, v31
    v_min_f32 v25, v15, v31
    v_mul_f32 v25, 0x3f9c28f6, v25
    v_add_f32 v25, 0x399d4952, v25
    v_cmp_ge_f32_e64 s[46:47], v25, v24
    s_and_b64 vcc, vcc, s[46:47]
.Lno_depth_guard:

    /* FSR 3 Camera-Pan Relaxation with 6 px deadzone (v31 now free after depth guard):
     *   v31 = min(0.12, 0.004 * max(0, |d_p| - 6.0))
     * Zero relaxation on character/hair (|d_p| <= 6 px), clean relaxation on fast camera pans. */
    v_subrev_f32 v31, 0x40c00000, v26   /* 6.0 px deadzone */
    v_max_f32 v31, 0.0, v31
    v_mul_f32 v31, 0x3b83126f, v31
    v_min_f32 v31, 0x3da3d70a, v31

    /* Guard C: Reject q falling inside minimap or center reticle */
    v_cmp_gt_u32_e64 s[46:47], s54, v10 /* qx < hud_mm_x */
    v_cmp_lt_u32_e64 s[48:49], s55, v11 /* qy > hud_mm_y */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    v_sub_nc_u32 v26, v10, s62
    v_sub_nc_u32 v27, v11, s63
    v_max_u32 v26, v26, v27
    v_cmp_gt_u32_e64 s[48:49], 48, v26
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_andn2_b64 vcc, vcc, s[46:47]

    /* Temporal motion validation (PR #56):
     * Pixels rejected above already use curr(p); skip their temporal fetch. */
    s_and_saveexec_b64 s[50:51], vcc
    s_cbranch_execz .Lrestore_exec

    /* d is a half-frame sampling displacement. Check whether curr(p) falls inside the
     * 2x2 bilinear neighborhood [min_prev, max_prev] around prev(p + 2d) (TAA/FSR 3
     * neighborhood clamp). Eliminates false rejections on sharp edges/trees/buildings
     * caused by sub-pixel rounding + TAA jitter during camera pans, while keeping
     * true disocclusions/ghosting 100% rejected. */
    v_cvt_f32_u32 v6, v2
    v_cvt_f32_u32 v7, v3
    v_fma_f32 v6, 2.0, v8, v6
    v_fma_f32 v7, 2.0, v9, v7
    v_floor_f32 v6, v6
    v_floor_f32 v7, v7
    v_cvt_i32_f32 v6, v6
    v_cvt_i32_f32 v7, v7
    v_cmp_ge_u32_e64 s[46:47], s39, v6
    v_cmp_ge_u32_e64 s[48:49], s52, v7
    s_and_b64 vcc, vcc, s[46:47]
    s_and_b64 vcc, vcc, s[48:49]
    v_max_i32 v6, 0, v6                 /* x0 */
    v_min_i32 v6, s39, v6
    v_max_i32 v7, 0, v7                 /* y0 */
    v_min_i32 v7, s52, v7
    v_add_nc_u32 v8, 1, v6
    v_min_u32 v8, s39, v8               /* x1 = min(x0 + 1, max_x) */
    v_mov_b32 v9, v7                    /* (x1, y0) */
    v_mov_b32 v12, v6
    v_add_nc_u32 v13, 1, v7
    v_min_u32 v13, s52, v13             /* (x0, y1) */
    v_mov_b32 v14, v8
    v_mov_b32 v15, v13                  /* (x1, y1) */

    image_load v[24:26], v[6:7],   s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p00 */
    image_load v[27:29], v[8:9],   s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p10 */
    s_waitcnt vmcnt(0)
    v_min_f32 v6,  v24, v27             /* min_r */
    v_min_f32 v7,  v25, v28             /* min_g */
    v_min_f32 v8,  v26, v29             /* min_b */
    v_max_f32 v24, v24, v27             /* max_r */
    v_max_f32 v25, v25, v28             /* max_g */
    v_max_f32 v26, v26, v29             /* max_b */

    image_load v[27:29], v[12:13], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p01 (L0 hit) */
    s_waitcnt vmcnt(0)
    v_min_f32 v6,  v6,  v27
    v_min_f32 v7,  v7,  v28
    v_min_f32 v8,  v8,  v29
    v_max_f32 v24, v24, v27
    v_max_f32 v25, v25, v28
    v_max_f32 v26, v26, v29

    image_load v[27:29], v[14:15], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p11 (L0 hit) */
    s_waitcnt vmcnt(0)
    v_min_f32 v6,  v6,  v27
    v_min_f32 v7,  v7,  v28
    v_min_f32 v8,  v8,  v29
    v_max_f32 v24, v24, v27
    v_max_f32 v25, v25, v28
    v_max_f32 v26, v26, v29

    /* Distance of curr(p) outside [min_prev, max_prev] per channel */
    v_max_f32 v6,  v6,  v16
    v_min_f32 v24, v24, v6              /* clamped_r */
    v_max_f32 v7,  v7,  v17
    v_min_f32 v25, v25, v7              /* clamped_g */
    v_max_f32 v8,  v8,  v18
    v_min_f32 v26, v26, v8              /* clamped_b */

    v_sub_f32 v24, v24, v16
    v_sub_f32 v25, v25, v17
    v_sub_f32 v26, v26, v18
    v_add_f32_e64 v24, |v24|, |v25|
    v_add_f32_e64 v24, v24, |v26|
    v_mul_f32 v25, 0x3f400000, v30
    v_add_f32 v25, 0x3d8f5c29, v25
    v_add_f32 v25, v31, v25             /* + pan_relax (up to +0.08 on fast pans) */
    v_min_f32 v25, 0x3e3851ec, v25
    v_cmp_ge_f32_e64 s[46:47], v25, v24
    s_and_b64 vcc, vcc, s[46:47]

.Lrestore_exec:
    s_and_b64 vcc, vcc, exec
    s_mov_b64 exec, s[50:51]

    /* Skip 3 extra bilinear taps when no lane in this Wave64 passed guards */
    s_cbranch_vccz .Lstore

    /* Sub-pixel 4-tap bilinear interpolation of curr(qf) using (x0,y0) in (v10,v11),
     * (fx,fy) in (v4,v5), and c00 already loaded in v[20:23] */
    v_add_nc_u32 v6, 1, v10
    v_min_u32 v6, s39, v6               /* x1 = min(x0 + 1, max_x) */
    v_mov_b32 v7, v11                   /* y0 */
    v_mov_b32 v8, v10                   /* x0 */
    v_add_nc_u32 v9, 1, v11
    v_min_u32 v9, s52, v9               /* y1 = min(y0 + 1, max_y) */
    v_mov_b32 v10, v6                   /* x1 */
    v_mov_b32 v11, v9                   /* y1 */
    image_load v[24:26], v[6:7],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c10 */
    image_load v[27:29], v[8:9],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c01 */
    image_load v[12:14], v[10:11], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c11 */
    s_waitcnt vmcnt(0)

    v_sub_f32 v24, v24, v20
    v_sub_f32 v25, v25, v21
    v_sub_f32 v26, v26, v22
    v_fma_f32 v20, v4, v24, v20         /* top.r */
    v_fma_f32 v21, v4, v25, v21         /* top.g */
    v_fma_f32 v22, v4, v26, v22         /* top.b */

    v_sub_f32 v12, v12, v27
    v_sub_f32 v13, v13, v28
    v_sub_f32 v14, v14, v29
    v_fma_f32 v27, v4, v12, v27         /* bot.r */
    v_fma_f32 v28, v4, v13, v28         /* bot.g */
    v_fma_f32 v29, v4, v14, v29         /* bot.b */

    v_sub_f32 v27, v27, v20
    v_sub_f32 v28, v28, v21
    v_sub_f32 v29, v29, v22
    v_fma_f32 v20, v5, v27, v20         /* out.r */
    v_fma_f32 v21, v5, v28, v21         /* out.g */
    v_fma_f32 v22, v5, v29, v22         /* out.b */

    /* Crisp binary select: 100% warped or 100% curr(p) (zero double-image ghosting) */
    v_cndmask_b32 v0,  v0,  v8,  vcc    /* track warped source (x0, y0) for RCAS/DoF */
    v_cndmask_b32 v1,  v1,  v7,  vcc
    v_cndmask_b32 v16, v16, v20, vcc
    v_cndmask_b32 v17, v17, v21, vcc
    v_cndmask_b32 v18, v18, v22, vcc
    v_cndmask_b32 v19, v19, v23, vcc
    s_branch .Lstore

    /* Mode 2 (Smooth): Bidirectional N-1 <-> N interpolation at t = 0.5.
     * Full Guard A (velocity consistency) + Guard B (destination static HUD) +
     * Guard C (HUD zones) + Depth Disocclusion Guard + 4-tap subpixel bilinear
     * on both prev(p+d) and curr(p-d) + strict 0.10 color match -> clean curr(p) fallback. */
.Lbidi_path:
    s_cmp_eq_u32 s78, 0
    s_cbranch_scc1 .Lno_carry

    /* Carried motion (fg_carry_main): the splat buffer already says which texel of frame N lies
     * over p halfway, nearest first. Take its motion and depth instead of looking for them.
     * Unchanged pixels over something that hardly moves stay held: nothing tells UI and
     * background apart there, and an object passing behind UI must not be drawn over it. */
    v_add_f32_e64 v28, |v8|, |v9|
    v_cmp_gt_f32_e64 s[46:47], 4.0, v28
    s_and_b64 s[46:47], s[46:47], s[82:83]
    s_or_b64 s[80:81], s[80:81], s[46:47]
    s_and_b32 s74, s72, 0x7fffff
    s_add_u32 s74, s74, 0x1000000       /* splat buffer, behind both depth halves */
    v_mul_f32 v10, v4, v24
    v_mul_f32 v11, v5, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    v_mad_u32_u24 v12, v11, s36, v10
    v_lshl_add_u32 v12, v12, 2, s74
    global_load_dword v20, v12, s[0:1] glc dlc
    s_waitcnt vmcnt(0)
    v_cmp_eq_u32 vcc, 0, v20
    s_cbranch_vccz .Lcarry_found

    /* Nothing landed here: this spot was just uncovered. Look left, down, right and up for the
     * first texel that has something and take the farthest of the four, the background. */
    v_mov_b32 v21, -1
    s_mov_b32 s75, 1
    s_mov_b32 s76, 0
    s_mov_b32 s79, 4
.Lhole_dir:
    v_mov_b32 v22, 0
    s_mov_b32 s77, 1
.Lhole_step:
    s_mul_i32 s40, s75, s77
    s_mul_i32 s43, s76, s77
    v_add_nc_u32 v26, s40, v10
    v_add_nc_u32 v27, s43, v11
    v_cmp_gt_u32_e64 s[46:47], s36, v26
    v_cmp_gt_u32_e64 s[48:49], s37, v27
    s_and_b64 s[46:47], s[46:47], s[48:49]
    v_cndmask_b32_e64 v28, 0, v26, s[46:47]
    v_cndmask_b32_e64 v29, 0, v27, s[46:47]
    v_mad_u32_u24 v28, v29, s36, v28
    v_lshl_add_u32 v28, v28, 2, s74
    global_load_dword v28, v28, s[0:1] glc dlc
    s_waitcnt vmcnt(0)
    v_cmp_eq_u32_e64 s[48:49], 0, v22   /* first one only */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    v_cndmask_b32_e64 v22, v22, v28, s[46:47]
    v_cndmask_b32_e64 v13, v13, v26, s[46:47]
    v_cndmask_b32_e64 v14, v14, v27, s[46:47]
    s_add_u32 s77, s77, s77
    s_cmp_le_u32 s77, 64
    s_cbranch_scc1 .Lhole_step
    v_sub_nc_u32 v22, v22, 1            /* nothing found becomes the largest value */
    v_cmp_lt_u32_e64 s[46:47], v22, v21
    v_cndmask_b32_e64 v21, v21, v22, s[46:47]
    v_cndmask_b32_e64 v0, v0, v13, s[46:47]
    v_cndmask_b32_e64 v1, v1, v14, s[46:47]
    s_sub_u32 s40, 0, s76               /* next direction: a quarter turn */
    s_mov_b32 s76, s75
    s_mov_b32 s75, s40
    s_sub_u32 s79, s79, 1
    s_cmp_lg_u32 s79, 0
    s_cbranch_scc1 .Lhole_dir
    v_add_nc_u32 v21, 1, v21
    v_cndmask_b32 v20, v20, v21, vcc
    v_cndmask_b32 v10, v10, v0, vcc
    v_cndmask_b32 v11, v11, v1, vcc
    v_mov_b32 v0, v2                    /* source of the pixel again, for RCAS/DoF */
    v_mov_b32 v1, v3
.Lcarry_found:
    v_cmp_ne_u32_e64 s[60:61], 0, v20
    s_andn2_b64 s[60:61], s[60:61], s[80:81]
    v_bfe_u32 v12, v20, 8, 9            /* where it came from: target + (x - 256, y - 128) */
    v_and_b32 v13, 0xff, v20
    v_add_nc_u32 v10, v10, v12
    v_add_nc_u32 v11, v11, v13
    v_sub_nc_u32 v10, v10, 0x100
    v_sub_nc_u32 v11, v11, 0x80
    image_load v[12:13], v[10:11], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* its motion c */
    image_load v22, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* its depth */
    s_waitcnt vmcnt(0)
    v_mul_f32 v12, v12, v6
    v_mul_f32 v13, v13, v7
    v_add_f32_e64 v20, |v12|, |v13|
    v_cmp_nge_f32 vcc, 0x44960000, v20  /* sentinel: no motion */
    v_cndmask_b32_e64 v12, v12, 0, vcc
    v_cndmask_b32_e64 v13, v13, 0, vcc
    /* Shadow rule, as in the look-ahead below: only on one flat surface */
    v_mul_f32 v10, 0.5, v12
    v_mul_f32 v11, 0.5, v13
    v_sub_f32 v10, v4, v10
    v_sub_f32 v11, v5, v11
    v_mul_f32 v10, v10, v24
    v_mul_f32 v11, v11, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    image_load v14, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(p - c/2) */
    s_waitcnt vmcnt(0)
    v_add_f32 v14, v14, v14
    v_add_f32 v20, v15, v22
    v_sub_f32 v14, v14, v20
    v_sub_f32 v20, v15, v22
    v_mul_f32 v21, 0x3cf5c28f, v15
    v_fma_f32 v21, 0.5, |v20|, v21
    v_cmp_lt_f32_e64 s[46:47], v21, |v14|
    v_mul_f32 v21, 1.5, v15
    v_cmp_gt_f32_e64 s[48:49], v22, v21
    s_or_b64 s[46:47], s[46:47], s[48:49]
    v_cndmask_b32_e64 v30, v30, v24, s[46:47]
    v_sub_f32 v20, v12, v8
    v_sub_f32 v21, v13, v9
    v_add_f32_e64 v20, |v20|, |v21|
    v_cmp_lt_f32_e64 s[46:47], 2.0, v20 /* another surface than p's own */
    s_and_b64 s[46:47], s[46:47], s[60:61]
    v_cndmask_b32_e64 v8, v8, v12, s[60:61]
    v_cndmask_b32_e64 v9, v9, v13, s[60:61]
    v_cndmask_b32_e64 v15, v15, v22, s[60:61]
    v_add_f32_e64 v28, |v8|, |v9|
    v_cmp_le_f32 vcc, 0x3e800000, v28
    s_or_b64 vcc, vcc, s[46:47]         /* or it stands still, but p's own does not */
    s_andn2_b64 vcc, vcc, s[80:81]
    s_cbranch_vccz .Lbidi_static
    s_branch .Lahead_done
.Lno_carry:
    v_add_f32_e64 v28, |v8|, |v9|
    v_cmp_le_f32 vcc, 0x3e800000, v28          /* vcc = 1 where |dx|+|dy| >= 0.25 */
    s_cbranch_vccz .Lbidi_static        /* static / HUD wave -> keep crisp curr(p) */

    /* Look ahead: d is how frame N moves at p, but halfway a nearer object can be at p that has
     * moved on since. Take the motion c found at p - d; if a nearer surface at p - c moves by c
     * too, it does pass over p at the midpoint, so use its motion and depth instead. */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lahead_done
    s_mov_b64 s[60:61], vcc
    s_mov_b32 s74, 1.0                  /* two tries: p - d, then p - 1.5 d, as a near object */
.Lahead_step:                           /* moves further than the background it covers */
    v_mul_f32 v10, s74, v8
    v_mul_f32 v11, s74, v9
    v_sub_f32 v10, v4, v10
    v_sub_f32 v11, v5, v11
    v_mul_f32 v10, v10, v24
    v_mul_f32 v11, v11, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    image_load v[12:13], v[10:11], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* vel(p - d) */
    image_load v22, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(p - d) */
    s_waitcnt vmcnt(0)
    v_mul_f32 v12, v12, v6              /* c.x */
    v_mul_f32 v13, v13, v7              /* c.y */

    /* Look behind: p's surface is over p halfway only if it is also found at p - d. If something
     * farther that moves differently is there, the surface had not arrived yet and p still
     * showed the background: use the background's motion and depth. */
    s_cmp_lg_u32 s74, 1.0
    s_cbranch_scc1 .Lbehind_done

    /* Reversed-Z depth is linear over a flat surface. If the depth halfway to p - d is not the
     * average of both ends there is an edge in between, so no shadow lying on one surface. */
    v_mul_f32 v10, 0.5, v8
    v_mul_f32 v11, 0.5, v9
    v_sub_f32 v10, v4, v10
    v_sub_f32 v11, v5, v11
    v_mul_f32 v10, v10, v24
    v_mul_f32 v11, v11, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    image_load v14, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(p - d/2) */
    s_waitcnt vmcnt(0)
    v_add_f32 v14, v14, v14
    v_add_f32 v20, v15, v22
    v_sub_f32 v14, v14, v20
    v_sub_f32 v20, v15, v22
    v_mul_f32 v21, 0x3cf5c28f, v15
    v_fma_f32 v21, 0.5, |v20|, v21
    v_cmp_lt_f32_e64 s[46:47], v21, |v14|
    v_cndmask_b32_e64 v30, v30, v24, s[46:47] /* v24 >= 0.16: never a static shadow candidate below */
    v_sub_f32 v20, v12, v8
    v_sub_f32 v21, v13, v9
    v_add_f32_e64 v20, |v20|, |v21|
    v_cmp_lt_f32_e64 s[46:47], 4.0, v20
    v_cmp_gt_f32_e64 s[48:49], 0x44960000, v20 /* < 1200 px: not a sentinel */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    v_mul_f32 v21, 0x3f851eb8, v22
    v_cmp_gt_f32_e64 s[48:49], v15, v21
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 s[46:47], s[46:47], vcc
    v_cndmask_b32_e64 v8, v8, v12, s[46:47]
    v_cndmask_b32_e64 v9, v9, v13, s[46:47]
    v_cndmask_b32_e64 v15, v15, v22, s[46:47]
.Lbehind_done:

    v_sub_f32 v10, v4, v12
    v_sub_f32 v11, v5, v13
    v_mul_f32 v10, v10, v24
    v_mul_f32 v11, v11, v25
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    image_load v[20:21], v[10:11], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* vel(p - c) */
    image_load v14, v[10:11], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(p - c) */
    s_waitcnt vmcnt(0)
    v_mul_f32 v20, v20, v6
    v_mul_f32 v21, v21, v7
    v_sub_f32 v20, v20, v12
    v_sub_f32 v21, v21, v13
    v_add_f32_e64 v20, |v20|, |v21|
    v_cmp_gt_f32_e64 s[46:47], 2.0, v20 /* moves by c as well (within 2 px) */
    s_and_b64 vcc, vcc, s[46:47]
    v_mul_f32 v21, 0x3f851eb8, v15
    v_cmp_gt_f32_e64 s[46:47], v14, v21 /* nearer than p */
    s_and_b64 vcc, vcc, s[46:47]
    v_mul_f32 v21, 1.5, v15             /* clearly nearer: an object, not a shadow */
    v_cmp_gt_f32_e64 s[46:47], v14, v21
    s_and_b64 s[46:47], s[46:47], vcc
    v_cndmask_b32_e64 v30, v30, v24, s[46:47]
    v_cndmask_b32 v8, v8, v12, vcc
    v_cndmask_b32 v9, v9, v13, vcc
    v_cndmask_b32 v15, v15, v14, vcc
    s_mov_b64 vcc, s[60:61]
    s_cmp_eq_u32 s74, 1.0
    s_mov_b32 s74, 1.5
    s_cbranch_scc1 .Lahead_step
.Lahead_done:

    /* Save static-on-screen shadow candidate mask (diff_p < 0.04f) in dead s[58:59] before
     * v30 is reused for fyc (blocks high-speed car shadow jittering & double-shadow ghosting). */
    s_mov_b32 s40, 0x3d23d70a           /* 0.04f */
    /* Enhanced HUD: consider small temporal changes in translucent overlays.
     * Only hold a pixel when warping also produces a large color mismatch. */
    s_bitcmp1_b32 s41, 20
    s_cselect_b32 s40, 0x3d75c28f, s40  /* 0.060 */
    v_cmp_gt_f32_e64 s[58:59], s40, v30
    v_cmp_gt_f32_e64 s[76:77], 0x3e19999a, v30 /* 0.15, for a much brighter warp only */

    /* Parameterized bidirectional scales from s41 (1: t=0.5, 2: t=0.333, 3: t=0.667):
     *   d = 0.5*MV => q_curr = p - scale_c * d, q_prev = p + scale_p * d
     *   Keep v6, v7 (half_out/vel) and v8, v9 (dx, dy) intact for Guard A below. */
    s_mov_b32 s46, 1.0           /* 1.0f (scale_curr for t=0.5) */
    s_mov_b32 s47, 1.0           /* 1.0f (scale_prev for t=0.5) */
    s_mov_b32 s40, 0x3faaaaab           /* 4/3 = 1.333333f */
    s_mov_b32 s43, 0x3f2aaaab           /* 2/3 = 0.666667f */
    s_cmp_eq_u32 s41, 2
    s_cselect_b32 s46, s40, s46
    s_cselect_b32 s47, s43, s47
    s_cmp_eq_u32 s41, 3
    s_cselect_b32 s46, s43, s46
    s_cselect_b32 s47, s40, s47

    /* Subpixel q_curr = clamp(p - scale_curr * d, 0, [max_x, max_y]); record out-of-bounds
     * screen-exit lanes in dead s[2:3] so bottom/side edges fall back to on-screen prev_bi. */
    v_cvt_f32_u32 v26, s39              /* float(max_x) */
    v_cvt_f32_u32 v27, s52              /* float(max_y) */
    v_mul_f32 v28, s46, v8
    v_mul_f32 v29, s46, v9
    v_sub_f32 v28, v4, v28              /* raw q_curr_x */
    v_sub_f32 v29, v5, v29              /* raw q_curr_y */
    v_max_f32 v12, 0.0, v28
    v_max_f32 v13, 0.0, v29
    v_min_f32 v12, v26, v12             /* clamped q_curr_x */
    v_min_f32 v13, v27, v13             /* clamped q_curr_y */
    v_cmp_neq_f32_e64 s[2:3],   v12, v28 /* oob_curr_x */
    v_cmp_neq_f32_e64 s[48:49], v13, v29 /* oob_curr_y */
    s_or_b64 s[2:3], s[2:3], s[48:49]    /* oob_curr */
    v_floor_f32 v28, v12
    v_floor_f32 v29, v13
    v_sub_f32 v14, v12, v28             /* fxc in [0, 1) */
    v_sub_f32 v30, v13, v29             /* fyc in [0, 1) */
    v_cvt_u32_f32 v12, v28              /* xc */
    v_cvt_u32_f32 v13, v29              /* yc */

    /* Subpixel q_prev = clamp(p + scale_prev * d, 0, [max_x, max_y]); record out-of-bounds
     * lanes in dead s[60:61] so stretched edge pixels never pollute prev_bi. */
    v_mul_f32 v28, s47, v8
    v_mul_f32 v29, s47, v9
    v_add_f32 v28, v4, v28              /* raw q_prev_x */
    v_add_f32 v29, v5, v29              /* raw q_prev_y */
    v_max_f32 v10, 0.0, v28
    v_max_f32 v11, 0.0, v29
    v_min_f32 v10, v26, v10             /* clamped q_prev_x */
    v_min_f32 v11, v27, v11             /* clamped q_prev_y */
    v_cmp_neq_f32_e64 s[60:61], v10, v28 /* oob_prev_x */
    v_cmp_neq_f32_e64 s[48:49], v11, v29 /* oob_prev_y */
    s_or_b64 s[60:61], s[60:61], s[48:49] /* oob_prev */
    v_floor_f32 v28, v10
    v_floor_f32 v29, v11
    v_sub_f32 v4, v10, v28              /* fxp in [0, 1) */
    v_sub_f32 v5, v11, v29              /* fyp in [0, 1) */
    v_cvt_u32_f32 v10, v28              /* xp */
    v_cvt_u32_f32 v11, v29              /* yp */

    /* Guard C: a side that lands inside the minimap or center reticle counts as out of
     * bounds, so the other side can still fill the pixel. */
    v_cmp_gt_u32_e64 s[46:47], s54, v12 /* xc < hud_mm_x */
    v_cmp_lt_u32_e64 s[48:49], s55, v13 /* yc > hud_mm_y */
    s_and_b64 s[46:47], s[46:47], s[48:49]
    s_or_b64 s[2:3], s[2:3], s[46:47]
    v_cmp_gt_u32_e64 s[48:49], s54, v10 /* xp < hud_mm_x */
    v_cmp_lt_u32_e64 s[50:51], s55, v11 /* yp > hud_mm_y */
    s_and_b64 s[48:49], s[48:49], s[50:51]
    s_or_b64 s[60:61], s[60:61], s[48:49]
    v_sub_nc_u32 v26, v12, s62
    v_sub_nc_u32 v27, v13, s63
    v_max_u32 v26, v26, v27
    v_cmp_gt_u32_e64 s[48:49], 48, v26
    s_or_b64 s[2:3], s[2:3], s[48:49]
    v_sub_nc_u32 v26, v10, s62
    v_sub_nc_u32 v27, v11, s63
    v_max_u32 v26, v26, v27
    v_cmp_gt_u32_e64 s[48:49], 48, v26
    s_or_b64 s[60:61], s[60:61], s[48:49]

    /* Guard A (Velocity Consistency) + Dual Depth Disocclusion Guard at q_curr & q_prev */
    v_cvt_f32_u32 v28, v12
    v_cvt_f32_u32 v29, v13
    v_mul_f32 v28, v28, v24             /* xc * (vel_w / out_w) */
    v_mul_f32 v29, v29, v25             /* yc * (vel_h / out_h) */
    v_cvt_u32_f32 v28, v28
    v_cvt_u32_f32 v29, v29
    image_load v[20:21], v[28:29], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* vel(q_curr) */
    v_cvt_f32_u32 v26, v10
    v_cvt_f32_u32 v27, v11
    v_mul_f32 v26, v26, v24             /* xp * (vel_w / out_w) */
    v_mul_f32 v27, v27, v25             /* yp * (vel_h / out_h) */
    v_cvt_u32_f32 v26, v26
    v_cvt_u32_f32 v27, v27
    image_load v[24:25], v[26:27], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc /* vel(q_prev) */
    s_andn2_b64 s[50:51], vcc, s[60:61] /* prev_ok = motion>=0.25 & !(oob_prev | GuardC) */
    s_andn2_b64 vcc,      vcc, s[2:3]   /* curr_ok = motion>=0.25 & !(oob_curr | GuardC) */
    s_mov_b64 s[64:65], vcc             /* curr_soft: may be moved if both strict checks fail */
    s_mov_b64 s[86:87], s[50:51]        /* the older side can be shown at all */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lbidi_no_dep_ld
    image_load v31, v[28:29], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(q_curr) */
    image_load v23, v[26:27], s[20:27] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc /* depth(q_prev) */
    s_cmp_eq_u32 s73, 0
    s_cbranch_scc1 .Lbidi_no_dep_ld
    v_mad_u32_u24 v22, v27, s36, v26    /* the real thing: the previous frame's own depth there */
    v_lshl_add_u32 v22, v22, 1, s73
    s_waitcnt vmcnt(0)
    global_load_ushort v23, v22, s[0:1] glc dlc
    s_waitcnt vmcnt(0)
    v_cvt_f32_f16 v23, v23
.Lbidi_no_dep_ld:
    s_waitcnt vmcnt(0)

    /* Guard A: |d(q_curr) - d(p)| <= max(3.0, 0.18 * |d(p)|) -> curr_ok (vcc)
     *      and |d(q_prev) - d(p)| <= max(3.0, 0.18 * |d(p)|) -> prev_ok (s[50:51])
     * Rejects noisy/speckle vectors on both sides so prev_bi never stamps random dots. */
    v_mul_f32 v20, v20, v6
    v_mul_f32 v21, v21, v7
    v_sub_f32 v20, v20, v8
    v_sub_f32 v21, v21, v9
    v_add_f32_e64 v20, |v20|, |v21|
    v_mul_f32 v24, v24, v6
    v_mul_f32 v25, v25, v7
    v_sub_f32 v24, v24, v8
    v_sub_f32 v25, v25, v9
    v_add_f32_e64 v24, |v24|, |v25|
    v_add_f32_e64 v26, |v8|, |v9|
    v_mul_f32 v27, 0x3e3851ec, v26
    v_max_f32 v27, 0x40400000, v27
    v_mov_b32 v21, v20
    s_cmp_eq_u32 s73, 0
    s_cbranch_scc1 .Lno_hist_a
    v_mul_f32 v24, 0.5, v27             /* q_prev has the wrong frame's motion: let depth alone decide */
.Lno_hist_a:
    v_cmp_ge_f32_e64 s[46:47], v27, v21
    s_and_b64 vcc, vcc, s[46:47]
    v_cmp_ge_f32_e64 s[46:47], v27, v24
    s_and_b64 s[50:51], s[50:51], s[46:47]

    /* Depth Disocclusion Guard (reversed-Z, tighter 1.22 ratio + cross-check):
     * 1) depth(q_curr) vs depth(p) -> vcc (rejects curr disocclusion -> curr(p))
     * 2) depth(q_prev) vs depth(p) -> s[50:51] (blocks silhouette ghosting!)
     * Where q moves like p (a quarter of Guard A's tolerance) nothing gets uncovered: a camera
     * turn moves a pole and the sky behind it together, so another depth is no reason to reject.
     * With a depth history, 2) is the previous frame's depth, where hidden really means hidden.
     * A fast road comes up to 1.5x closer, which is also a sign in front of a wall. So 1.5x
     * counts for 2) only where the newer side agrees, and 1.1x is needed otherwise. */
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lbidi_no_dep_chk
    s_load_dwordx8 s[20:27], s[0:1], 0x40 glc dlc /* restore T# out after vmcnt(0) + VALU (hazard-free) */
    s_mov_b32 s40, 0x3f9c28f6           /* 1.22 */
    s_mov_b32 s43, 0x399d4952           /* 0.0003 */
    s_cmp_lg_u32 s73, 0
    s_cselect_b32 s40, 1.5, s40
    v_mul_f32 v27, 0.25, v27            /* max(0.75, 0.045 * |d(p)|) */
    v_mul_f32 v28, s40, v15             /* curr_soft: q_curr must not be nearer than p, or the */
    v_add_f32 v28, s43, v28             /* object in front would be stamped onto the background */
    v_cmp_ge_f32_e64 s[46:47], v28, v31
    s_and_b64 s[64:65], s[64:65], s[46:47]
    v_max_f32 v28, v15, v31
    v_min_f32 v22, v15, v31
    v_mul_f32 v29, s40, v22
    v_add_f32 v29, s43, v29
    v_cmp_ge_f32_e64 s[46:47], v29, v28
    v_cmp_ge_f32_e64 s[48:49], v27, v20 /* q_curr moves like p */
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 vcc, vcc, s[46:47]
    v_max_f32 v28, v15, v23
    v_min_f32 v22, v15, v23
    v_mul_f32 v29, s40, v22
    v_add_f32 v29, s43, v29
    v_cmp_ge_f32_e64 s[46:47], v29, v28 /* prev(p+d) same depth layer as p */
    s_and_b64 s[46:47], s[46:47], vcc
    v_min_f32 v22, v15, v23
    v_mul_f32 v22, 0x3f8ccccd, v22      /* 1.1 */
    v_add_f32 v22, s43, v22
    v_cmp_ge_f32_e64 s[48:49], v22, v28
    s_or_b64 s[46:47], s[46:47], s[48:49]
    v_cmp_ge_f32_e64 s[48:49], v27, v24 /* q_prev moves like p */
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 s[50:51], s[50:51], s[46:47]
.Lbidi_no_dep_chk:
    s_lshr_b32 s43, s52, 3              /* top_y = max_y >> 3 */
    s_or_b64  s[46:47], vcc, s[64:65]    /* curr_ok | curr_soft */
    s_or_b64  s[48:49], s[46:47], s[50:51]
    s_cbranch_scc0 .Lstore               /* early out if no lane needs curr_bi or prev_bi */
    s_or_b64  s[46:47], vcc, s[64:65]
    s_cbranch_scc0 .Lbidi_p2b_done       /* only prev_bi needed -> skip curr bilinear */

    /* Guard B: Destination static HUD check |curr(q_curr) - prev(q_curr)| >= thresh;
     * also keeps c00 = curr(xc, yc) in v[24:26] for P2b bilinear below. */
    image_load v[24:26], v[12:13], s[4:11]  dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c00 */
    image_load v[27:29], v[12:13], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* prev(xc,yc) */
    image_load v[6:8], v[2:3], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* prev(p) */
    s_waitcnt vmcnt(0)
    v_sub_f32 v20, v24, v27
    v_sub_f32 v21, v25, v28
    v_sub_f32 v22, v26, v29
    v_add_f32_e64 v20, |v20|, |v21|
    v_add_f32_e64 v20, v20, |v22|
    v_mov_b32 v21, s45                  /* 0.006 global Guard B */
    v_cmp_lt_u32_e64 s[48:49], s53, v13 /* yc > bot_y (bottom 12.5%) */
    v_cmp_lt_f32_e64 s[46:47], 0.5, v25 /* curr(q_curr).g > 0.5 (bright text/UI) */
    s_and_b64 s[48:49], s[48:49], s[46:47]
    v_cmp_gt_u32_e64 s[46:47], s43, v13 /* yc < top_y */
    s_or_b64 s[48:49], s[48:49], s[46:47]
    v_cndmask_b32_e64 v21, v21, s70, s[48:49]
    v_cmp_le_f32_e64 s[46:47], v21, v20
    /* Unchanged, but it looks like what p showed before an object arrived: background, not UI.
     * Without this the object's newest position stays behind as a ghost. */
    v_sub_f32 v6, v24, v6
    v_sub_f32 v7, v25, v7
    v_sub_f32 v8, v26, v8
    v_max3_f32 v6, |v6|, |v7|, |v8|
    v_cmp_gt_f32_e64 s[48:49], s70, v6
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 vcc, vcc, s[46:47]
    s_and_b64 s[64:65], s[64:65], s[46:47] /* never drag UI along */
    s_or_b64  s[46:47], vcc, s[64:65]
    s_cbranch_scc0 .Lbidi_p2b_done

    /* P2b: 4-tap bilinear of curr(q_curr) using c00 in v[24:26], (fxc, fyc) in (v14, v30) -> v[24:26]. */
    v_mov_b32 v0, v12                   /* track warped source (xc, yc) for RCAS/DoF; lanes */
    v_mov_b32 v1, v13                   /* that end up not using it are reset to p below */
    v_add_nc_u32 v6, 1, v12
    v_min_u32 v6, s39, v6               /* xc1 */
    v_mov_b32 v7, v13                   /* yc0 */
    v_mov_b32 v8, v12                   /* xc0 */
    v_add_nc_u32 v9, 1, v13
    v_min_u32 v9, s52, v9               /* yc1 */
    v_mov_b32 v12, v6                   /* xc1 */
    v_mov_b32 v13, v9                   /* yc1 */
    image_load v[27:29], v[6:7],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c10 */
    image_load v[20:22], v[8:9],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c01 */
    s_waitcnt vmcnt(0)

    v_sub_f32 v27, v27, v24
    v_sub_f32 v28, v28, v25
    v_sub_f32 v29, v29, v26
    v_fma_f32 v24, v14, v27, v24        /* top.r */
    v_fma_f32 v25, v14, v28, v25        /* top.g */
    v_fma_f32 v26, v14, v29, v26        /* top.b */

    image_load v[27:29], v[12:13], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* c11 (L0 hit) */
    s_waitcnt vmcnt(0)

    v_sub_f32 v27, v27, v20
    v_sub_f32 v28, v28, v21
    v_sub_f32 v29, v29, v22
    v_fma_f32 v20, v14, v27, v20        /* bot.r */
    v_fma_f32 v21, v14, v28, v21        /* bot.g */
    v_fma_f32 v22, v14, v29, v22        /* bot.b */

    v_sub_f32 v20, v20, v24
    v_sub_f32 v21, v21, v25
    v_sub_f32 v22, v22, v26
    v_fma_f32 v24, v30, v20, v24        /* curr_bi.r */
    v_fma_f32 v25, v30, v21, v25        /* curr_bi.g */
    v_fma_f32 v26, v30, v22, v26        /* curr_bi.b */

.Lbidi_p2b_done:
    /* Guard B on q_prev: block prev_bi blend if (xp, yp) lands on static HUD/prompts/subtitles (#88),
     * while keeping p00 = prev(xp, yp) in v[20:22] for P2a bilinear below. */
    image_load v[20:22], v[10:11], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p00 = prev(xp,yp) */
    image_load v[27:29], v[10:11], s[4:11]  dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* curr(xp,yp) */
    image_load v[12:14], v[2:3],   s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* prev(p) */
    s_waitcnt vmcnt(0)
    v_sub_f32 v6, v27, v20
    v_sub_f32 v7, v28, v21
    v_sub_f32 v8, v29, v22
    v_add_f32_e64 v6, |v6|, |v7|
    v_add_f32_e64 v6, v6, |v8|
    v_mov_b32 v7, s45                   /* 0.006 global Guard B */
    v_cmp_lt_u32_e64 s[48:49], s53, v11 /* yp > bot_y (bottom 12.5%) */
    v_cmp_lt_f32_e64 s[46:47], 0.5, v28 /* curr(q_prev).g > 0.5 (bright text/UI) */
    s_and_b64 s[48:49], s[48:49], s[46:47]
    v_cmp_gt_u32_e64 s[46:47], s43, v11 /* yp < top_y */
    s_or_b64 s[48:49], s[48:49], s[46:47]
    v_cndmask_b32_e64 v7, v7, s70, s[48:49]
    v_cmp_le_f32_e64 s[46:47], v7, v6
    v_sub_f32 v12, v20, v12             /* or background after all, as on the other side */
    v_sub_f32 v13, v21, v13
    v_sub_f32 v14, v22, v14
    v_max3_f32 v12, |v12|, |v13|, |v14|
    v_cmp_gt_f32_e64 s[48:49], s70, v12
    s_or_b64 s[46:47], s[46:47], s[48:49]
    s_and_b64 s[86:87], s[86:87], s[46:47]
    s_and_b64 s[50:51], s[50:51], s[46:47]

    /* P2a: 4-tap bilinear of prev(q_prev) using p00 in v[20:22], (xp, yp) in (v10, v11), (fxp, fyp) in (v4, v5). */
    s_or_b64 s[46:47], s[50:51], s[64:65]
    s_cbranch_scc0 .Lbidi_p2a_done
    v_add_nc_u32 v6, 1, v10
    v_min_u32 v6, s39, v6               /* xp1 */
    v_mov_b32 v7, v11                   /* yp0 */
    v_mov_b32 v8, v10                   /* xp0 */
    v_add_nc_u32 v9, 1, v11
    v_min_u32 v9, s52, v9               /* yp1 */
    v_mov_b32 v12, v6                   /* xp1 */
    v_mov_b32 v13, v9                   /* yp1 */
    image_load v[27:29], v[6:7],   s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p10 */
    s_waitcnt vmcnt(0)

    v_sub_f32 v27, v27, v20
    v_sub_f32 v28, v28, v21
    v_sub_f32 v29, v29, v22
    v_fma_f32 v20, v4, v27, v20         /* top.r */
    v_fma_f32 v21, v4, v28, v21         /* top.g */
    v_fma_f32 v22, v4, v29, v22         /* top.b */

    image_load v[27:29], v[8:9],   s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p01 (L0 hit) */
    s_waitcnt vmcnt(0)
    image_load v[6:8],   v[12:13], s[12:19] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* p11 (L0 hit) */
    s_waitcnt vmcnt(0)

    v_sub_f32 v6, v6, v27
    v_sub_f32 v7, v7, v28
    v_sub_f32 v8, v8, v29
    v_fma_f32 v27, v4, v6, v27          /* bot.r */
    v_fma_f32 v28, v4, v7, v28          /* bot.g */
    v_fma_f32 v29, v4, v8, v29          /* bot.b */

    v_sub_f32 v27, v27, v20
    v_sub_f32 v28, v28, v21
    v_sub_f32 v29, v29, v22
    v_fma_f32 v20, v5, v27, v20         /* prev_bi.r */
    v_fma_f32 v21, v5, v28, v21         /* prev_bi.g */
    v_fma_f32 v22, v5, v29, v22         /* prev_bi.b */

.Lbidi_p2a_done:
    /* Bidirectional color consistency (|prev_bi - curr_bi| <= 0.22):
     * Guard A/B/C + Depth Disocclusion already rejected HUD & silhouette disocclusions
     * (vcc == 0 -> crisp unwarped curr(p)). For geometrically valid pixels (vcc == 1):
     *   - matching color (<= 0.22): 50/50 midpoint 0.5*(prev_bi + curr_bi)
     *   - sharp texture / specular mismatch (> 0.22): clean curr_bi at t=0.5 (zero texture judder!) */
    v_sub_f32 v28, v20, v24
    v_sub_f32 v29, v21, v25
    v_sub_f32 v30, v22, v26
    v_add_f32_e64 v28, |v28|, |v29|
    v_add_f32_e64 v28, v28, |v30|
    /* Depth- and motion-adaptive midpoint threshold (v2.4.0):
     *   - background (depth < 0.022, z > ~6.8 m): 0.13 Smooth 2x / 0.11 Smooth 3x
     *   - foreground (depth >= 0.022, player character & car): 0.09 when calm, tightens to 0.045 at disp >= 12 px
     *     so 30->60 character limbs/hair & fast pans pick crisp single-frame curr_bi without 50/50 double ghosting. */
    v_sub_nc_u32 v29, v0, v2
    v_sub_nc_u32 v30, v2, v0
    v_min_u32 v29, v29, v30             /* |xc - px| */
    v_sub_nc_u32 v6, v1, v3
    v_sub_nc_u32 v7, v3, v1
    v_min_u32 v6, v6, v7                /* |yc - py| */
    v_add_nc_u32 v29, v29, v6           /* disp */
    v_cvt_f32_u32 v29, v29
    v_mul_f32 v29, 0x3ba3d70a, v29
    v_sub_f32 v29, 0x3dd70a3d, v29
    v_max_f32 v29, 0x3d3851ec, v29
    v_min_f32 v29, 0x3db851ec, v29
    v_cmp_gt_f32_e64 s[46:47], s70, v15 /* true if depth(p) < 0.022 (background) */
    s_mov_b32 s43, 0x3e051eb8           /* 0.13 background threshold (Smooth 2x: blocks Frame N-1 character trails) */
    s_mov_b32 s40, 0x3de147ae           /* 0.11 background threshold (Smooth 3x: kills 4/3*d texture ghosting) */
    s_cmp_ge_u32 s41, 2
    s_cselect_b32 s43, s40, s43
    v_mov_b32 v30, s43
    v_cndmask_b32_e64 v29, v29, v30, s[46:47]
    s_bitcmp1_b32 s41, 19
    s_cbranch_scc0 .Lsmooth_threshold
    /* MOTION: smoothly bias disagreeing endpoints toward the newer one.
     * weight = 0.5 + 0.5*smoothstep(0.7*tol, 1.45*tol, L1). */
    v_cndmask_b32_e64 v29, v29, 0.125, s[46:47]
    s_bitcmp1_b32 s41, 21
    s_cselect_b32 s40, 0x3f4ccccd, 1.0
    v_mul_f32 v29, s40, v29
    v_rcp_f32 v31, v29
    v_mul_f32 v31, v31, v28
    s_mov_b32 s40, 0x3faaaaab
    v_fma_f32 v31, s40, v31, 0xbf6eeeef clamp
    v_sub_f32 v29, 1.5, v31
    v_mul_f32 v31, v31, v31
    v_fma_f32 v31, v29, v31, 0.5
    s_mov_b64 s[46:47], vcc
    s_branch .Lmotion_visibility
.Lsmooth_threshold:
    v_cmp_ge_f32_e64 s[46:47], v29, v28
.Lmotion_visibility:
    s_and_b64 s[46:47], s[46:47], vcc      /* both_ok requires curr_ok */
    s_and_b64 s[46:47], s[46:47], s[50:51] /* and prev_ok (same depth layer & non-HUD) */

    /* Reject static-on-screen car shadows over fast-moving road: when pixel p stayed static
     * between prev and curr (diff_p < 0.04), reject both:
     *   1) prev_ok && |prev_bi - curr_bi| > 0.16 (shadow edge away from car body)
     *   2) !prev_ok && |curr_bi - curr(p)| > 0.16 (shadow right behind rear bumper/tires)
     * -> keep crisp curr(p) instead of jittering/ghosting the shadow by +/-d. */
    s_mov_b32 s40, 0x3e23d70a              /* 0.16f shadow-edge color mismatch */
    s_bitcmp1_b32 s41, 20
    s_cselect_b32 s40, 0x3ddd2f1b, s40  /* 0.108 = 1.8 * 0.060 */
    v_cmp_lt_f32_e64 s[48:49], s40, v28    /* |prev_bi - curr_bi| > 0.16f */
    s_and_b64 s[48:49], s[48:49], s[50:51] /* & prev_ok */
    v_sub_f32 v29, v24, v16
    v_sub_f32 v30, v25, v17
    v_sub_f32 v6,  v26, v18
    v_add_f32_e64 v29, |v29|, |v30|
    v_add_f32_e64 v29, v29, |v6|
    v_cmp_lt_f32_e64 s[60:61], s40, v29    /* |curr_bi - curr(p)| > 0.16f */
    s_andn2_b64 s[60:61], s[60:61], s[50:51] /* & !prev_ok */
    s_or_b64 s[48:49], s[48:49], s[60:61]
    s_and_b64 s[48:49], s[48:49], s[58:59] /* & (diff_p < 0.04f) */
    /* Road grain and noise in a shadow pass 0.04. Next to what a warp from outside the shadow
     * would bring in they are still small: hold, or its edge turns into speckles. */
    v_cmp_lt_f32_e64 s[60:61], 0.5, v29
    s_and_b64 s[60:61], s[60:61], s[76:77]
    s_or_b64 s[48:49], s[48:49], s[60:61]
    /* Uncovered areas: an unmoved curr(p) lands in the wrong place while the camera turns.
     *   prev_only: only the older frame shows this spot -> its moved pixel
     *   curr_soft: neither passed -> the newer frame's moved pixel
     * Pixels that are still on screen (UI, car shadow) or held on purpose keep curr(p). */
    s_or_b64 s[66:67], vcc, s[48:49]
    s_or_b64 s[66:67], s[66:67], s[58:59]
    s_andn2_b64 s[68:69], s[50:51], s[66:67] /* prev_only */
    s_or_b64 s[66:67], s[66:67], s[50:51]
    s_andn2_b64 s[64:65], s[64:65], s[66:67] /* curr_soft */
    s_and_b64 s[84:85], s[64:65], s[86:87]   /* fade: neither side is certain, both can be shown */
    s_andn2_b64 vcc, vcc, s[48:49]         /* clear curr_ok -> crisp curr(p) */
    s_andn2_b64 s[46:47], s[46:47], s[48:49] /* clear both_ok too (no 50/50 shadow ghost) */
    s_or_b64 vcc, vcc, s[64:65]            /* use_curr = curr_ok | curr_soft */
    v_cndmask_b32 v0, v2, v0, vcc          /* back to (px, py) for RCAS/DoF where unused */
    v_cndmask_b32 v1, v3, v1, vcc

    /* Weighted temporal blend into v[28:30]: prev_bi + t * (curr_bi - prev_bi) */
    s_bitcmp1_b32 s41, 19
    s_cbranch_scc1 .Lmotion_blend
    s_mov_b32 s40, 0.5
    s_mov_b32 s43, 0x3eaaaaab           /* 1/3 */
    s_cmp_eq_u32 s41, 2
    s_cselect_b32 s40, s43, s40
    s_mov_b32 s43, 0x3f2aaaab           /* 2/3 */
    s_cmp_eq_u32 s41, 3
    s_cselect_b32 s40, s43, s40
    v_mov_b32 v31, s40
.Lmotion_blend:
    v_sub_f32 v28, v24, v20
    v_sub_f32 v29, v25, v21
    v_sub_f32 v30, v26, v22
    v_fma_f32 v28, v31, v28, v20
    v_fma_f32 v29, v31, v29, v21
    v_fma_f32 v30, v31, v30, v22

    /* Clean disocclusion + screen-border fallback:
     *   - use_curr == 0 & prev_ok & (oob_curr | prev_only): clean prev_bi
     *   - use_curr == 0 otherwise (UI / car shadow edge): crisp unwarped curr(p)
     *   - use_curr == 1 & both_ok: weighted blend prev_bi + t*(curr_bi - prev_bi)
     *   - Smooth 3x t=1/3 mismatch with prev_ok: prefer nearer prev_bi (1/3*MV)
     *   - otherwise: clean curr_bi */
    v_cndmask_b32 v16, v16, v24, vcc
    v_cndmask_b32 v17, v17, v25, vcc
    v_cndmask_b32 v18, v18, v26, vcc
    s_and_b64 s[48:49], s[2:3], s[50:51]   /* oob_fb = oob_curr & prev_ok (disjoint from vcc) */
    s_or_b64  s[48:49], s[48:49], s[68:69] /* | prev_only */
    s_cmp_eq_u32 s41, 2
    s_cbranch_scc0 .Lbidi_sel_prev
    s_and_b64 s[60:61], vcc, s[50:51]
    s_or_b64  s[48:49], s[48:49], s[60:61] /* oob_fb | (curr_ok & prev_ok for Smooth 3x t=1/3) */
.Lbidi_sel_prev:
    v_cndmask_b32_e64 v16, v16, v20, s[48:49]
    v_cndmask_b32_e64 v17, v17, v21, s[48:49]
    v_cndmask_b32_e64 v18, v18, v22, s[48:49]
    s_andn2_b64 s[48:49], s[48:49], s[46:47] /* suppress RCAS on prev_bi-only lanes (not both_ok) */
    s_cmp_eq_u32 s78, 0
    s_cbranch_scc1 .Lno_fade
    v_add_f32 v6, v24, v20
    v_add_f32 v7, v25, v21
    v_add_f32 v8, v26, v22
    v_mul_f32 v6, 0.5, v6
    v_mul_f32 v7, 0.5, v7
    v_mul_f32 v8, 0.5, v8
    v_cndmask_b32_e64 v16, v16, v6, s[84:85]
    v_cndmask_b32_e64 v17, v17, v7, s[84:85]
    v_cndmask_b32_e64 v18, v18, v8, s[84:85]
.Lno_fade:
    v_cndmask_b32_e64 v16, v16, v28, s[46:47]
    v_cndmask_b32_e64 v17, v17, v29, s[46:47]
    v_cndmask_b32_e64 v18, v18, v30, s[46:47]
    s_branch .Lstore_post

.Lbidi_static:
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lstore
    s_load_dwordx8 s[20:27], s[0:1], 0x40 glc dlc /* restore T# out when depth loaded */

.Lstore:
    s_mov_b64 s[48:49], 0               /* default: no RCAS lane suppression */
.Lstore_post:
    /* Native PS5 Oberon (gfx1013) Post-Processing Pass (0.000 ms early-out when OFF):
     *   - RCAS / CAS Contrast Adaptive Sharpening (bits[15:8]: 0..100)
     *   - Depth-Based GPU Effects (bits[17:16]: 1 = Foreground-Only RCAS, 2 = Depth Bokeh DoF)
     *   - DoF Focus Plane (bits[31:24]: 0..100, reversed-Z R32_FLOAT) */
    s_load_dword s41, s[0:1], 0xcc glc dlc
    s_waitcnt lgkmcnt(0)
    s_bfe_u32 s45, s41, 0x80008           /* s45 = rcas_sharp (0..100) */
    s_bfe_u32 s43, s41, 0x20010            /* s43 = depth_fx (0=off, 1=fg_rcas, 2=dof) */
    s_or_b32   s40, s45, s43
    s_cbranch_scc0 .Lstore_final

    /* Fetch exact center reversed-Z depth(p) into v15 only if depth_fx != 0 && depth_ok != 0 */
    v_mov_b32 v15, 1.0
    s_cmp_eq_u32 s43, 0
    s_cbranch_scc1 .Lpp_rcas
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lpp_rcas
    s_load_dwordx8 s[12:19], s[0:1], 0xe0 glc dlc /* T# depth (T# prev no longer needed) */
    v_cvt_f32_u32 v4, v2                /* px */
    v_cvt_f32_u32 v5, v3                /* py */
    v_cvt_f32_u32 v6, s36               /* vel_w */
    v_cvt_f32_u32 v7, s37               /* vel_h */
    v_mul_f32 v6, s56, v6               /* vel_w / out_w */
    v_mul_f32 v7, s57, v7               /* vel_h / out_h */
    v_mul_f32 v10, v4, v6
    v_mul_f32 v11, v5, v7
    v_cvt_u32_f32 v10, v10
    v_cvt_u32_f32 v11, v11
    s_waitcnt lgkmcnt(0)
    image_load v15, v[10:11], s[12:19] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)

.Lpp_rcas:
    s_cmp_eq_u32 s45, 0
    s_cbranch_scc1 .Lpp_dof

    /* sharp_w = rcas_sharp * 0.0020f (max 0.20 => 1 + 4*w >= 0.20 > 0, zero ringing) */
    v_cvt_f32_u32 v14, s45
    v_mul_f32 v14, 0x3b03126f, v14
    v_cndmask_b32_e64 v14, v14, 0, s[48:49] /* suppress RCAS on Smooth 3x t=1/3 prev_bi mismatch */

    /* Motion-Aware Clarity (v2.4.0): attenuate RCAS on fast-moving pixels using exact
     * warp displacement disp = |sx - px| + |sy - py| (full clarity <= 4 px, tapers to 0.20 >= 20 px)
     * so fast-moving foliage/fences never shimmer while stable details stay razor sharp.
     * On real-frame pass (bit 18 = 1), compute matching half-frame |dx|+|dy| from T# vel so
     * real & generated frames share identical RCAS sharpness during pans (no 30/40 Hz pulsing). */
    s_bitcmp1_b32 s41, 18
    s_cbranch_scc0 .Lpp_rcas_disp_warp
    s_cmp_eq_u32 s38, 0
    s_cbranch_scc1 .Lpp_rcas_disp_warp
    v_cvt_f32_u32 v4, v2                /* px */
    v_cvt_f32_u32 v5, v3                /* py */
    v_cvt_f32_u32 v6, s36               /* vel_w */
    v_cvt_f32_u32 v7, s37               /* vel_h */
    v_mul_f32 v8, s56, v6               /* vel_w / out_w */
    v_mul_f32 v9, s57, v7               /* vel_h / out_h */
    v_mul_f32 v10, v4, v8
    v_mul_f32 v11, v5, v9
    v_cvt_u32_f32 v10, v10              /* vx */
    v_cvt_u32_f32 v11, v11              /* vy */
    image_load v[8:9], v[10:11], s[28:35] dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc
    v_rcp_f32 v6, v6
    v_rcp_f32 v7, v7
    v_mul_f32 v6, s58, v6               /* half_out_w / vel_w */
    v_mul_f32 v7, s59, v7               /* half_out_h / vel_h */
    s_waitcnt vmcnt(0)
    v_mul_f32 v8, v8, v6                /* dx */
    v_mul_f32 v9, v9, v7                /* dy */
    s_mov_b32 s44, 0x7fffffff
    v_and_b32 v10, s44, v8              /* |dx| */
    v_and_b32 v11, s44, v9              /* |dy| */
    s_mov_b32 s40, 0x44960000           /* 1200.0 px sentinel cutoff */
    v_cmp_nge_f32 vcc, s40, v10         /* true if |dx| > 1200.0 or NaN */
    v_cmp_nge_f32_e64 s[46:47], s40, v11 /* true if |dy| > 1200.0 or NaN */
    s_or_b64 vcc, vcc, s[46:47]
    v_add_f32 v12, v10, v11             /* disp = |dx| + |dy| */
    v_cndmask_b32_e64 v12, v12, 0, vcc  /* sentinels/NaN -> disp = 0.0 */
    s_branch .Lpp_rcas_disp_ready
.Lpp_rcas_disp_warp:
    v_sub_nc_u32 v12, v0, v2
    v_sub_nc_u32 v13, v2, v0
    v_min_u32 v12, v12, v13             /* |sx - px| */
    v_sub_nc_u32 v4, v1, v3
    v_sub_nc_u32 v5, v3, v1
    v_min_u32 v4, v4, v5                /* |sy - py| */
    v_add_nc_u32 v12, v12, v4           /* disp = |sx - px| + |sy - py| */
    v_cvt_f32_u32 v12, v12
.Lpp_rcas_disp_ready:
    v_sub_f32 v12, 0x41c00000, v12             /* 24.0 - disp */
    v_mul_f32 v12, 0x3d4ccccd, v12
    v_max_f32 v12, 0x3e4ccccd, v12
    v_min_f32 v12, 1.0, v12
    v_mul_f32 v14, v14, v12

    /* Depth Mode 1 (Foreground-Only RCAS): ramp mask 0..1 across reversed-Z 0.004..0.0165 */
    s_cmp_eq_u32 s43, 1
    s_cbranch_scc0 .Lpp_rcas_sample
    v_subrev_f32 v13, 0x3b83126f, v15          /* depth - 0.004 */
    v_mul_f32 v13, 0x42a00000, v13
    v_max_f32 v13, 0.0, v13
    v_min_f32 v13, 1.0, v13
    v_mul_f32 v14, v14, v13

.Lpp_rcas_sample:
    /* 4 cardinal neighbor taps around warped source (v0, v1) from T# curr (zero motion artifacts!) */
    v_sub_nc_u32 v4, v0, 1
    v_cmp_lt_u32 vcc, 0, v0
    v_cndmask_b32 v4, 0, v4, vcc        /* x_l = max(sx - 1, 0) */
    v_mov_b32 v5, v1
    v_add_nc_u32 v6, 1, v0
    v_min_u32 v6, s39, v6               /* x_r = min(sx + 1, max_x) */
    v_mov_b32 v7, v1
    v_mov_b32 v8, v0
    v_sub_nc_u32 v9, v1, 1
    v_cmp_lt_u32 vcc, 0, v1
    v_cndmask_b32 v9, 0, v9, vcc        /* y_u = max(sy - 1, 0) */
    v_mov_b32 v10, v0
    v_add_nc_u32 v11, 1, v1
    v_min_u32 v11, s52, v11             /* y_d = min(sy + 1, max_y) */
    image_load v[20:22], v[4:5],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* left  */
    image_load v[23:25], v[6:7],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* right */
    image_load v[26:28], v[8:9],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* up    */
    image_load v[29:31], v[10:11], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc /* down  */
    s_waitcnt vmcnt(0)

    /* AMD FidelityFX RCAS fast luma L = 0.5*g + 0.25*(r+b) */
    s_mov_b32 s40, 0x3e800000           /* 0.25f */
    v_add_f32 v4, v16, v18
    v_mul_f32 v4, s40, v4
    v_fma_f32 v4, 0.5, v17, v4          /* l_e */
    v_add_f32 v5, v20, v22
    v_mul_f32 v5, s40, v5
    v_fma_f32 v5, 0.5, v21, v5          /* l_l */
    v_add_f32 v6, v23, v25
    v_mul_f32 v6, s40, v6
    v_fma_f32 v6, 0.5, v24, v6          /* l_r */
    v_add_f32 v7, v26, v28
    v_mul_f32 v7, s40, v7
    v_fma_f32 v7, 0.5, v27, v7          /* l_u */
    v_add_f32 v8, v29, v31
    v_mul_f32 v8, s40, v8
    v_fma_f32 v8, 0.5, v30, v8          /* l_d */

    /* Contrast-adaptive min/max luma & sqrt(amp) weight */
    v_min_f32 v9, v5, v6
    v_min_f32 v10, v7, v8
    v_min_f32 v9, v9, v10
    v_min_f32 v9, v9, v4                /* mn */
    v_max_f32 v10, v5, v6
    v_max_f32 v11, v7, v8
    v_max_f32 v10, v10, v11
    v_max_f32 v10, v10, v4              /* mx */

    /* RIS-style dual-taper contrast gate (v2.4.0): suppress flat/grain noise (c < 0.025)
     * and taper extreme silhouette edges (c > 0.25..0.65) to eliminate bright halos. */
    v_sub_f32 v12, v10, v9              /* c = mx - mn */
    v_subrev_f32 v13, 0x3ccccccd, v12          /* c - 0.025 */
    v_mul_f32 v13, 0x41a00000, v13
    v_max_f32 v13, 0.0, v13
    v_min_f32 v13, 1.0, v13             /* gate_lo */
    v_mul_f32 v14, v14, v13
    v_sub_f32 v13, 0x3f266666, v12             /* 0.65 - c */
    v_mul_f32 v13, 0x40200000, v13
    s_mov_b32 s40, 0x3e800000           /* 0.25f floor */
    v_max_f32 v13, s40, v13
    v_min_f32 v13, 1.0, v13             /* gate_hi */
    v_mul_f32 v14, v14, v13

    v_sub_f32 v11, 1.0, v10             /* 1.0 - mx */
    v_min_f32 v11, v9, v11              /* min(mn, 1 - mx) */
    v_max_f32 v11, 0.0, v11
    v_max_f32 v10, 0x3b83126f, v10
    v_rcp_f32 v10, v10
    v_mul_f32 v11, v11, v10
    v_min_f32 v11, 1.0, v11
    v_sqrt_f32 v11, v11                 /* sqrt(amp) */
    v_mul_f32 v14, v14, v11
    v_sub_f32 v14, 0.0, v14             /* w = -sharp_w * sqrt(amp) in [-0.20, 0.0] */

    /* Sum 4 neighbors into v[20:22] and normalize (e + w*sum) / (1 + 4*w) */
    v_add_f32 v20, v20, v23
    v_add_f32 v21, v21, v24
    v_add_f32 v22, v22, v25
    v_add_f32 v26, v26, v29
    v_add_f32 v27, v27, v30
    v_add_f32 v28, v28, v31
    v_add_f32 v20, v20, v26
    v_add_f32 v21, v21, v27
    v_add_f32 v22, v22, v28

    v_fma_f32 v12, 4.0, v14, 1.0        /* 1.0 + 4.0 * w */
    v_rcp_f32 v12, v12                  /* inv_norm */
    v_fma_f32 v16, v14, v20, v16
    v_fma_f32 v17, v14, v21, v17
    v_fma_f32 v18, v14, v22, v18
    v_mul_f32 v16, v16, v12
    v_mul_f32 v17, v17, v12
    v_mul_f32 v18, v18, v12
    v_max_f32 v16, 0.0, v16
    v_min_f32 v16, 1.0, v16
    v_max_f32 v17, 0.0, v17
    v_min_f32 v17, 1.0, v17
    v_max_f32 v18, 0.0, v18
    v_min_f32 v18, 1.0, v18

.Lpp_dof:
    /* Depth Mode 2: Cinematic Photo-Mode Background Bokeh / DoF (reversed-Z) */
    s_cmp_eq_u32 s43, 2
    s_cbranch_scc0 .Lstore_final
    s_cmp_eq_u32 s42, 0
    s_cbranch_scc1 .Lstore_final

    /* focus_z = 0.004 + 0.0006 * dof_focus (0..100 -> 0.004..0.064) */
    s_lshr_b32 s40, s41, 24
    v_cvt_f32_u32 v14, s40
    v_mul_f32 v14, 0x3a1d4952, v14
    v_add_f32 v14, 0x3b83126f, v14             /* v14 = focus_z */

    /* coc = clamp((focus_z - depth) / focus_z, 0.0, 1.0) */
    v_sub_f32 v13, v14, v15
    v_max_f32 v13, 0.0, v13
    v_rcp_f32 v14, v14
    v_mul_f32 v13, v13, v14
    v_min_f32 v13, 1.0, v13

    /* Skip bokeh texture fetches if entire Wave64 is in focus (coc <= 0.02) */
    v_cmp_lt_f32 vcc, 0x3ca3d70a, v13
    s_cbranch_vccz .Lstore_final

    /* Bokeh radius r = u32(1.0 + 4.0 * coc) in [1..5] px; 4 diagonal taps around warped (v0, v1) */
    v_fma_f32 v12, 4.0, v13, 1.0
    v_cvt_u32_f32 v14, v12
    v_sub_nc_u32 v4, v0, v14
    v_cmp_ge_u32 vcc, v0, v14
    v_cndmask_b32 v4, 0, v4, vcc        /* x_l = max(sx - r, 0) */
    v_add_nc_u32 v6, v0, v14
    v_min_u32 v6, s39, v6               /* x_r = min(sx + r, max_x) */
    v_sub_nc_u32 v5, v1, v14
    v_cmp_ge_u32 vcc, v1, v14
    v_cndmask_b32 v5, 0, v5, vcc        /* y_u = max(sy - r, 0) */
    v_add_nc_u32 v9, v1, v14
    v_min_u32 v9, s52, v9               /* y_d = min(sy + r, max_y) */
    v_mov_b32 v7, v5                    /* (x_r, y_u) */
    v_mov_b32 v8, v4                    /* (x_l, y_d) */
    v_mov_b32 v10, v6                   /* (x_r, y_d) */
    v_mov_b32 v11, v9
    image_load v[20:22], v[4:5],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    image_load v[23:25], v[6:7],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    image_load v[26:28], v[8:9],   s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    image_load v[29:31], v[10:11], s[4:11] dmask:0x7 dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)

    v_add_f32 v20, v20, v23
    v_add_f32 v21, v21, v24
    v_add_f32 v22, v22, v25
    v_add_f32 v26, v26, v29
    v_add_f32 v27, v27, v30
    v_add_f32 v28, v28, v31
    v_add_f32 v20, v20, v26
    v_add_f32 v21, v21, v27
    v_add_f32 v22, v22, v28
    s_mov_b32 s40, 0x3e800000           /* 0.25f */
    v_mul_f32 v20, s40, v20
    v_mul_f32 v21, s40, v21
    v_mul_f32 v22, s40, v22

    /* Blend out = lerp(out, avg4, coc * 0.85f) */
    v_mul_f32 v13, 0x3f59999a, v13
    v_sub_f32 v20, v20, v16
    v_sub_f32 v21, v21, v17
    v_sub_f32 v22, v22, v18
    v_fma_f32 v16, v13, v20, v16
    v_fma_f32 v17, v13, v21, v17
    v_fma_f32 v18, v13, v22, v18

.Lstore_final:
    s_waitcnt lgkmcnt(0)
    image_store v[16:19], v[2:3], s[20:27] dmask:0xf dim:SQ_RSRC_IMG_2D glc slc
    s_endpgm

/* ---- Extra passes for data-only mode, run before the main one on the motion grid ---- */

/* Empties the splat buffer. */
.org 0x1c00                          /* FG_CLEAR_PGM */
fg_clear_main:
    s_load_dword s72, s[0:1], 0xd8 glc dlc
    s_load_dword s41, s[0:1], 0xcc glc dlc
    s_load_dwordx2 s[36:37], s[0:1], 0x80 glc dlc
    s_waitcnt lgkmcnt(0)
    s_cmp_eq_u32 s72, 0
    s_cbranch_scc1 .Lclear_end
    s_bitcmp1_b32 s41, 22
    s_cbranch_scc0 .Lclear_end
    s_lshl_b32 s2, s2, 3
    s_lshl_b32 s3, s3, 3
    v_add_nc_u32 v2, s2, v0
    v_add_nc_u32 v3, s3, v1
    s_and_b32 s74, s72, 0x7fffff
    s_add_u32 s74, s74, 0x1000000
    v_cmp_gt_u32_e64 s[46:47], s36, v2
    v_cmp_gt_u32_e64 s[48:49], s37, v3
    s_and_b64 s[46:47], s[46:47], s[48:49]
    v_mad_u32_u24 v4, v3, s36, v2
    v_lshl_add_u32 v4, v4, 2, s74
    v_mov_b32 v5, 0
    s_and_saveexec_b64 s[48:49], s[46:47]
    s_cbranch_execz .Lclear_end
    global_store_dword v4, v5, s[0:1]
    s_waitcnt_vscnt null, 0             /* the next pass must find it in memory */
.Lclear_end:
    s_endpgm

/* Every texel of frame N moves itself half a frame back and signs in where it lands. The four
 * texels around the exact spot all get it, so a surface that grows does not tear open.
 * Entry: depth as half float << 17 | (x - target x + 256) << 8 | (y - target y + 128), so the
 * largest value is the nearest surface. Farther than 255 x 127 texels does not fit: left out. */
.org 0x1d00                          /* FG_CARRY_PGM */
fg_carry_main:
    s_load_dword s72, s[0:1], 0xd8 glc dlc
    s_load_dword s41, s[0:1], 0xcc glc dlc
    s_load_dwordx2 s[36:37], s[0:1], 0x80 glc dlc
    s_load_dwordx8 s[8:15], s[0:1], 0x60 glc dlc
    s_load_dwordx8 s[16:23], s[0:1], 0xe0 glc dlc
    s_waitcnt lgkmcnt(0)
    s_cmp_eq_u32 s72, 0
    s_cbranch_scc1 .Lcarry_end
    s_bitcmp1_b32 s41, 22
    s_cbranch_scc0 .Lcarry_end
    s_lshl_b32 s2, s2, 3
    s_lshl_b32 s3, s3, 3
    v_add_nc_u32 v2, s2, v0
    v_add_nc_u32 v3, s3, v1
    s_and_b32 s74, s72, 0x7fffff
    s_add_u32 s74, s74, 0x1000000
    v_cmp_gt_u32_e64 s[24:25], s36, v2
    v_cmp_gt_u32_e64 s[26:27], s37, v3
    s_and_b64 s[24:25], s[24:25], s[26:27]
    image_load v[4:5], v[2:3], s[8:15]  dmask:0x3 dim:SQ_RSRC_IMG_2D glc dlc
    image_load v6,     v[2:3], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D glc dlc
    s_waitcnt vmcnt(0)
    v_mul_f32 v4, 0.5, v4
    v_mul_f32 v5, 0.5, v5
    s_mov_b32 s40, 0x44480000           /* 800 texels: sentinel or NaN -> no motion */
    v_cmp_nge_f32_e64 s[28:29], s40, |v4|
    v_cmp_nge_f32_e64 s[30:31], s40, |v5|
    s_or_b64 s[28:29], s[28:29], s[30:31]
    v_cndmask_b32_e64 v4, v4, 0, s[28:29]
    v_cndmask_b32_e64 v5, v5, 0, s[28:29]
    v_cvt_f32_u32 v7, v2
    v_cvt_f32_u32 v8, v3
    v_add_f32 v4, v7, v4                /* exact target */
    v_add_f32 v5, v8, v5
    v_add_f32 v7, 0x3f7ae148, v4              /* a second texel only if it really reaches it */
    v_add_f32 v8, 0x3f7ae148, v5
    v_floor_f32 v4, v4
    v_floor_f32 v5, v5
    v_floor_f32 v7, v7
    v_floor_f32 v8, v8
    v_cvt_i32_f32 v4, v4                /* x0 */
    v_cvt_i32_f32 v5, v5                /* y0 */
    v_cvt_i32_f32 v7, v7                /* x1 */
    v_cvt_i32_f32 v8, v8                /* y1 */
    v_sub_nc_u32 v9, v2, v4
    v_sub_nc_u32 v10, v2, v7
    v_sub_nc_u32 v11, v3, v5
    v_sub_nc_u32 v12, v3, v8
    v_add_nc_u32 v9, 0x100, v9
    v_add_nc_u32 v10, 0x100, v10
    v_add_nc_u32 v11, 0x80, v11
    v_add_nc_u32 v12, 0x80, v12
    v_cmp_gt_u32_e64 s[28:29], s36, v4  /* x0 usable: on the grid and in range */
    v_cmp_gt_u32_e64 s[30:31], 0x200, v9
    s_and_b64 s[28:29], s[28:29], s[30:31]
    v_cmp_gt_u32_e64 s[32:33], s36, v7  /* x1 */
    v_cmp_gt_u32_e64 s[30:31], 0x200, v10
    s_and_b64 s[32:33], s[32:33], s[30:31]
    v_cmp_gt_u32_e64 s[34:35], s37, v5  /* y0 */
    v_cmp_gt_u32_e64 s[30:31], 0x100, v11
    s_and_b64 s[34:35], s[34:35], s[30:31]
    v_cmp_gt_u32_e64 s[42:43], s37, v8  /* y1 */
    v_cmp_gt_u32_e64 s[30:31], 0x100, v12
    s_and_b64 s[42:43], s[42:43], s[30:31]
    s_and_b64 s[34:35], s[34:35], s[24:25]
    s_and_b64 s[42:43], s[42:43], s[24:25]
    v_lshlrev_b32 v9, 8, v9
    v_lshlrev_b32 v10, 8, v10
    v_cvt_f16_f32 v6, v6
    v_lshlrev_b32 v6, 17, v6
    v_or3_b32 v13, v6, v9, v11          /* x0 y0 */
    v_or3_b32 v14, v6, v10, v11         /* x1 y0 */
    v_or3_b32 v15, v6, v9, v12          /* x0 y1 */
    v_or3_b32 v16, v6, v10, v12         /* x1 y1 */
    v_mad_u32_u24 v17, v5, s36, v4
    v_mad_u32_u24 v18, v5, s36, v7
    v_mad_u32_u24 v19, v8, s36, v4
    v_mad_u32_u24 v20, v8, s36, v7
    v_lshl_add_u32 v17, v17, 2, s74
    v_lshl_add_u32 v18, v18, 2, s74
    v_lshl_add_u32 v19, v19, 2, s74
    v_lshl_add_u32 v20, v20, 2, s74
    s_and_b64 exec, s[28:29], s[34:35]
    global_atomic_umax v17, v13, s[0:1]
    s_waitcnt_vscnt null, 0             /* before changing EXEC (gfx1013 VMEM->SALU hazard) */
    s_and_b64 exec, s[32:33], s[34:35]
    global_atomic_umax v18, v14, s[0:1]
    s_waitcnt_vscnt null, 0
    s_and_b64 exec, s[28:29], s[42:43]
    global_atomic_umax v19, v15, s[0:1]
    s_waitcnt_vscnt null, 0
    s_and_b64 exec, s[32:33], s[42:43]
    global_atomic_umax v20, v16, s[0:1]
    s_waitcnt_vscnt null, 0             /* the blend must find it in memory */
.Lcarry_end:
    s_endpgm
