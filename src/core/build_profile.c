/* build_profile.c -- Verified GTA VI build profiles (01.000-01.002 & 01.003.001). */
#include "build_profile.h"
#include "patch_data.h"

static const struct vt_build_profile g_profiles[] = {
    /* Profile 0: PPSA38500 / PPSA01547 / PPSA29660 v01.000.000 - v01.002.002 */
    {
        .name = VT_PROFILE_NAME,
        .intro_logo_rva = 0x04477f50u, /* 01.002.001 */
        .exact_ctx = 1,

        .site1_rva = SITE1_RVA,
        .site2_rva = SITE2_RVA,
        .timestep_rva = TIMESTEP_RVA,
        .timestep2_rva = TIMESTEP2_RVA,
        .taa2u_rva = TAA2U_RVA,
        .pssr_rva = PSSR_RVA,
        .hz1_a_rva = HZ1_A_RVA, .hz1_b_rva = HZ1_B_RVA, .hz1_c_rva = HZ1_C_RVA,
        .hz2_a_rva = HZ2_A_RVA, .hz2_b_rva = HZ2_B_RVA, .hz2_c_rva = HZ2_C_RVA,
        .hz3_a_rva = HZ3_A_RVA, .hz3_b_rva = HZ3_B_RVA, .hz3_c_rva = HZ3_C_RVA,
        .out_w_rva = OUT_W_RVA, .out_h1_rva = OUT_H1_RVA, .out_h2_rva = OUT_H2_RVA,
        .pro_rt_half_rva = {
            PRO_RT_HALF_RVA, PRO_RT_HALF2_RVA, PRO_RT_HALF3_RVA, PRO_RT_HALF4_RVA
        },
        .pro_taa2u_rva = PRO_TAA2U_RVA,
        .low_shadows_rva = LOW_SHADOWS_RVA,
        .low_shadows2_rva = LOW_SHADOWS2_RVA,
        .rt_dyn_shadows_rva = RT_DYN_SHADOWS_RVA,
        .rt_lod_shadows_rva = RT_LOD_SHADOWS_RVA,
        .low_reflections_rva = LOW_REFLECTIONS_RVA,
        .low_vol1_rva = LOW_VOL1_RVA,
        .low_vol2_rva = LOW_VOL2_RVA,
        .lod_scale_rva = LOD_SCALE_RVA,
        .low_bvh_rva = LOW_BVH_RVA,
        .motion_blur1_rva = MOTION_BLUR1_RVA,
        .motion_blur2_rva = MOTION_BLUR2_RVA,
        .close_fix_rva = CLOSE_FIX_RVA,

        .pool_rvas = {
            0x00c7a3e1u, 0x00c7a627u, 0x0148f3b7u, 0x064a230eu, 0x067a2cf2u,
            0x08480de4u, 0x084811d7u, 0x085443a4u, 0x08b032ecu, 0x08b03968u
        },
        .heap_pages_rva = HEAP_PAGES_RVA,
        .base_heap_pages_rva = BASE_HEAP_PAGES_RVA,
        .heap_size_g_rva = HEAP_SIZE_G_RVA,
        .lea1_rva = LEA1_RVA,
        .lea2_rva = LEA2_RVA,
        .lea1_orig_disp = 0x0a5c23cbu,
        .lea2_orig_disp = 0x05ea0e66u,
        .heap2_rva = HEAP2_RVA,
        .base_heap2_rva = BASE_HEAP2_RVA,
        .new_array_rva = NEW_ARRAY_RVA,
        .new_array_end_rva = NEW_ARRAY_END_RVA,

        .g_target_frametime_us_rva = G_TARGET_FRAMETIME_US_RVA,
        .g_requested_framelock_rva = G_REQUESTED_FRAMELOCK_RVA,
        .g_applied_framelock_rva = G_APPLIED_FRAMELOCK_RVA,
        .g_min_frame_sec_rva = G_MIN_FRAME_SEC_RVA,
        .g_target_frame_sec_rva = G_TARGET_FRAME_SEC_RVA,
        .g_motion_blur_rva = G_MOTION_BLUR_RVA,
        .g_lod_scale_rva = G_LOD_SCALE_RVA,
        .fwtimer_sys_rva = 0x0e76ac80u,
        .fwtimer_sys_hint_rva = 0x0e76ac80u,
        .settings_mgr_ptr_rva = 0x0e76f510u,
        .settings_mgr_hint_rva = 0x0e76f510u,
        .fg_weather_state_rva = (uint32_t)FG_WEATHER_STATE_RVA,

        .wfix_classic1_rva = 0x014e7421u,
        .wfix_classic2_rva = 0x014e749fu,
        .wfix_classic1_disp = 0x0c2afc63u,

        .taa2u_exec_rva = TAA2U_EXEC_RVA,
        .pssr_exec_rva = PSSR_EXEC_RVA,
        .taa2u_exec_vtable_rva = TAA2U_EXEC_VTABLE_RVA,
        .pssr_exec_vtable_rva = PSSR_EXEC_VTABLE_RVA,

        .text_max_rva = VT_TEXT_MAX_RVA,
        .fg_rt_cave_min_rva = FG_RT_CAVE_MIN_RVA,
        .fg_pass2_end_rva = 0x08f6b3b0u,
        .tc_cave_rva = VT_TC_CAVE_RVA,
        .cam_fov_cave_rva = VT_CAM_FOV_CAVE_RVA,
        .cam_asp_cave_rva = VT_CAM_ASP_CAVE_RVA,
        .force120_cave_rva = FORCE120_CAVE_RVA,
        .force120_cave_end = FORCE120_CAVE_END,
        .pause120_cave_rva = PAUSE120_CAVE_RVA,
        .pad_cave_rva = PAD_CAVE_RVA,

        .vt_tc_shm_rva = VT_TC_SHM_RVA,
        .vt_cam_shm_rva = VT_CAM_SHM_RVA,
        .vt_pad_btn_rva = VT_PAD_BTN_RVA,
        .force120_status_rva = FORCE120_STATUS_RVA,
        .fg_rt_ctx_rva = FG_RT_CTX_RVA,
        .lfc_rt_ctx_rva = LFC_RT_CTX_RVA,

        .force120_sym_rva = FORCE120_SYM_RVA,
        .vt_drs_scale_rva = VT_DRS_SCALE_RVA,
        .fg_rt_ctrl_rva = FG_RT_CTRL_RVA,
        .fg_rt_syms_rva = FG_RT_SYMS_RVA,

        .got_start_rva = FORCE120_GOT_START,
        .got_end_rva = FORCE120_GOT_END,
        .force120_got_rva = FORCE120_GOT_RVA,
        .vo_reg_bufs2_got_rva = VO_REG_BUFS2_GOT_RVA,
        .vo_submit_flip_got_rva = VO_SUBMIT_FLIP_GOT_RVA,
        .vo_get_flip_status_got_rva = VO_GET_FLIP_STATUS_GOT_RVA,
        .vo_set_flip_rate_got_rva = VO_SET_FLIP_RATE_GOT_RVA,
        .agc_submit_dcb_got_rva = AGC_SUBMIT_DCB_GOT_RVA,
        .agc_compute_got_rva = AGC_COMPUTE_GOT_RVA,

        .vt_tc_hook_rva = VT_TC_HOOK_RVA,
        .vt_tc_canary_rva = 0x0a3e9fa8u,
        .vt_tc_update_rva = VT_TC_UPDATE_RVA,
        .vt_tc_render_rva = VT_TC_RENDER_RVA,
        .vt_tc_var_count = 1407u,
        .vt_tc_idx_mode = 0u,

        .vt_cam_fov_rva = VT_CAM_FOV_RVA,
        .vt_cam_asp_rva = VT_CAM_ASP_RVA,
        .vt_cam_asp_stack_disp = -0xee0,
        .vt_cam_fov_reg_modrm = 0x86u,

        .has_heap_patch = 1u,
        .has_fg_runtime = 1u,
        .has_weather_classic = 1u,
        .has_camera_hooks = 1u,
        .has_sky_fix = 1u,
        .has_antidowngrade = 1u,
    },

    /* Profile 1: PPSA01547 v01.003.001 (#107, verified directly against decrypted eboot.bin)
     *   PH0 .text:       0x00000000..0x08ec92cc (tail cave 0x08ec9300..0x08ecc000)
     *   PH3/PH4 RELRO:   0x09e28000..0x0a34c000 (PROT_READ after ld-elf; zero tail 0x0a349b50..0x0a34c000)
     *   PH7 RW .bss:     0x0a34c000..0x0e6e1da8 (zero-xref unused region 0x0da24000..0x0dba3d94)
     *   DT_PLTGOT:       0x0a346108, .rela.plt: 0x0a346120..0x0a3477f0 */
    {
        .name = "01.003.001",
        .intro_logo_rva = 0x0432c7a0u,
        .exact_ctx = 0,

        .site1_rva = 0x03d1dd04u,
        .site2_rva = 0x03fc24f1u,
        .timestep_rva = 0x03d1dd80u,
        .timestep2_rva = 0x0409e2a1u,
        .taa2u_rva = 0x061f98e0u,
        .pssr_rva = 0x061f56e5u,
        .hz1_a_rva = 0x043581aeu, .hz1_b_rva = 0x043581c8u, .hz1_c_rva = 0x043581bcu,
        .hz2_a_rva = 0x084915ceu, .hz2_b_rva = 0x084915e8u, .hz2_c_rva = 0x084915dcu,
        .hz3_a_rva = 0x0849703cu, .hz3_b_rva = 0x08497057u, .hz3_c_rva = 0x0849704bu,
        .out_w_rva = 0x03d1dc67u, .out_h1_rva = 0x03d1dc7cu, .out_h2_rva = 0x03d1dc8au,
        .pro_rt_half_rva = {
            0x06235d24u, 0x0620e6ffu, 0x0621e228u, 0x028821c3u
        },
        .pro_taa2u_rva = 0x0299b0d9u,
        .low_shadows_rva = 0x03d1e2d8u,
        .low_shadows2_rva = 0x03d1e211u,
        .rt_dyn_shadows_rva = 0x02238f88u,
        .rt_lod_shadows_rva = 0x02eaba7du,
        .low_reflections_rva = 0x03d1ddc4u,
        .low_vol1_rva = 0x03d1e06cu,
        .low_vol2_rva = 0x03d1e078u,
        .lod_scale_rva = 0x03d1ddfau,
        .low_bvh_rva = 0x03d1e310u,
        .motion_blur1_rva = 0x03f53ac2u,
        .motion_blur2_rva = 0x063d20f6u,
        .close_fix_rva = 0u,

        /* Verified 10 main pool 0x185c00000 immediate sites & Pro/Base transient heap sites */
        .pool_rvas = {
            0x00806e3bu, 0x00c41dd8u, 0x00c42009u, 0x063b8558u, 0x066c1db2u,
            0x083f7794u, 0x083f7b84u, 0x084b84b4u, 0x08a6d8ccu, 0x08a6df48u
        },
        .heap_pages_rva = 0x03c977c1u,
        .base_heap_pages_rva = 0x03c977c6u,
        .heap_size_g_rva = 0x0e2ee5a0u,
        .lea1_rva = 0x03c977ceu,
        .lea2_rva = 0x084a5a23u,
        .lea1_orig_disp = 0x0a656dfbu,
        .lea2_orig_disp = 0x05e48ba6u,
        .heap2_rva = 0x09cc4698u,
        .base_heap2_rva = 0x09cc4648u,
        .new_array_rva = 0x0da2c000u,
        .new_array_end_rva = 0x0dba2000u,

        .g_target_frametime_us_rva = 0x0e2da8a0u,
        .g_requested_framelock_rva = 0x0e6d8228u,
        .g_applied_framelock_rva = 0x0e2db954u,
        .g_min_frame_sec_rva = 0x0ab01fdcu,
        .g_target_frame_sec_rva = 0x0ab01fe0u,
        .g_motion_blur_rva = 0x0c546a5cu,
        .g_lod_scale_rva = 0x0d6b2348u,
        .fwtimer_sys_rva = 0x0e6873b0u,
        .fwtimer_sys_hint_rva = 0x0e6873b0u,
        .settings_mgr_ptr_rva = 0x0e68bc40u,
        .settings_mgr_hint_rva = 0x0e68bc40u,
        .fg_weather_state_rva = 0x0d6b2750u,

        .wfix_classic1_rva = 0x014b8b01u,
        .wfix_classic2_rva = 0x014b8b7fu,
        .wfix_classic1_disp = 0x0c1f9fc3u,

        /* Real .data.rel.ro (PH3) vtable slots from DT_RELA r_offset */
        .taa2u_exec_rva = 0x061f9980u,
        .pssr_exec_rva = 0x061f5780u,
        .taa2u_exec_vtable_rva = 0x0a2a8638u,
        .pssr_exec_vtable_rva = 0x0a2a8598u,

        .text_max_rva = 0x08ec92ccu,
        .fg_rt_cave_min_rva = 0x08ec9300u,
        .fg_pass2_end_rva = 0x08ecb3b0u,
        .tc_cave_rva = 0x08ecb400u,
        .cam_fov_cave_rva = 0x08ecb4b0u,
        .cam_asp_cave_rva = 0x08ecb4e0u,
        .force120_cave_rva = 0x08ecb500u,
        .force120_cave_end = 0x08ecb700u,
        .pause120_cave_rva = 0x08ecb5c0u,
        .pad_cave_rva = 0x08ecb600u,

        /* Game-writable scratch in zero-xref PH7 RW .bss (0x0dba2680..0x0dba3180,
         * strictly after new_array_end_rva 0x0dba2000 and 3 KB before first live var 0x0dba3d94).
         * Exact internal deltas match 01.002 so one FG_RUNTIME_BLOB serves both builds:
         *   g_target_frametime_us_rva - fg_rt_ctx_rva == 0x00737920
         *   fg_rt_ctx_rva - force120_status_rva       == 0x00000300
         *   fg_rt_ctx_rva - vt_pad_btn_rva            == 0x000005f0 */
        .vt_tc_shm_rva = 0x0dba2680u,
        .vt_cam_shm_rva = 0x0dba2980u,
        .vt_pad_btn_rva = 0x0dba2990u,
        .force120_status_rva = 0x0dba2c80u,
        .fg_rt_ctx_rva = 0x0dba2f80u,
        .lfc_rt_ctx_rva = 0x0dba3080u,

        /* Host-written / game-read-only tables in zeroed PH3 RELRO tail (0x0a349ba0..0x0a34b5a0) */
        .force120_sym_rva = 0x0a349ba0u,
        .vt_drs_scale_rva = 0x0a349bc0u,
        .fg_rt_ctrl_rva = 0x0a349bd0u,
        .fg_rt_syms_rva = 0x0a349be0u,

        /* Verified DT_JMPREL GOT slots for VideoOut & libSceAgcDriver */
        .got_start_rva = 0x0a346000u,
        .got_end_rva = 0x0a348000u,
        .force120_got_rva = 0x0a346af8u,
        .vo_reg_bufs2_got_rva = 0x0a346b20u,
        .vo_submit_flip_got_rva = 0x0a346b68u,
        .vo_get_flip_status_got_rva = 0x0a346b70u,
        .vo_set_flip_rate_got_rva = 0x0a346bb0u,
        .agc_submit_dcb_got_rva = 0x0a347578u,
        .agc_compute_got_rva = 0x0a347580u,

        /* Verified PostFX Timecycle double-buffer bases (stride +0x1700, 1411 vars, +4/+5 shift) */
        .vt_tc_hook_rva = 0x063ca188u,
        .vt_tc_canary_rva = 0x0a346098u,
        .vt_tc_update_rva = 0x0d6b4fe0u,
        .vt_tc_render_rva = 0x0d6b66e0u,
        .vt_tc_var_count = 1411u,
        .vt_tc_idx_mode = 1u,

        /* Verified Camera FOV & Ultrawide Aspect hooks ([rbp-0xef0] & [r13+0x6e8]) */
        .vt_cam_fov_rva = 0x0097c0abu,
        .vt_cam_asp_rva = 0x0097c07cu,
        .vt_cam_asp_stack_disp = -0xef0,
        .vt_cam_fov_reg_modrm = 0x85u,

        .has_heap_patch = 1u,
        .has_fg_runtime = 1u,
        .has_weather_classic = 1u,
        .has_camera_hooks = 1u,
        .has_sky_fix = 1u,
        .has_antidowngrade = 1u,
    },
};

static const struct vt_build_profile *g_active_profile = &g_profiles[0];

const struct vt_build_profile *vt_profile_get(void) {
    return g_active_profile;
}

void vt_profile_set(const struct vt_build_profile *p) {
    g_active_profile = p ? p : &g_profiles[0];
}

size_t vt_profile_count(void) {
    return sizeof(g_profiles) / sizeof(g_profiles[0]);
}

const struct vt_build_profile *vt_profile_by_index(size_t idx) {
    if (idx >= vt_profile_count())
        return NULL;
    return &g_profiles[idx];
}
