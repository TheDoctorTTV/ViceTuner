/* vt_bridge.c -- ViceTuner live modules & HTTP Web UI bridge. */
#include "data_fg.h"
#include "offsets.h"
#include "build_profile.h"
#include "vt_bridge.h"

#include "vt_antidowngrade.h"
#include "vt_camera.h"
#include "vt_mediatile.h"
#include "vt_timecycle.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "lfc_runtime.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static struct vt_bridge_io g_io;
static struct vt_state     g_st;
static int                 g_srv_fd = -1;
static unsigned long       g_last_poll_ms = 0;
static unsigned long       g_rebind_due_ms = 0;
static unsigned long       g_last_fps_ms = 0;
static unsigned long       g_last_temp_ms = 0;
static unsigned long       g_last_vrr_ms = 0;
static uint64_t            g_last_fc = 0;
static uint32_t            g_last_exec_cnt = 0;
static int                 g_low_streak = 0;
static int                 g_high_streak = 0;
static int                 g_drs_low_streak = 0;
static int                 g_drs_high_streak = 0;
static int                 g_drs_manual_lock = 0;
static int                 g_pause_120_active = 0;
static int                 g_minigame_30_active = 0;
static uint32_t            g_pad_combo_held = 0;
static int                 g_pad_shortcut_hooked = 0;
static unsigned long       g_last_shortcut_ms = 0;
static unsigned long       g_last_xom_ms = 0;
static uint32_t            g_xom_last_logged_us = 0;
static uint8_t             g_xom_last_logged_lock = 0xffu;
static int                 g_xom_lod_owned = 0;
static uint32_t            g_xom_last_logged_lod = 0u;
static uint32_t            g_xom_fwtimer_rva = 0u;
static uint32_t            g_xom_cand_rva = 0u;
static uint32_t            g_xom_cand_fc = 0u;
static uint32_t            g_xom_cand_ms = 0u;
static uint32_t            g_xom_last_fc = 0u;
static unsigned long       g_xom_scan_ms = 0;
static uint32_t            g_xom_scan_lo = 0u;
static uint32_t            g_xom_scan_hi = 0u;
static int                 g_xom_scan_bounds_set = 0;
struct xom_gfx_stock {
    uint32_t shad, fsr, gi, refl, bvh, soft, vol_l, vol_r;
    uint8_t  rt_lod_shad, rt_shad;
};
struct xom_gfx_cfg_snap {
    uint32_t low_shadows, low_reflections, low_volumetric, low_bvh, pro_rt_half, res_pct;
};
static uint32_t            g_xom_gfx_ptr_rva = 0u;
static uint64_t            g_xom_gfx_mgr_va = 0ull;
static struct xom_gfx_stock g_xom_gfx_stock;
static struct xom_gfx_cfg_snap g_xom_last_gfx_cfg;
static unsigned long       g_xom_gfx_scan_ms = 0;
static int                 g_xom_gfx_dirty = 0;
static int                 g_xom_gfx_owned = 0;
static int                 g_xom_res_live = 0;
static int                 g_xom_gfx_reapply_check = 0;
static int                 g_cfg_save_dirty = 0;
static unsigned long       g_cfg_save_due_ms = 0;
static int                 g_sky_fix_owned = 0;
static int                 g_lod_lock_owned = 0;
static int                 g_quality_lock_owned = 0;

/* DualSense L1 (0x0400) + R1 (0x0800) + D-Pad / R3 (0x0004); require L2 (0x0100) & R2 (0x0200) released */
#define VT_PAD_L1_R1_MASK      0x00000c00u
#define VT_PAD_SHOULDER_MASK   0x00000f00u
#define VT_PAD_R3              0x00000004u
#define VT_PAD_DPAD_UP         0x00000010u
#define VT_PAD_DPAD_RIGHT      0x00000020u
#define VT_PAD_DPAD_DOWN       0x00000040u
#define VT_PAD_DPAD_LEFT       0x00000080u
#define VT_PAD_SHORTCUT_MASK   (0x000000f0u | VT_PAD_R3)

static unsigned long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long)((uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull);
}

static void push_shm_to_game(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    if (!st->game_attached || st->xom_mode || !g_io.write_mem) return;
    g_io.write_mem((uint32_t)st->game_pid,
                   st->game_base + prof->vt_tc_shm_rva + 8u,
                   (const uint8_t *)&st->shm.enabled,
                   sizeof(st->shm) - 8u);
}

static void sync_camera_hooks(struct vt_state *st);

static void push_camera_to_game(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    if (!st->game_attached || st->xom_mode || !g_io.write_mem || !prof->has_camera_hooks) return;
    g_io.write_mem((uint32_t)st->game_pid,
                   st->game_base + prof->vt_cam_shm_rva,
                   (const uint8_t *)&st->cam_shm,
                   sizeof(st->cam_shm));
    sync_camera_hooks(st);
}

static void apply_patch_group(uint32_t pid, uint64_t base,
                              const struct vt_patch_site *sites, size_t n, int enable) {
    size_t i;
    if (!g_io.read_mem || !g_io.write_mem) return;
    for (i = 0; i < n; i++) {
        uint8_t cur[16];
        const uint8_t *want = enable ? sites[i].patched : sites[i].orig;
        const uint8_t *other = enable ? sites[i].orig : sites[i].patched;
        if (sites[i].len > sizeof(cur)) continue;
        if (g_io.read_mem(pid, base + sites[i].rva, cur, sites[i].len)) continue;
        if (memcmp(cur, want, sites[i].len) == 0) continue;
        if (memcmp(cur, other, sites[i].len) != 0) continue;
        g_io.write_mem(pid, base + sites[i].rva, want, sites[i].len);
    }
}

static void apply_antidowngrade_to_game(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    if (!st->game_attached || st->xom_mode || !g_io.write_mem) return;
    uint32_t pid = (uint32_t)st->game_pid;
    uint64_t base = st->game_base;
    /* Only restore stock bytes for groups ViceTuner itself enabled, so external
     * ps-patch-system / VI-Patch patches (e.g. "No Dark Edges", #97) stay intact. */
    if (prof->has_sky_fix) {
        const struct vt_patch_site *sky_sites =
            prof->exact_ctx ? VT_SKY_FIX_SITES : VT_SKY_FIX_SITES_003;
        if (st->sky_fix) {
            apply_patch_group(pid, base, sky_sites, VT_SKY_FIX_COUNT, 1);
            g_sky_fix_owned = 1;
        } else if (g_sky_fix_owned) {
            apply_patch_group(pid, base, sky_sites, VT_SKY_FIX_COUNT, 0);
            g_sky_fix_owned = 0;
        }
    }
    if (!prof->has_antidowngrade) return;
    {
        const struct vt_patch_site *lod_sites =
            prof->exact_ctx ? VT_LOD_LOCK_SITES : VT_LOD_LOCK_SITES_003;
        const struct vt_patch_site *qual_sites =
            prof->exact_ctx ? VT_QUALITY_LOCK_SITES : VT_QUALITY_LOCK_SITES_003;
        if (st->lod_lock) {
            apply_patch_group(pid, base, lod_sites, VT_LOD_LOCK_COUNT, 1);
            g_lod_lock_owned = 1;
        } else if (g_lod_lock_owned) {
            apply_patch_group(pid, base, lod_sites, VT_LOD_LOCK_COUNT, 0);
            g_lod_lock_owned = 0;
        }
        if (st->quality_lock) {
            apply_patch_group(pid, base, qual_sites, VT_QUALITY_LOCK_COUNT, 1);
            g_quality_lock_owned = 1;
        } else if (g_quality_lock_owned) {
            apply_patch_group(pid, base, qual_sites, VT_QUALITY_LOCK_COUNT, 0);
            g_quality_lock_owned = 0;
        }
    }
}

static int vt_mem_write_verify(vt_mem_read_fn read_mem, vt_mem_write_fn write_mem,
                               uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
    uint8_t rb[256];
    if (!read_mem || !write_mem || len == 0u || len > sizeof(rb))
        return 0;
    if (write_mem(pid, addr, data, len) != 0 || read_mem(pid, addr, rb, len) != 0)
        return 0;
    return memcmp(rb, data, len) == 0;
}

enum vt_hook_rc vt_install_cave_hook(vt_mem_read_fn read_mem, vt_mem_write_fn write_mem,
                                     uint32_t pid,
                                     uint64_t cave_addr, const uint8_t *cave_bytes, uint32_t cave_len,
                                     uint64_t site_addr, const uint8_t *orig_bytes,
                                     const uint8_t *patch_bytes, uint32_t site_len) {
    uint8_t site_cur[32];
    uint8_t cave_orig[256];
    uint32_t i;
    int cave_matches = 0;

    if (!read_mem || !write_mem || site_len == 0u || site_len > sizeof(site_cur) ||
        cave_len == 0u || cave_len > sizeof(cave_orig))
        return VT_HOOK_WRITE_FAIL;

    if (read_mem(pid, site_addr, site_cur, site_len) != 0)
        return VT_HOOK_WRITE_FAIL;
    if (memcmp(site_cur, patch_bytes, site_len) == 0)
        return VT_HOOK_ALREADY;
    if (memcmp(site_cur, orig_bytes, site_len) != 0)
        return VT_HOOK_MISMATCH;

    if (read_mem(pid, cave_addr, cave_orig, cave_len) != 0)
        return VT_HOOK_WRITE_FAIL;
    if (memcmp(cave_orig, cave_bytes, cave_len) == 0) {
        cave_matches = 1;
    } else {
        for (i = 0u; i < cave_len; i++) {
            if (cave_orig[i] != 0x00 && cave_orig[i] != 0x90 && cave_orig[i] != 0xcc)
                return VT_HOOK_CAVE_BUSY;
        }
    }

    /* Step 1: Write cave bytes and verify byte-for-byte before touching the jump site. */
    if (!cave_matches && !vt_mem_write_verify(read_mem, write_mem, pid, cave_addr, cave_bytes, cave_len)) {
        if (!vt_mem_write_verify(read_mem, write_mem, pid, cave_addr, cave_orig, cave_len))
            return VT_HOOK_ROLLBACK_FAIL;
        return VT_HOOK_WRITE_FAIL;
    }

    /* Step 2: Patch jump site and verify; on failure, roll back both site and cave. */
    if (!vt_mem_write_verify(read_mem, write_mem, pid, site_addr, patch_bytes, site_len)) {
        int rb_ok = 1;
        if (!vt_mem_write_verify(read_mem, write_mem, pid, site_addr, orig_bytes, site_len))
            rb_ok = 0;
        if (!cave_matches && !vt_mem_write_verify(read_mem, write_mem, pid, cave_addr, cave_orig, cave_len))
            rb_ok = 0;
        return rb_ok ? VT_HOOK_WRITE_FAIL : VT_HOOK_ROLLBACK_FAIL;
    }
    return VT_HOOK_OK;
}

enum vt_hook_rc vt_restore_hook_site(vt_mem_read_fn read_mem, vt_mem_write_fn write_mem,
                                     uint32_t pid, uint64_t site_addr,
                                     const uint8_t *orig_bytes, const uint8_t *patch_bytes,
                                     uint32_t site_len) {
    uint8_t cur[32];
    if (!read_mem || !write_mem || site_len == 0u || site_len > sizeof(cur))
        return VT_HOOK_WRITE_FAIL;
    if (read_mem(pid, site_addr, cur, site_len) != 0)
        return VT_HOOK_WRITE_FAIL;
    if (memcmp(cur, orig_bytes, site_len) == 0)
        return VT_HOOK_ALREADY;
    if (memcmp(cur, patch_bytes, site_len) != 0)
        return VT_HOOK_MISMATCH;
    if (!vt_mem_write_verify(read_mem, write_mem, pid, site_addr, orig_bytes, site_len))
        return VT_HOOK_WRITE_FAIL;
    return VT_HOOK_OK;
}

static enum vt_hook_rc g_tc_hook_rc  = VT_HOOK_ALREADY;
static enum vt_hook_rc g_fov_hook_rc = VT_HOOK_ALREADY;
static enum vt_hook_rc g_asp_hook_rc = VT_HOOK_ALREADY;

static void install_timecycle_hook(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid = (uint32_t)st->game_pid;
    uint64_t base = st->game_base;
    uint8_t tc_orig[7], tc_patch[7], tc_cave[160];
    enum vt_hook_rc rc;
    if (!g_io.read_mem || !g_io.write_mem) return;
    vt_tc_build_hook(prof->vt_tc_hook_rva, prof->tc_cave_rva,
                     prof->vt_tc_shm_rva, prof->vt_tc_update_rva, prof->vt_tc_render_rva,
                     prof->vt_tc_var_count, prof->vt_tc_canary_rva,
                     tc_orig, tc_patch, tc_cave);
    if (g_io.write_mem(pid, base + prof->vt_tc_shm_rva, (const uint8_t *)&st->shm, sizeof(st->shm)) != 0) {
        g_tc_hook_rc = VT_HOOK_WRITE_FAIL;
        if (g_io.log_fn) g_io.log_fn("WARN", "vt: timecycle SHM write failed, skipping hook");
        return;
    }
    rc = vt_install_cave_hook(g_io.read_mem, g_io.write_mem, pid,
                              base + prof->tc_cave_rva, tc_cave, (uint32_t)sizeof(tc_cave),
                              base + prof->vt_tc_hook_rva, tc_orig, tc_patch, 7u);
    g_tc_hook_rc = rc;
    if (rc == VT_HOOK_OK) {
        if (g_io.log_fn) g_io.log_fn("OK", "vt: timecycle ReShade hook installed (0x%x)", prof->tc_cave_rva);
    } else if (rc == VT_HOOK_ALREADY) {
        push_shm_to_game(st);
    } else if (rc == VT_HOOK_MISMATCH) {
        if (g_io.log_fn) g_io.log_fn("WARN", "vt: timecycle hook bytes mismatch");
    } else if (rc == VT_HOOK_CAVE_BUSY) {
        if (g_io.log_fn) g_io.log_fn("WARN", "vt: timecycle cave 0x%x busy (another patch active), skipping", prof->tc_cave_rva);
    } else {
        if (g_io.log_fn) g_io.log_fn("WARN", "vt: timecycle hook install failed (rc=%d)", (int)rc);
    }
}

/* Lazy camera hooks (#95): leave eboot.bin 100% stock when FOV == 1.00x and Aspect == 16:9
 * so planar mirror reflections (and VI-Patch FOV/UW) are completely untouched at stock settings. */
static void sync_camera_hooks(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid = (uint32_t)st->game_pid;
    uint64_t base = st->game_base;
    int want_fov = (st->cam_shm.fov_scale != 0.0f);
    int want_asp = (st->cam_shm.aspect_scale != 0.0f);
    int fov_inst = 0, asp_inst = 0;
    uint8_t fov_orig[8], fov_patch[8], fov_cave[45];
    uint8_t asp_orig[8], asp_patch[8], asp_cave[28];
    if (!g_io.read_mem || !g_io.write_mem || !prof->has_camera_hooks) return;
    vt_camera_build_hooks(prof->vt_cam_fov_rva, prof->cam_fov_cave_rva,
                          prof->vt_cam_asp_rva, prof->cam_asp_cave_rva,
                          prof->vt_cam_shm_rva, prof->vt_cam_asp_stack_disp,
                          prof->vt_cam_fov_reg_modrm,
                          fov_orig, fov_patch, fov_cave,
                          asp_orig, asp_patch, asp_cave);
    if (want_fov) {
        enum vt_hook_rc rc = vt_install_cave_hook(
            g_io.read_mem, g_io.write_mem, pid,
            base + prof->cam_fov_cave_rva, fov_cave, (uint32_t)sizeof(fov_cave),
            base + prof->vt_cam_fov_rva, fov_orig, fov_patch, 8u);
        g_fov_hook_rc = rc;
        if (rc == VT_HOOK_OK) fov_inst = 1;
        else if (rc == VT_HOOK_CAVE_BUSY && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera FOV cave 0x%x busy, skipping", prof->cam_fov_cave_rva);
        else if (rc == VT_HOOK_MISMATCH && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera FOV site 0x%x bytes mismatch (another patch active), skipping", prof->vt_cam_fov_rva);
        else if (rc < VT_HOOK_CAVE_BUSY && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera FOV hook write/rollback error (rc=%d)", (int)rc);
    } else {
        enum vt_hook_rc rc = vt_restore_hook_site(
            g_io.read_mem, g_io.write_mem, pid,
            base + prof->vt_cam_fov_rva, fov_orig, fov_patch, 8u);
        if (rc == VT_HOOK_OK && g_io.log_fn)
            g_io.log_fn("INFO", "vt: camera FOV hook restored to stock");
        g_fov_hook_rc = VT_HOOK_ALREADY;
    }
    if (want_asp) {
        enum vt_hook_rc rc = vt_install_cave_hook(
            g_io.read_mem, g_io.write_mem, pid,
            base + prof->cam_asp_cave_rva, asp_cave, (uint32_t)sizeof(asp_cave),
            base + prof->vt_cam_asp_rva, asp_orig, asp_patch, 8u);
        g_asp_hook_rc = rc;
        if (rc == VT_HOOK_OK) asp_inst = 1;
        else if (rc == VT_HOOK_CAVE_BUSY && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera aspect cave 0x%x busy, skipping", prof->cam_asp_cave_rva);
        else if (rc == VT_HOOK_MISMATCH && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera aspect site 0x%x bytes mismatch (another patch active), skipping", prof->vt_cam_asp_rva);
        else if (rc < VT_HOOK_CAVE_BUSY && g_io.log_fn)
            g_io.log_fn("WARN", "vt: camera aspect hook write/rollback error (rc=%d)", (int)rc);
    } else {
        enum vt_hook_rc rc = vt_restore_hook_site(
            g_io.read_mem, g_io.write_mem, pid,
            base + prof->vt_cam_asp_rva, asp_orig, asp_patch, 8u);
        if (rc == VT_HOOK_OK && g_io.log_fn)
            g_io.log_fn("INFO", "vt: camera aspect hook restored to stock");
        g_asp_hook_rc = VT_HOOK_ALREADY;
    }
    if (g_io.log_fn && (fov_inst || asp_inst)) {
        g_io.log_fn("OK", "vt: camera hooks installed (%s%s%s)",
                    fov_inst ? "FOV" : "", (fov_inst && asp_inst) ? "/" : "", asp_inst ? "Aspect" : "");
    }
}

static float xom_effective_lod(const struct vt_state *st) {
    float base_lod = (st->cfg.lod_scale > 0u) ? ((float)st->cfg.lod_scale / 100.0f) : 1.0f;
    float eff = base_lod * st->auto_lod;
    if (eff < 0.50f) eff = 0.50f;
    if (eff > 1.00f) eff = 1.00f;
    return eff;
}

static void xom_apply_lod_now(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid, cur_lod_bits = 0u, want_lod_bits = 0u;
    float cur_lod = 0.0f, want_lod;
    int want_custom;

    if (!st->game_attached || !st->xom_mode || !g_io.read_mem || !g_io.write_mem)
        return;
    if (prof->g_lod_scale_rva == 0u)
        return;
    want_custom = (st->cfg.lod_scale > 0u || st->auto_lod < 0.999f);
    if (!want_custom && !g_xom_lod_owned)
        return;

    pid = (uint32_t)st->game_pid;
    if (g_io.read_mem(pid, st->game_base + prof->g_lod_scale_rva,
                      (uint8_t *)&cur_lod_bits, 4u) != 0)
        return;
    memcpy(&cur_lod, &cur_lod_bits, 4u);
    if (!(cur_lod >= 0.1f && cur_lod <= 4.0f))
        return;

    want_lod = want_custom ? xom_effective_lod(st) : 1.0f;
    memcpy(&want_lod_bits, &want_lod, 4u);
    if (cur_lod_bits != want_lod_bits) {
        if (g_io.write_mem(pid, st->game_base + prof->g_lod_scale_rva,
                           (const uint8_t *)&want_lod_bits, 4u) == 0) {
            g_xom_lod_owned = want_custom ? 1 : 0;
            if (g_io.log_fn && g_xom_last_logged_lod != want_lod_bits) {
                g_xom_last_logged_lod = want_lod_bits;
                g_io.log_fn("OK", "xom: applied data-only LOD scale %.2fx (base %u%%, auto %.2fx)",
                            (double)want_lod,
                            st->cfg.lod_scale ? st->cfg.lod_scale : 100u,
                            (double)st->auto_lod);
            }
        }
    } else if (!want_custom) {
        g_xom_lod_owned = 0;
    }
}

/* The FPS cap this mode holds: the setting, or lower while Frame Generation needs it. */
static uint32_t xom_fps_target(const struct vt_state *st) {
    uint32_t fps = st->cfg.fps ? st->cfg.fps : 60u;
    return (st->fps_hold && fps > st->fps_hold) ? st->fps_hold : fps;
}

/* Safe XOM Data-Only keepalive (FW 14.xx retail without kstuff):
 * Touches ONLY verified rw- data globals (never .text or executable caves).
 * Re-applies FPS target, fwTimer 1.0x floor, Motion Blur, and LOD Scale when
 * the game resets them across loading screens or state transitions. */
static void xom_keepalive_tick(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid, want_fps, want_us, cur_us = 0u, cur_f = 0u;
    uint32_t floor_bits = 0x39aec33eu; /* 1/3000s (1.0x speed) */
    uint8_t cur_mb = 1u, want_mb, applied = 0u, auto_lock = 0xffu;
    uint64_t base;

    if (!st->game_attached || !st->xom_mode || !g_io.read_mem || !g_io.write_mem)
        return;
    pid = (uint32_t)st->game_pid;
    base = st->game_base;

    if (g_io.read_mem(pid, base + prof->g_min_frame_sec_rva, (uint8_t *)&cur_f, 4u) == 0 &&
        cur_f != floor_bits) {
        g_io.write_mem(pid, base + prof->g_min_frame_sec_rva, (const uint8_t *)&floor_bits, 4u);
    }
    if (g_io.read_mem(pid, base + prof->g_target_frame_sec_rva, (uint8_t *)&cur_f, 4u) == 0 &&
        cur_f != floor_bits) {
        g_io.write_mem(pid, base + prof->g_target_frame_sec_rva, (const uint8_t *)&floor_bits, 4u);
    }

    want_mb = st->cfg.motion_blur ? 1u : 0u;
    if (g_io.read_mem(pid, base + prof->g_motion_blur_rva, &cur_mb, 1u) == 0 &&
        cur_mb != want_mb) {
        g_io.write_mem(pid, base + prof->g_motion_blur_rva, &want_mb, 1u);
    }

    xom_apply_lod_now(st);

    want_fps = xom_fps_target(st);
    want_us = 1000000u / want_fps;
    if (g_io.read_mem(pid, base + prof->g_target_frametime_us_rva, (uint8_t *)&cur_us, 4u) == 0 &&
        cur_us != 0u && cur_us != want_us) {
        if (g_io.write_mem(pid, base + prof->g_target_frametime_us_rva,
                           (const uint8_t *)&want_us, 4u) == 0) {
            g_io.write_mem(pid, base + prof->g_requested_framelock_rva, &auto_lock, 1u);
            if (g_io.log_fn && g_xom_last_logged_us != want_us) {
                g_xom_last_logged_us = want_us;
                g_io.log_fn("OK", "xom: applied data-only FPS target %u (%u -> %u us)",
                            want_fps, cur_us, want_us);
            }
        }
    }

    if (g_io.read_mem(pid, base + prof->g_applied_framelock_rva, &applied, 1u) == 0) {
        st->xom_applied_lock = applied;
        if (g_io.log_fn && applied != g_xom_last_logged_lock && g_xom_last_logged_us != 0u) {
            g_xom_last_logged_lock = applied;
            g_io.log_fn("INFO", "xom: game g_applied_framelock=%u (target %u FPS)",
                        (unsigned)applied, want_fps);
        }
    }
}

/* Read-only live FPS telemetry for XOM Data-Only mode:
 * Reads RAGE fwTimer's 28-byte system timer block in verified PH7 rw- .bss
 * (0x0e76ac80 on 01.000-01.002; auto-located via 7-field invariant on 01.003+).
 * Never touches .text or writes anything. */
struct vt_fw_sys_timer {
    uint32_t cur_time_ms;   /* +0x00: system time in ms */
    uint32_t frame_count;   /* +0x04: ++1 every frame (gameplay, menus, pause) */
    uint32_t prev_time_ms;  /* +0x08: previous frame's cur_time_ms */
    float    dt_sec;        /* +0x0c: frame dt in seconds */
    uint32_t dt_ms;         /* +0x10: trunc(dt_sec * 1000.0f) */
    float    inv_dt;        /* +0x14: 1.0f / dt_sec */
    float    frac_ms;       /* +0x18: fractional ms remainder [0.0f, 1.0f) */
};
_Static_assert(sizeof(struct vt_fw_sys_timer) == 28u, "vt_fw_sys_timer must be 28 bytes");

static int fw_sys_timer_plausible(const struct vt_fw_sys_timer *t) {
    float prod;
    uint32_t exp_ms, diff_ms;
    if (t->frame_count == 0u || t->cur_time_ms == 0u)
        return 0;
    if (!(t->dt_sec >= 0.002f && t->dt_sec <= 0.5f))
        return 0;
    if (!(t->inv_dt >= 2.0f && t->inv_dt <= 500.0f))
        return 0;
    prod = t->dt_sec * t->inv_dt;
    if (!(prod >= 0.999f && prod <= 1.001f))
        return 0;
    if (t->dt_ms > 505u)
        return 0;
    exp_ms = (uint32_t)(t->dt_sec * 1000.0f);
    if (t->dt_ms + 1u < exp_ms || t->dt_ms > exp_ms + 1u)
        return 0;
    diff_ms = t->cur_time_ms - t->prev_time_ms;
    if (diff_ms > 505u)
        return 0;
    if (diff_ms + 1u < t->dt_ms || diff_ms > t->dt_ms + 2u)
        return 0;
    if (!(t->frac_ms >= 0.0f && t->frac_ms < 1.001f))
        return 0;
    return 1;
}

static int xom_scan_fwtimer_range(uint32_t pid, uint64_t base,
                                  uint32_t lo, uint32_t hi,
                                  uint32_t *out_rva, struct vt_fw_sys_timer *out_t) {
    uint8_t buf[1024u + sizeof(struct vt_fw_sys_timer)];
    uint32_t cur = lo & ~3u;
    if (hi <= cur || hi - cur < sizeof(struct vt_fw_sys_timer))
        return 0;
    while (cur < hi && hi - cur >= sizeof(struct vt_fw_sys_timer)) {
        uint32_t rem = hi - cur;
        uint32_t rd = rem > (uint32_t)sizeof(buf) ? (uint32_t)sizeof(buf) : rem;
        if (g_io.read_mem(pid, base + cur, buf, rd) == 0) {
            uint32_t off;
            for (off = 0u; off + (uint32_t)sizeof(struct vt_fw_sys_timer) <= rd; off += 4u) {
                struct vt_fw_sys_timer t;
                memcpy(&t, buf + off, sizeof(t));
                if (fw_sys_timer_plausible(&t)) {
                    *out_rva = cur + off;
                    *out_t = t;
                    return 1;
                }
            }
        }
        if (rd <= 1024u)
            break;
        cur += 1024u;
    }
    return 0;
}

static void xom_fps_tick(struct vt_state *st, unsigned long now) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid;
    uint64_t base;
    unsigned long dt;

    if (!st->game_attached || !st->xom_mode || !g_io.read_mem)
        return;
    if (now - g_last_fps_ms < 500u)
        return;
    dt = now - g_last_fps_ms;
    g_last_fps_ms = now;
    pid = (uint32_t)st->game_pid;
    base = st->game_base;

    /* 1. Already locked: single 4-byte atomic read of fwTimer::sm_uSystemFrameCount */
    if (g_xom_fwtimer_rva != 0u) {
        uint32_t fc = 0u;
        if (g_io.read_mem(pid, base + g_xom_fwtimer_rva + 4u, (uint8_t *)&fc, 4u) != 0)
            return;
        st->shm.frame_count = (uint64_t)fc;
        if (g_xom_last_fc != 0u && fc >= g_xom_last_fc && dt > 0u) {
            uint32_t dfc = fc - g_xom_last_fc;
            float fps = (float)dfc * 1000.0f / (float)dt;
            if (fps <= 240.0f)
                st->live_fps = fps;
            /* XOM Auto-FPS Dynamic LOD: only adjust while actively rendering (>= 10 FPS)
             * so PS5 Home/Media-Tile suspension never drags LOD down. */
            if ((st->cfg.auto_fps == 40u || st->cfg.auto_fps == 60u) && st->live_fps >= 10.0f) {
                uint32_t eff_tgt = st->cfg.auto_fps;
                if (eff_tgt > xom_fps_target(st))
                    eff_tgt = xom_fps_target(st);
                float target = (float)eff_tgt;
                if (st->live_fps < target - 3.0f) {
                    g_high_streak = 0;
                    if (++g_low_streak >= 3 && st->auto_lod > 0.55f) {
                        st->auto_lod -= 0.05f;
                        if (st->auto_lod < 0.55f) st->auto_lod = 0.55f;
                        g_low_streak = 0;
                        xom_apply_lod_now(st);
                    }
                } else if (st->live_fps >= target - 0.5f) {
                    g_low_streak = 0;
                    if (++g_high_streak >= 8 && st->auto_lod < 1.00f) {
                        st->auto_lod += 0.05f;
                        if (st->auto_lod > 1.00f) st->auto_lod = 1.00f;
                        g_high_streak = 0;
                        xom_apply_lod_now(st);
                    }
                }
            } else if (st->cfg.auto_fps == 0u && st->auto_lod < 0.999f) {
                st->auto_lod = 1.00f;
                g_low_streak = 0;
                g_high_streak = 0;
                xom_apply_lod_now(st);
            }
        }
        g_xom_last_fc = fc;
        return;
    }

    /* 2. Verify pending candidate across two ticks to prove live frame_count progression */
    if (g_xom_cand_rva != 0u) {
        struct vt_fw_sys_timer t;
        if (g_io.read_mem(pid, base + g_xom_cand_rva, (uint8_t *)&t, sizeof(t)) == 0) {
            uint32_t dfc = t.frame_count - g_xom_cand_fc;
            uint32_t dms = t.cur_time_ms - g_xom_cand_ms;
            if (dfc >= 1u && dfc <= 300u && dms >= 50u && dms <= 5000u &&
                fw_sys_timer_plausible(&t)) {
                float fps = (dt > 0u) ? ((float)dfc * 1000.0f / (float)dt) : 0.0f;
                g_xom_fwtimer_rva = g_xom_cand_rva;
                g_xom_cand_rva = 0u;
                g_xom_last_fc = t.frame_count;
                st->shm.frame_count = (uint64_t)t.frame_count;
                if (fps > 0.0f && fps <= 240.0f)
                    st->live_fps = fps;
                if (g_io.log_fn)
                    g_io.log_fn("OK", "xom: live FPS counter locked @ fwTimer 0x%x (%.1f FPS)",
                                g_xom_fwtimer_rva, (double)st->live_fps);
                return;
            }
        }
        g_xom_cand_rva = 0u;
    }

    /* 3. Bounded read-only discovery (throttled to once per second until game renders) */
    if (g_xom_scan_ms != 0u && now - g_xom_scan_ms < 1000u)
        return;
    g_xom_scan_ms = now;

    if (prof->fwtimer_sys_rva != 0u) {
        struct vt_fw_sys_timer t;
        int in_bounds = (!g_xom_scan_bounds_set ||
                         (prof->fwtimer_sys_rva >= g_xom_scan_lo &&
                          prof->fwtimer_sys_rva + sizeof(t) <= g_xom_scan_hi));
        if (in_bounds &&
            g_io.read_mem(pid, base + prof->fwtimer_sys_rva, (uint8_t *)&t, sizeof(t)) == 0 &&
            fw_sys_timer_plausible(&t)) {
            g_xom_cand_rva = prof->fwtimer_sys_rva;
            g_xom_cand_fc  = t.frame_count;
            g_xom_cand_ms  = t.cur_time_ms;
            return;
        }
    }

    if (prof->fwtimer_sys_hint_rva >= 0x10000u) {
        uint32_t lo, hi, tight_lo, tight_hi, hit_rva = 0u;
        struct vt_fw_sys_timer hit_t;
        if (g_xom_scan_bounds_set) {
            lo = g_xom_scan_lo;
            hi = g_xom_scan_hi;
        } else {
            lo = (prof->fwtimer_sys_hint_rva - 0x10000u) & ~0xfffu;
            hi = lo + 0x20000u;
        }
        if (hi <= lo || hi - lo < sizeof(struct vt_fw_sys_timer))
            return;
        tight_lo = (prof->fwtimer_sys_hint_rva > lo + 0x200u)
                       ? (prof->fwtimer_sys_hint_rva - 0x200u) : lo;
        tight_hi = (prof->fwtimer_sys_hint_rva + 0x200u < hi)
                       ? (prof->fwtimer_sys_hint_rva + 0x200u) : hi;
        if (xom_scan_fwtimer_range(pid, base, tight_lo, tight_hi, &hit_rva, &hit_t) ||
            xom_scan_fwtimer_range(pid, base, lo, hi, &hit_rva, &hit_t)) {
            g_xom_cand_rva = hit_rva;
            g_xom_cand_fc  = hit_t.frame_count;
            g_xom_cand_ms  = hit_t.cur_time_ms;
        }
    }
}

/* Safe XOM live CSettingsManager graphics tweaks (rw- heap struct + manager+0x22f0 trigger).
 * Verified identical field offsets across 01.000-01.002 and 01.003.001 via patch_data.h:
 *   +0x0c64 uint32 DirectionalShadowQuality (0..3)
 *   +0x0c68 uint32 FsrQuality (0..4; PS5 Pro PSSR scale: 4=50%, 3=59%, 2=67%, 1=77%)
 *   +0x0c6c uint32 GlobalIlluminationQuality (0..3, PS5 Pro Half-Res RT)
 *   +0x0c88 uint32 ReflectionQuality (0=128px, 1..3=256px)
 *   +0x0cbc uint32 BvhQuality (0..3)
 *   +0x0ce8 float  LodScale
 *   +0x0d30 uint8  MotionBlur
 *   +0x0d54 uint8  RtLODLightShadows (0..1)
 *   +0x0d55 uint8  RtDynamicShadows (0..1)
 *   +0x0d70 uint32 ShadowSoftShadows (0..3)
 *   +0x0da4 uint32 VolumetricsLightingQuality (0..3)
 *   +0x0da8 uint32 VolumetricsRaymarchQuality (0..3)
 *   +0x0e10 uint32 OutputWidth  (3840/2560/1920)
 *   +0x0e14 uint32 OutputHeight (2160/1440/1080)
 *   +0x0e1c uint32 TargetFPS    (30..120)
 *   +0x22f0 uint8  reapply flag (write 1 when +0x22f3 busy == 0) */
#define XOM_GFX_WIN_BASE     0x0c58u
#define XOM_GFX_WIN_SIZE     0x01c8u
#define XOM_GFX_OFF_SHAD     0x0c64u
#define XOM_GFX_OFF_FSR      0x0c68u
#define XOM_GFX_OFF_GI       0x0c6cu
#define XOM_GFX_OFF_REFL     0x0c88u
#define XOM_GFX_OFF_BVH      0x0cbcu
#define XOM_GFX_OFF_LOD      0x0ce8u
#define XOM_GFX_OFF_MB       0x0d30u
#define XOM_GFX_OFF_RT_LOD   0x0d54u
#define XOM_GFX_OFF_RT_SHAD  0x0d55u
#define XOM_GFX_OFF_SOFT     0x0d70u
#define XOM_GFX_OFF_VOL_L    0x0da4u
#define XOM_GFX_OFF_VOL_R    0x0da8u
#define XOM_GFX_OFF_OUT_W    0x0e10u
#define XOM_GFX_OFF_OUT_H    0x0e14u
#define XOM_GFX_OFF_FPS      0x0e1cu
#define XOM_GFX_OFF_REAPPLY  0x22f0u
#define XOM_GFX_OFF_BUSY     0x22f3u

static int xom_ptr_safe(uint64_t p, uint64_t base, uint32_t text_max_rva) {
    if (p < 0x100000ull || p >= 0x0000800000000000ull || (p & 7ull) != 0ull)
        return 0;
    if (p >= base && p < base + (uint64_t)text_max_rva + 0x10000ull)
        return 0; /* never dereference into execute-only .text */
    return 1;
}

static uint32_t rd_u32_off(const uint8_t *win, uint32_t field_off) {
    uint32_t v = 0u;
    memcpy(&v, win + (field_off - XOM_GFX_WIN_BASE), 4u);
    return v;
}

static int xom_validate_gfx_mgr(uint32_t pid, uint64_t base, uint64_t p1,
                                uint64_t *out_mgr, struct xom_gfx_stock *out_stock) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t mgr = 0xa5a5a5a5a5a5a5a5ull;
    uint8_t win[XOM_GFX_WIN_SIZE];
    uint8_t flags[4];
    uint32_t out_w, out_h, fps, shad, fsr, gi, refl, bvh, soft, vol_l, vol_r;
    uint8_t mb, rt_lod, rt_shad;
    float lod = 0.0f;

    if (!xom_ptr_safe(p1, base, prof->text_max_rva))
        return 0;
    if (g_io.read_mem(pid, p1 + 8u, (uint8_t *)&mgr, 8u) != 0 ||
        !xom_ptr_safe(mgr, base, prof->text_max_rva))
        return 0;

    memset(win, 0xa5, sizeof(win));
    if (g_io.read_mem(pid, mgr + XOM_GFX_WIN_BASE, win, (uint32_t)sizeof(win)) != 0)
        return 0;
    out_w = rd_u32_off(win, XOM_GFX_OFF_OUT_W);
    out_h = rd_u32_off(win, XOM_GFX_OFF_OUT_H);
    if (!((out_w == 3840u && out_h == 2160u) ||
          (out_w == 2560u && out_h == 1440u) ||
          (out_w == 1920u && out_h == 1080u)))
        return 0;
    fps = rd_u32_off(win, XOM_GFX_OFF_FPS);
    if (fps < 30u || fps > 120u)
        return 0;
    memcpy(&lod, win + (XOM_GFX_OFF_LOD - XOM_GFX_WIN_BASE), 4u);
    if (!(lod >= 0.40f && lod <= 2.0f))
        return 0;
    shad  = rd_u32_off(win, XOM_GFX_OFF_SHAD);
    fsr   = rd_u32_off(win, XOM_GFX_OFF_FSR);
    gi    = rd_u32_off(win, XOM_GFX_OFF_GI);
    refl  = rd_u32_off(win, XOM_GFX_OFF_REFL);
    bvh   = rd_u32_off(win, XOM_GFX_OFF_BVH);
    soft  = rd_u32_off(win, XOM_GFX_OFF_SOFT);
    vol_l = rd_u32_off(win, XOM_GFX_OFF_VOL_L);
    vol_r = rd_u32_off(win, XOM_GFX_OFF_VOL_R);
    mb      = win[XOM_GFX_OFF_MB - XOM_GFX_WIN_BASE];
    rt_lod  = win[XOM_GFX_OFF_RT_LOD - XOM_GFX_WIN_BASE];
    rt_shad = win[XOM_GFX_OFF_RT_SHAD - XOM_GFX_WIN_BASE];
    if (shad > 3u || fsr > 4u || gi > 3u || refl > 3u || bvh > 3u || soft > 3u ||
        vol_l > 3u || vol_r > 3u || mb > 1u || rt_lod > 1u || rt_shad > 1u)
        return 0;

    memset(flags, 0xa5, sizeof(flags));
    if (g_io.read_mem(pid, mgr + XOM_GFX_OFF_REAPPLY, flags, sizeof(flags)) != 0)
        return 0;
    if (flags[0] > 1u || flags[3] > 1u)
        return 0;

    if (out_mgr) *out_mgr = mgr;
    if (out_stock) {
        out_stock->shad        = shad;
        out_stock->fsr         = fsr;
        out_stock->gi          = gi;
        out_stock->refl        = refl;
        out_stock->bvh         = bvh;
        out_stock->soft        = soft;
        out_stock->vol_l       = vol_l;
        out_stock->vol_r       = vol_r;
        out_stock->rt_lod_shad = rt_lod;
        out_stock->rt_shad     = rt_shad;
    }
    return 1;
}

static uint32_t xom_pro_fsr_tier(uint32_t res_pct, uint32_t stock_fsr) {
    if (res_pct == 0u) return stock_fsr;
    if (res_pct <= 54u) return 4u; /* 50% (1920x1080 -> PSSR 4K) */
    if (res_pct <= 62u) return 3u; /* 58.8% (2240x1260 -> PSSR 4K) */
    return 2u;                     /* 66.7% (2560x1440 -> PSSR 4K; safe stock Pro VRAM ceiling) */
}

static int xom_scan_gfx_mgr_range(uint32_t pid, uint64_t base, uint32_t lo, uint32_t hi,
                                  uint32_t *out_rva, uint64_t *out_mgr,
                                  struct xom_gfx_stock *out_stock) {
    uint64_t qbuf[128]; /* 1024 B chunks */
    uint32_t cur = lo & ~7u;
    if (hi <= cur || hi - cur < 8u)
        return 0;
    while (cur < hi && hi - cur >= 8u) {
        uint32_t rem = hi - cur;
        uint32_t rd = rem > (uint32_t)sizeof(qbuf) ? (uint32_t)sizeof(qbuf) : (rem & ~7u);
        if (rd < 8u)
            break;
        memset(qbuf, 0, rd);
        if (g_io.read_mem(pid, base + cur, (uint8_t *)qbuf, rd) == 0) {
            uint32_t i, n = rd / 8u;
            for (i = 0u; i < n; i++) {
                if (xom_validate_gfx_mgr(pid, base, qbuf[i], out_mgr, out_stock)) {
                    *out_rva = cur + i * 8u;
                    return 1;
                }
            }
        }
        cur += rd;
    }
    return 0;
}

static int xom_gfx_any_requested(const struct vt_state *st) {
    if (st->cfg.low_shadows > 0u || st->cfg.low_reflections != 0u ||
        st->cfg.low_volumetric != 0u || st->cfg.low_bvh != 0u)
        return 1;
    if (st->is_pro && (st->cfg.pro_rt_half != 0u || st->cfg.res_pct != 0u))
        return 1;
    return 0;
}

static void xom_gfx_tick(struct vt_state *st, unsigned long now) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t pid;
    uint64_t base;

    if (!st->game_attached || !st->xom_mode || !g_io.read_mem || !g_io.write_mem)
        return;
    /* CRITICAL boot guard: CSettingsManager is allocated ~0.8s into boot BEFORE
     * the renderer / swapchain / PSSR subsystems exist. Triggering ApplySettings
     * early dereferences NULL (+0x13 SIGSEGV) on startup. Wait until fwTimer is
     * locked and the game has rendered >= 180 real frames (~4-6 s) first so both
     * stock snapshotting and live ApplySettings happen after full engine init. */
    if (g_xom_fwtimer_rva == 0u || st->shm.frame_count < 180ull)
        return;
    pid = (uint32_t)st->game_pid;
    base = st->game_base;

    /* 1. Locate CSettingsManager* once (exact profile RVA first, bounded rw- fallback scan) */
    if (g_xom_gfx_ptr_rva == 0u) {
        uint32_t hit_rva = 0u;
        uint64_t hit_mgr = 0ull;
        struct xom_gfx_stock stock;
        if (g_xom_gfx_scan_ms != 0u && now - g_xom_gfx_scan_ms < 1000u)
            return;
        g_xom_gfx_scan_ms = now;
        if (prof->settings_mgr_ptr_rva != 0u) {
            uint64_t p1 = 0ull;
            int in_bounds = (!g_xom_scan_bounds_set ||
                             (prof->settings_mgr_ptr_rva >= g_xom_scan_lo &&
                              prof->settings_mgr_ptr_rva + 8u <= g_xom_scan_hi));
            if (in_bounds &&
                g_io.read_mem(pid, base + prof->settings_mgr_ptr_rva,
                              (uint8_t *)&p1, 8u) == 0 &&
                xom_validate_gfx_mgr(pid, base, p1, &hit_mgr, &stock)) {
                hit_rva = prof->settings_mgr_ptr_rva;
            }
        }
        if (hit_rva == 0u && prof->settings_mgr_hint_rva >= 0x4000u) {
            uint32_t lo, hi, tight_lo, tight_hi;
            if (g_xom_scan_bounds_set) {
                lo = g_xom_scan_lo;
                hi = g_xom_scan_hi;
            } else {
                lo = (prof->settings_mgr_hint_rva - 0x4000u) & ~0xfffu;
                hi = lo + 0x8000u;
            }
            if (hi > lo && hi - lo >= 8u) {
                tight_lo = (prof->settings_mgr_hint_rva > lo + 0x200u)
                               ? (prof->settings_mgr_hint_rva - 0x200u) : lo;
                tight_hi = (prof->settings_mgr_hint_rva + 0x200u < hi)
                               ? (prof->settings_mgr_hint_rva + 0x200u) : hi;
                if (!xom_scan_gfx_mgr_range(pid, base, tight_lo, tight_hi, &hit_rva, &hit_mgr, &stock))
                    xom_scan_gfx_mgr_range(pid, base, lo, hi, &hit_rva, &hit_mgr, &stock);
            }
        }
        if (hit_rva != 0u) {
            g_xom_gfx_ptr_rva = hit_rva;
            g_xom_gfx_mgr_va  = hit_mgr;
            g_xom_gfx_stock   = stock;
            if (g_io.log_fn) {
                g_io.log_fn("OK", "xom: CSettingsManager locked @ 0x%x -> mgr 0x%llx "
                            "(stock: fsr=%u shad=%u soft=%u rt=%u/%u refl=%u vol=%u/%u bvh=%u gi=%u)",
                            hit_rva, (unsigned long long)hit_mgr,
                            stock.fsr, stock.shad, stock.soft,
                            (unsigned)stock.rt_shad, (unsigned)stock.rt_lod_shad,
                            stock.refl, stock.vol_l, stock.vol_r, stock.bvh, stock.gi);
                if (!g_xom_gfx_dirty && xom_gfx_any_requested(st))
                    g_io.log_fn("INFO", "xom: skipping boot-time ApplySettings to avoid loading-screen crash (#132); toggle graphics/PSSR live in Web UI once in-game");
            }
        }
        if (g_xom_gfx_ptr_rva == 0u)
            return;
    }

    /* 2. Log previous reapply consumption (0 = engine processed ApplySettings) */
    if (g_xom_gfx_reapply_check) {
        uint8_t flag_after = 0xffu;
        g_xom_gfx_reapply_check = 0;
        if (g_io.read_mem(pid, g_xom_gfx_mgr_va + XOM_GFX_OFF_REAPPLY, &flag_after, 1u) == 0 &&
            g_io.log_fn) {
            g_io.log_fn("INFO", "xom: ApplySettings flag_after=%u (%s)",
                        (unsigned)flag_after, flag_after == 0u ? "consumed by game" : "pending");
        }
    }

    /* 3. Apply changed safe graphics fields & trigger manager+0x22f0 = 1 */
    if (!g_xom_gfx_dirty)
        return;
    {
        uint64_t p1 = 0ull, cur_mgr = 0ull;
        uint8_t busy = 1u, one = 1u;
        uint32_t want_shad, want_soft, want_refl, want_vol_l, want_vol_r, want_bvh, want_gi;
        uint32_t want_fsr, want_fps;
        uint8_t want_rt_shad, want_rt_lod, want_mb;
        float want_lod;
        int differs_from_stock;

        want_shad    = (st->cfg.low_shadows >= 1u) ? 1u : g_xom_gfx_stock.shad;
        want_soft    = (st->cfg.low_shadows >= 2u) ? 0u : g_xom_gfx_stock.soft;
        want_rt_shad = (st->cfg.low_shadows >= 3u) ? 0u : g_xom_gfx_stock.rt_shad;
        want_rt_lod  = (st->cfg.low_shadows >= 3u) ? 0u : g_xom_gfx_stock.rt_lod_shad;
        want_refl    = st->cfg.low_reflections ? 0u : g_xom_gfx_stock.refl;
        want_vol_l   = st->cfg.low_volumetric ? 0u : g_xom_gfx_stock.vol_l;
        want_vol_r   = st->cfg.low_volumetric ? 0u : g_xom_gfx_stock.vol_r;
        want_bvh     = st->cfg.low_bvh ? 0u : g_xom_gfx_stock.bvh;
        want_gi      = (st->is_pro && st->cfg.pro_rt_half) ? 0u : g_xom_gfx_stock.gi;
        want_fsr     = (st->is_pro && g_xom_res_live)
                           ? xom_pro_fsr_tier(st->cfg.res_pct, g_xom_gfx_stock.fsr)
                           : g_xom_gfx_stock.fsr;

        differs_from_stock = (want_shad != g_xom_gfx_stock.shad ||
                              want_soft != g_xom_gfx_stock.soft ||
                              want_rt_shad != g_xom_gfx_stock.rt_shad ||
                              want_rt_lod != g_xom_gfx_stock.rt_lod_shad ||
                              want_refl != g_xom_gfx_stock.refl ||
                              want_vol_l != g_xom_gfx_stock.vol_l ||
                              want_vol_r != g_xom_gfx_stock.vol_r ||
                              want_bvh != g_xom_gfx_stock.bvh ||
                              want_gi != g_xom_gfx_stock.gi ||
                              want_fsr != g_xom_gfx_stock.fsr);
        if (!differs_from_stock && !g_xom_gfx_owned) {
            g_xom_gfx_dirty = 0;
            return;
        }
        /* Re-verify live pointer chain before writing to heap */
        if (g_io.read_mem(pid, base + g_xom_gfx_ptr_rva, (uint8_t *)&p1, 8u) != 0 ||
            !xom_ptr_safe(p1, base, prof->text_max_rva) ||
            g_io.read_mem(pid, p1 + 8u, (uint8_t *)&cur_mgr, 8u) != 0 ||
            cur_mgr != g_xom_gfx_mgr_va) {
            g_xom_gfx_ptr_rva = 0u;
            g_xom_gfx_mgr_va = 0ull;
            return;
        }
        if (g_io.read_mem(pid, cur_mgr + XOM_GFX_OFF_BUSY, &busy, 1u) != 0 || busy != 0u)
            return; /* busy: retry on next 250 ms tick */

        want_fps = xom_fps_target(st);
        want_mb  = st->cfg.motion_blur ? 1u : 0u;
        want_lod = (st->cfg.lod_scale > 0u || st->auto_lod < 0.999f)
                       ? xom_effective_lod(st) : 1.0f;

        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_SHAD,    (const uint8_t *)&want_shad, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_SOFT,    (const uint8_t *)&want_soft, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_RT_LOD,  &want_rt_lod, 1u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_RT_SHAD, &want_rt_shad, 1u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_REFL,    (const uint8_t *)&want_refl, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_VOL_L,   (const uint8_t *)&want_vol_l, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_VOL_R,   (const uint8_t *)&want_vol_r, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_BVH,     (const uint8_t *)&want_bvh, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_GI,      (const uint8_t *)&want_gi, 4u);
        if (st->is_pro)
            g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_FSR, (const uint8_t *)&want_fsr, 4u);
        /* Keep FPS cap, Motion Blur, and LOD Scale aligned before ApplySettings runs */
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_FPS,     (const uint8_t *)&want_fps, 4u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_MB,      &want_mb, 1u);
        g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_LOD,     (const uint8_t *)&want_lod, 4u);

        if (g_io.write_mem(pid, cur_mgr + XOM_GFX_OFF_REAPPLY, &one, 1u) == 0) {
            g_xom_gfx_dirty = 0;
            g_xom_gfx_owned = differs_from_stock ? 1 : 0;
            g_xom_gfx_reapply_check = 1;
            if (g_io.log_fn)
                g_io.log_fn("OK", "xom: triggered live ApplySettings (fsr=%u shad=%u refl=%u vol=%u bvh=%u rt_half=%u)",
                            want_fsr, st->cfg.low_shadows, st->cfg.low_reflections,
                            st->cfg.low_volumetric, st->cfg.low_bvh,
                            st->is_pro ? st->cfg.pro_rt_half : 0u);
        } else if (g_io.log_fn) {
            g_io.log_fn("WARN", "xom: failed writing ApplySettings trigger at 0x%llx",
                        (unsigned long long)(cur_mgr + XOM_GFX_OFF_REAPPLY));
        }
    }
}

int vt_bridge_diagnostics_json(char *buf, size_t cap, int dry_run) {
    const struct vt_build_profile *prof = vt_profile_get();
    char warn[256];
    uint32_t compat = vt_check_compat(&g_st.cfg, g_st.is_pro, warn, sizeof(warn));
    int dry_ok = g_st.game_attached ? 1 : -1;
    if (dry_run && g_st.game_attached && g_io.read_mem) {
        uint32_t pid = (uint32_t)g_st.game_pid;
        uint64_t base = g_st.game_base;
        if (g_st.xom_mode) {
            uint32_t tmp_us = 0u;
            if (g_io.read_mem(pid, base + prof->g_target_frametime_us_rva,
                              (uint8_t *)&tmp_us, 4u) != 0)
                dry_ok = 0;
        } else {
            uint8_t cur[8], tc_orig[7], tc_patch[7];
            vt_tc_build_hook(prof->vt_tc_hook_rva, prof->tc_cave_rva,
                             prof->vt_tc_shm_rva, prof->vt_tc_update_rva, prof->vt_tc_render_rva,
                             prof->vt_tc_var_count, prof->vt_tc_canary_rva,
                             tc_orig, tc_patch, NULL);
            if (g_io.read_mem(pid, base + prof->vt_tc_hook_rva, cur, 7) != 0 ||
                (memcmp(cur, tc_orig, 7) != 0 && memcmp(cur, tc_patch, 7) != 0))
                dry_ok = 0;
        }
    }
    uint32_t skip_why[5] = { 0u, 0u, 0u, 0u, 0u };
    uint32_t paced_us = 0u, q_head = 0u, q_tail = 0u;
    if (g_st.game_attached && !g_st.xom_mode && g_io.read_mem) {
        struct fg_rt_ctx fctx;
        if (g_io.read_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->fg_rt_ctx_rva,
                          (uint8_t *)&fctx, sizeof(fctx)) == 0 &&
            fctx.fg_buf_va != 0ull) {
            struct fg_pace_ctl sched;
            if (g_io.read_mem((uint32_t)g_st.game_pid,
                              fctx.fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF,
                              (uint8_t *)&sched, sizeof(sched)) == 0) {
                skip_why[0] = sched.skip_fence;
                skip_why[1] = sched.skip_gap;
                skip_why[2] = sched.skip_late;
                skip_why[3] = sched.skip_pend;
                skip_why[4] = sched.skip_rc;
                paced_us    = sched.paced_frame_us;
                q_head      = sched.held_head;
                q_tail      = sched.held_tail;
            }
        }
    }
    return snprintf(buf, cap,
        "{\"version\":\"%s\",\"attached\":%d,\"is_pro\":%d,\"xom_mode\":%d,\"xom_fps_rva\":%u,\"xom_gfx_rva\":%u,\"dry_run\":%d,\"dry_ok\":%d,"
        "\"hooks\":{\"timecycle\":%d,\"cam_fov\":%d,\"cam_aspect\":%d,"
        "\"sky_fix\":%d,\"lod_lock\":%d,\"quality_lock\":%d},"
        "\"fg\":{\"enabled\":%u,\"mode\":%u,\"reg_state\":%u,\"flips\":%u,\"skips\":%u,"
        "\"avg_us\":%u,\"paced_us\":%u,\"q\":[%u,%u],\"skip_why\":[%u,%u,%u,%u,%u]},"
        "\"lfc\":{\"enabled\":%u,\"rate\":%d,\"changes\":%u},"
        "\"drs\":{\"target\":%u,\"pct\":%u,\"max_pct\":%u},"
        "\"compat_flags\":%u,\"compat_warn\":\"%s\"}",
        VT_VERSION, g_st.game_attached, g_st.is_pro, g_st.xom_mode ? 1 : 0, g_xom_fwtimer_rva, g_xom_gfx_ptr_rva, dry_run ? 1 : 0, dry_ok,
        (int)g_tc_hook_rc, (int)g_fov_hook_rc, (int)g_asp_hook_rc,
        g_sky_fix_owned, g_lod_lock_owned, g_quality_lock_owned,
        g_st.cfg.fg, g_st.cfg.fg_mode, g_st.fg_reg_state, g_st.fg_flips, g_st.fg_skips,
        g_st.fg_avg_dt_us, paced_us, q_head, q_tail,
        skip_why[0], skip_why[1], skip_why[2], skip_why[3], skip_why[4],
        g_st.cfg.lfc, g_st.lfc_rate, g_st.lfc_changes,
        g_st.cfg.drs, g_st.drs_pct, g_st.drs_max_pct,
        compat, warn);
}

static void on_live_update_cb(struct vt_state *st) {
    /* Push SHM immediately for 60 FPS live preview; debounce config fsync by 350 ms
     * so dragging sliders does not stall the bridge thread on storage flushes. */
    push_shm_to_game(st);
    g_cfg_save_dirty  = 1;
    g_cfg_save_due_ms = now_ms() + 350u;
}

static void on_camera_update_cb(struct vt_state *st) {
    push_camera_to_game(st);
}

static void on_lod_lock_update_cb(struct vt_state *st) {
    /* keep the switches in the config file, or they are off again after a restart (#67) */
    st->cfg.lod_lock     = st->lod_lock;
    st->cfg.sky_fix      = st->sky_fix;
    st->cfg.quality_lock = st->quality_lock;
    vt_config_save(&st->cfg, VT_CONFIG_PATH);
    apply_antidowngrade_to_game(st);
}

int vt_bridge_pause120_active(void);
uint32_t vt_pack_fg_pp_flags(const struct vt_config *cfg);

int vt_bridge_pause120_active(void) {
    return g_pause_120_active;
}

int vt_bridge_xom_active(void) {
    return g_st.xom_mode ? 1 : 0;
}

void vt_bridge_set_xom_fps_scan(uint32_t lo_rva, uint32_t hi_rva) {
    g_xom_scan_lo = lo_rva;
    g_xom_scan_hi = hi_rva;
    g_xom_scan_bounds_set = 1;
}

#ifdef HOST_TEST
void vt_bridge_test_rewind_fps_clock(unsigned long ms);
void vt_bridge_test_rewind_fps_clock(unsigned long ms) {
    if (g_last_fps_ms >= ms)
        g_last_fps_ms -= ms;
    else
        g_last_fps_ms = 0;
    if (g_last_shortcut_ms >= ms)
        g_last_shortcut_ms -= ms;
    else
        g_last_shortcut_ms = 0;
    if (g_last_xom_ms >= ms)
        g_last_xom_ms -= ms;
    else
        g_last_xom_ms = 0;
    if (g_xom_scan_ms >= ms)
        g_xom_scan_ms -= ms;
    else
        g_xom_scan_ms = 0;
    if (g_xom_gfx_scan_ms >= ms)
        g_xom_gfx_scan_ms -= ms;
    else
        g_xom_gfx_scan_ms = 0;
}
#endif

uint32_t vt_pack_fg_pp_flags(const struct vt_config *cfg) {
    return (cfg->fg_sharpness & 0xffu)
         | ((cfg->fg_depth_fx & 0xffu) << 8)
         | ((cfg->fg_dof_focus & 0xffu) << 16)
         | (cfg->fg_mode == 3u ? (cfg->fg_enhanced_hud ? 6u : 2u) << 24 : 0u)
         | (cfg->reflex ? (1u << 24) : 0u);
}

static int fg_ctrl_slot_valid(const struct fg_rt_ctrl *cur) {
    return cur->fg_paused <= 1u &&
           cur->atw_disabled <= 1u &&
           cur->fg_mode <= 3u &&
           (cur->pp_flags & ~0x07ffffffu) == 0u;
}

static void push_fg_ctrl_to_game(struct vt_state *st) {
    const struct vt_build_profile *prof = vt_profile_get();
    struct fg_rt_ctrl ctrl, cur;
    if (!st->game_attached || st->xom_mode || !g_io.write_mem || !prof->has_fg_runtime) return;
    /* Gate writes on FG active (cfg.fg, live reg_state, or already-installed
     * FG_RT_SYMS_RVA magic) AND clean/valid RELRO slot so shifted future builds
     * never have unrelated RELRO data overwritten at FG_RT_CTRL_RVA. */
    if (!st->cfg.fg && st->fg_reg_state == 0u) {
        uint32_t syms_magic = 0u;
        if (!g_io.read_mem ||
            g_io.read_mem((uint32_t)st->game_pid,
                          st->game_base + prof->fg_rt_syms_rva,
                          (uint8_t *)&syms_magic, sizeof(syms_magic)) != 0 ||
            syms_magic != FG_CTX_MAGIC)
            return;
    }
    if (g_io.read_mem) {
        if (g_io.read_mem((uint32_t)st->game_pid,
                          st->game_base + prof->fg_rt_ctrl_rva,
                          (uint8_t *)&cur, sizeof(cur)) != 0)
            return;
        if (!fg_ctrl_slot_valid(&cur)) {
            if (g_io.log_fn)
                g_io.log_fn("WARN", "vt: FG_RT_CTRL_RVA (0x%x) not clean RELRO; skipping ctrl write",
                            prof->fg_rt_ctrl_rva);
            return;
        }
    }
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.fg_paused    = (st->cfg.fg && !g_pause_120_active) ? 0u : 1u;
    ctrl.atw_disabled = st->cfg.atw ? 0u : 1u;
    ctrl.fg_mode      = (st->cfg.fg_mode <= 3u) ? st->cfg.fg_mode : 1u;
    ctrl.pp_flags     = vt_pack_fg_pp_flags(&st->cfg);
    if (g_io.read_mem && memcmp(&cur, &ctrl, sizeof(ctrl)) == 0)
        return;
    g_io.write_mem((uint32_t)st->game_pid,
                   st->game_base + prof->fg_rt_ctrl_rva,
                   (const uint8_t *)&ctrl, sizeof(ctrl));
}

/* Compute next live render scale % in 5% steps from 45% up to boot VRAM ceiling max_pct. */
static uint32_t next_live_res_pct(uint32_t cur_pct, uint32_t max_pct) {
    if (max_pct <= 45u)
        return max_pct;
    if (cur_pct >= max_pct)
        return 45u;
    uint32_t next = ((cur_pct / 5u) + 1u) * 5u;
    if (next < 45u) next = 45u;
    if (next > max_pct) next = max_pct;
    return next;
}

static uint32_t push_drs_scale_to_game(struct vt_state *st, uint32_t pct) {
    const struct vt_build_profile *prof = vt_profile_get();
    if (!st->game_attached || st->xom_mode || !g_io.write_mem || st->drs_max_pct == 0u) return 0u;
    if (pct > st->drs_max_pct) pct = st->drs_max_pct;
    if (pct < 45u) pct = 45u;
    uint32_t out_w = (st->drs_out_res == 1440u) ? 2560u : (st->drs_out_res == 1080u ? 1920u : 3840u);
    /* Round width to multiple of 64 so BOTH rw and rh = rw*9/16 are always mod-4
     * (prevents RT reflection white/colored firefly dots when DRS steps down). */
    uint32_t rw = ((out_w * pct + 50u) / 100u + 32u) & ~63u;
    if (rw < 640u) rw = 640u;
    if (rw > out_w) rw = out_w;
    float scale = ((float)rw + 0.125f) / (float)out_w;
    st->drs_pct = pct;
    g_io.write_mem((uint32_t)st->game_pid, st->game_base + prof->vt_drs_scale_rva,
                   (const uint8_t *)&scale, sizeof(scale));
    return rw;
}

static void on_config_save_cb(struct vt_state *st) {
    g_cfg_save_dirty = 0;
    g_minigame_30_active = 0;
    g_drs_manual_lock = 0;
    /* Keep live slider & anti-downgrade toggles in sync with saved/imported config */
    st->sliders.no_vignette  = st->cfg.no_vignette ? 1u : 0u;
    st->sliders.no_grain     = st->cfg.no_grain ? 1u : 0u;
    st->sliders.no_ca        = st->cfg.no_ca ? 1u : 0u;
    st->sliders.no_lens_dist = st->cfg.no_lens_dist ? 1u : 0u;
    st->lod_lock             = st->cfg.lod_lock ? 1u : 0u;
    st->sky_fix              = st->cfg.sky_fix ? 1u : 0u;
    st->quality_lock         = st->cfg.quality_lock ? 1u : 0u;
    vt_build_shm(&st->shm, st->cfg.preset, &st->sliders, st->auto_lod);
    vt_config_save(&st->cfg, VT_CONFIG_PATH);
    if (st->xom_mode) {
        int gfx_changed =
            st->cfg.low_shadows     != g_xom_last_gfx_cfg.low_shadows ||
            st->cfg.low_reflections != g_xom_last_gfx_cfg.low_reflections ||
            st->cfg.low_volumetric  != g_xom_last_gfx_cfg.low_volumetric ||
            st->cfg.low_bvh         != g_xom_last_gfx_cfg.low_bvh ||
            (st->is_pro && st->cfg.pro_rt_half != g_xom_last_gfx_cfg.pro_rt_half);
        int res_changed = (st->is_pro && st->cfg.res_pct != g_xom_last_gfx_cfg.res_pct);
        if (st->cfg.auto_fps == 0u && st->auto_lod < 0.999f) {
            st->auto_lod = 1.00f;
            g_low_streak = 0;
            g_high_streak = 0;
        }
        if (res_changed)
            g_xom_res_live = 1;
        if (gfx_changed || res_changed) {
            g_xom_last_gfx_cfg.low_shadows     = st->cfg.low_shadows;
            g_xom_last_gfx_cfg.low_reflections = st->cfg.low_reflections;
            g_xom_last_gfx_cfg.low_volumetric  = st->cfg.low_volumetric;
            g_xom_last_gfx_cfg.low_bvh         = st->cfg.low_bvh;
            g_xom_last_gfx_cfg.pro_rt_half     = st->cfg.pro_rt_half;
            g_xom_last_gfx_cfg.res_pct         = st->cfg.res_pct;
            g_xom_gfx_dirty = 1;
        }
        xom_keepalive_tick(st);
        xom_gfx_tick(st, now_ms());
    } else {
        push_shm_to_game(st);
        apply_antidowngrade_to_game(st);
        push_fg_ctrl_to_game(st);
        if (st->cfg.drs == 0u && st->drs_max_pct > 0u && st->drs_pct != st->drs_max_pct) {
            g_drs_low_streak = 0;
            g_drs_high_streak = 0;
            push_drs_scale_to_game(st, st->drs_max_pct);
        }
    }
    if (g_io.log_fn) g_io.log_fn("INFO", "vt: saved config to %s", VT_CONFIG_PATH);
    if (g_io.on_cfg_change) g_io.on_cfg_change(&st->cfg, 1);
}

int vt_bridge_init(const struct vt_bridge_io *io, struct vt_config *out_cfg,
                   char *out_url, size_t url_cap) {
    char ip[64];
    if (io) g_io = *io;
    memset(&g_st, 0, sizeof(g_st));
    g_st.lfc_rate           = -1;
    g_st.vrr_on             = -1;
    g_st.auto_lod           = 1.00f;
    g_st.on_live_update     = on_live_update_cb;
    g_st.on_camera_update   = on_camera_update_cb;
    g_st.on_lod_lock_update = on_lod_lock_update_cb;
    g_st.on_config_save     = on_config_save_cb;

    if (vt_config_load(&g_st.cfg, VT_CONFIG_PATH) != 0) {
        if (vt_config_load(&g_st.cfg, VT_LEGACY_PATH) == 0) {
            if (g_io.log_fn)
                g_io.log_fn("INFO", "vt: migrated legacy settings from %s", VT_LEGACY_PATH);
        }
        vt_config_save(&g_st.cfg, VT_CONFIG_PATH);
    }
    g_st.lod_lock     = g_st.cfg.lod_lock; /* the saved Anti-Downgrade switches (#67) */
    g_st.sky_fix      = g_st.cfg.sky_fix;
    g_st.quality_lock = g_st.cfg.quality_lock;
    vt_sliders_from_preset(&g_st.sliders, g_st.cfg.preset);
    if (g_st.cfg.sliders_custom) {
        g_st.sliders.saturation  = g_st.cfg.sl_saturation;
        g_st.sliders.contrast    = g_st.cfg.sl_contrast;
        g_st.sliders.exposure    = g_st.cfg.sl_exposure;
        g_st.sliders.bloom       = g_st.cfg.sl_bloom;
        g_st.sliders.neon_boost  = g_st.cfg.sl_neon_boost;
        g_st.sliders.black_level = g_st.cfg.sl_black_level;
        g_st.sliders.hdr_white   = g_st.cfg.sl_hdr_white;
        g_st.sliders.color_temp  = g_st.cfg.sl_color_temp;
        g_st.sliders.shadow_dist = g_st.cfg.sl_shadow_dist;
        g_st.sliders.lod_mult    = g_st.cfg.sl_lod_mult;
        vt_sliders_clamp(&g_st.sliders);
    }
    g_st.sliders.no_vignette  = g_st.cfg.no_vignette ? 1u : 0u;
    g_st.sliders.no_grain     = g_st.cfg.no_grain ? 1u : 0u;
    g_st.sliders.no_ca        = g_st.cfg.no_ca ? 1u : 0u;
    g_st.sliders.no_lens_dist = g_st.cfg.no_lens_dist ? 1u : 0u;
    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
    vt_camera_defaults(&g_st.cam);
    vt_camera_build_shm(&g_st.cam_shm, &g_st.cam);

    g_srv_fd = vt_web_start((uint16_t)g_st.cfg.web_port);
    vt_web_get_local_ip(ip, sizeof(ip));
    if (g_srv_fd >= 0) {
        if (out_url && url_cap > 0)
            snprintf(out_url, url_cap, "http://%s:%u", ip, g_st.cfg.web_port);
        if (g_io.log_fn)
            g_io.log_fn("OK", "vt: Web UI listening on http://%s:%u", ip, g_st.cfg.web_port);
    } else {
        if (out_url && url_cap > 0)
            out_url[0] = '\0';
        if (g_io.log_fn)
            g_io.log_fn("WARN", "vt: failed to bind Web UI port %u", g_st.cfg.web_port);
    }

    vt_mediatile_setup((uint16_t)g_st.cfg.web_port, g_io.log_fn);
    g_last_fps_ms = now_ms();
    g_last_poll_ms = g_last_fps_ms;
    g_rebind_due_ms = 0;
    if (out_cfg) *out_cfg = g_st.cfg;
    return (g_srv_fd >= 0) ? 0 : -1;
}

void vt_bridge_set_sysinfo(int is_pro, uint32_t fw_ver) {
    g_st.is_pro = is_pro ? 1 : 0;
    g_st.fw_ver = fw_ver;
}

void vt_bridge_set_compat(int hz120_active, int fg_cave_conflict, const char *title_id) {
    g_st.hz120_active     = hz120_active ? 1 : 0;
    g_st.fg_cave_conflict = fg_cave_conflict ? 1 : 0;
    if (title_id && title_id[0]) {
        snprintf(g_st.title_id, sizeof(g_st.title_id), "%s", title_id);
    }
}

void vt_bridge_set_drs_bounds(uint32_t boot_res_pct, uint32_t output_res) {
    g_st.drs_max_pct = boot_res_pct;
    g_st.drs_pct     = boot_res_pct;
    g_st.drs_out_res = output_res;
    g_drs_low_streak = 0;
    g_drs_high_streak = 0;
    g_drs_manual_lock = 0;
}

void vt_bridge_attach_ex(uint32_t pid, uint64_t base, int xom_mode) {
    g_st.game_pid      = (int)pid;
    g_st.game_base     = base;
    g_st.game_attached = 1;
    g_st.xom_mode      = xom_mode ? 1 : 0;
    g_st.xom_applied_lock = 0u;
    g_last_fc          = 0;
    g_last_exec_cnt    = 0;
    g_low_streak       = 0;
    g_sky_fix_owned    = 0;
    g_lod_lock_owned   = 0;
    g_quality_lock_owned = 0;
    g_high_streak      = 0;
    g_minigame_30_active  = 0;
    g_drs_manual_lock     = 0;
    g_pause_120_active    = 0;
    g_pad_combo_held      = 0u;
    g_pad_shortcut_hooked = 0;
    g_last_shortcut_ms    = 0;
    g_last_xom_ms         = 0;
    g_xom_last_logged_us  = 0u;
    g_xom_last_logged_lock = 0xffu;
    g_xom_lod_owned       = 0;
    g_xom_last_logged_lod = 0u;
    g_xom_fwtimer_rva     = 0u;
    g_xom_cand_rva        = 0u;
    g_xom_cand_fc         = 0u;
    g_xom_cand_ms         = 0u;
    g_xom_last_fc         = 0u;
    g_xom_scan_ms         = 0;
    g_xom_scan_lo         = 0u;
    g_xom_scan_hi         = 0u;
    g_xom_scan_bounds_set = 0;
    g_xom_gfx_ptr_rva     = 0u;
    g_xom_gfx_mgr_va      = 0ull;
    memset(&g_xom_gfx_stock, 0, sizeof(g_xom_gfx_stock));
    g_xom_last_gfx_cfg.low_shadows     = g_st.cfg.low_shadows;
    g_xom_last_gfx_cfg.low_reflections = g_st.cfg.low_reflections;
    g_xom_last_gfx_cfg.low_volumetric  = g_st.cfg.low_volumetric;
    g_xom_last_gfx_cfg.low_bvh         = g_st.cfg.low_bvh;
    g_xom_last_gfx_cfg.pro_rt_half     = g_st.cfg.pro_rt_half;
    g_xom_last_gfx_cfg.res_pct         = g_st.cfg.res_pct;
    g_xom_gfx_scan_ms     = 0;
    g_xom_gfx_dirty       = 0;
    g_xom_gfx_owned       = 0;
    g_xom_res_live        = 0;
    g_xom_gfx_reapply_check = 0;
    g_last_fps_ms      = now_ms();
    /* Flush any pending debounced slider/toggle save before rebuilding SHM for the detected profile */
    if (g_cfg_save_dirty) {
        g_cfg_save_dirty = 0;
        vt_config_save(&g_st.cfg, VT_CONFIG_PATH);
    }
    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
    if (g_st.xom_mode) {
        g_tc_hook_rc  = VT_HOOK_ALREADY;
        g_fov_hook_rc = VT_HOOK_ALREADY;
        g_asp_hook_rc = VT_HOOK_ALREADY;
        xom_keepalive_tick(&g_st);
    } else {
        install_timecycle_hook(&g_st);
        push_camera_to_game(&g_st);
        push_fg_ctrl_to_game(&g_st);
        if (g_st.lod_lock || g_st.sky_fix || g_st.quality_lock)
            apply_antidowngrade_to_game(&g_st);
    }
    {
        char warn[256];
        if (vt_check_compat(&g_st.cfg, g_st.is_pro, warn, sizeof(warn)) != 0u && g_io.log_fn)
            g_io.log_fn("INFO", "vt: compat notice: %s", warn);
    }
}

void vt_bridge_set_fps_hold(uint32_t fps) {
    g_st.fps_hold = fps;
}

void vt_bridge_turn_off_fg(void) {
    g_st.cfg.fg = 0u;
    vt_config_save(&g_st.cfg, VT_CONFIG_PATH);
}

void vt_bridge_set_data_fg(int state, const struct data_fg_stats *s) {
    g_st.data_fg = state;
    if (state == 0)
        return;
    g_st.fg_reg_state = s->reg_state;
    g_st.fg_flips     = s->flips;
    g_st.fg_skips     = s->skips;
    g_st.fg_avg_dt_us = s->avg_us;
}

void vt_bridge_attach(uint32_t pid, uint64_t base) {
    vt_bridge_attach_ex(pid, base, 0);
}

void vt_bridge_detach(void) {
    g_st.game_attached = 0;
    g_st.game_pid      = 0;
    g_st.game_base     = 0;
    g_st.xom_mode      = 0;
    g_st.xom_applied_lock = 0u;
    g_st.fps_hold      = 0u;
    g_st.data_fg       = 0;
    g_st.live_fps      = 0.0f;
    g_st.auto_lod      = 1.00f;
    g_st.fg_flips      = 0u;
    g_st.fg_skips      = 0u;
    g_st.fg_avg_dt_us  = 0u;
    g_st.fg_rate       = 0u;
    g_st.fg_reg_state  = 0u;
    g_st.lfc_rate      = -1;
    g_st.lfc_changes   = 0u;
    g_st.hz120_active  = 0;
    g_st.fg_cave_conflict = 0;
    g_st.title_id[0]   = '\0';
    g_last_fc          = 0;
    g_last_exec_cnt    = 0;
    g_low_streak       = 0;
    g_sky_fix_owned    = 0;
    g_lod_lock_owned   = 0;
    g_quality_lock_owned = 0;
    g_high_streak      = 0;
    g_minigame_30_active  = 0;
    g_drs_manual_lock     = 0;
    g_pause_120_active    = 0;
    g_pad_combo_held      = 0u;
    g_pad_shortcut_hooked = 0;
    g_last_shortcut_ms    = 0;
    g_last_xom_ms         = 0;
    g_xom_last_logged_us  = 0u;
    g_xom_last_logged_lock = 0xffu;
    g_xom_lod_owned       = 0;
    g_xom_last_logged_lod = 0u;
    g_xom_fwtimer_rva     = 0u;
    g_xom_cand_rva        = 0u;
    g_xom_cand_fc         = 0u;
    g_xom_cand_ms         = 0u;
    g_xom_last_fc         = 0u;
    g_xom_scan_ms         = 0;
    g_xom_scan_lo         = 0u;
    g_xom_scan_hi         = 0u;
    g_xom_scan_bounds_set = 0;
    g_xom_gfx_ptr_rva     = 0u;
    g_xom_gfx_mgr_va      = 0ull;
    memset(&g_xom_gfx_stock, 0, sizeof(g_xom_gfx_stock));
    memset(&g_xom_last_gfx_cfg, 0, sizeof(g_xom_last_gfx_cfg));
    g_xom_gfx_scan_ms     = 0;
    g_xom_gfx_dirty       = 0;
    g_xom_gfx_owned       = 0;
    g_xom_res_live        = 0;
    g_xom_gfx_reapply_check = 0;
}

void vt_bridge_poll(int timeout_ms) {
    unsigned long pre_now = now_ms();
    if (g_last_poll_ms != 0 && pre_now > g_last_poll_ms && (pre_now - g_last_poll_ms) > 5000u) {
        /* Woke from PS5 Rest Mode: kernel invalidates listening sockets across sleep */
        if (g_srv_fd >= 0) {
            vt_web_stop(g_srv_fd);
            g_srv_fd = -1;
        }
        g_rebind_due_ms = pre_now + 2500u;
    }
    g_last_poll_ms = pre_now;

    if (g_srv_fd < 0 && g_rebind_due_ms != 0 && pre_now >= g_rebind_due_ms) {
        g_srv_fd = vt_web_start((uint16_t)g_st.cfg.web_port);
        if (g_srv_fd >= 0) {
            char ip[64];
            g_rebind_due_ms = 0;
            vt_web_get_local_ip(ip, sizeof(ip));
            if (g_io.log_fn)
                g_io.log_fn("OK", "vt: Web UI rebound after sleep on http://%s:%u", ip, g_st.cfg.web_port);
        } else {
            g_rebind_due_ms = pre_now + 2000u;
        }
    }

    if (g_srv_fd >= 0 && vt_web_poll(g_srv_fd, &g_st, timeout_ms) < 0) {
        vt_web_stop(g_srv_fd);
        g_srv_fd = -1;
        g_rebind_due_ms = pre_now + 1000u;
    }
    unsigned long now = now_ms();
    if (g_cfg_save_dirty && now >= g_cfg_save_due_ms) {
        g_cfg_save_dirty = 0;
        vt_config_save(&g_st.cfg, VT_CONFIG_PATH);
    }
    if (g_io.read_temps && (g_last_temp_ms == 0 || now - g_last_temp_ms >= 1000u)) {
        g_last_temp_ms = now;
        g_io.read_temps(&g_st.cpu_temp_c, &g_st.soc_temp_c);
    }
    if (g_io.read_vrr && !g_st.game_attached &&
        (g_last_vrr_ms == 0 || now - g_last_vrr_ms >= 5000u)) {
        g_last_vrr_ms = now;
        g_io.read_vrr(&g_st.vrr_on, &g_st.vrr_min_hz, &g_st.vrr_max_hz);
    }
    if (!g_st.game_attached || !g_io.read_mem) return;
    if (g_st.xom_mode) {
        xom_fps_tick(&g_st, now);
        if (g_last_xom_ms == 0 || now - g_last_xom_ms >= 250u) {
            g_last_xom_ms = now;
            xom_keepalive_tick(&g_st);
            xom_gfx_tick(&g_st, now);
        }
        return;
    }
    const struct vt_build_profile *prof = vt_profile_get();

    /* DualSense L1 + R1 + D-Pad / R3 in-game shortcuts (L2/R2 released):
     *   Down       : toggle 30 FPS Minigame Mode (when fps > 30)
     *   Left/Right : cycle the 16 ReShade presets live
     *   Up         : cycle FrameGen modes live
     *   R3         : cycle live render scale % (45%..boot res_pct, #101) */
    if (g_io.write_mem && g_st.cfg.shortcuts) {
        uint32_t btns = 0u;
        if (g_io.read_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->vt_pad_btn_rva,
                          (uint8_t *)&btns, sizeof(btns)) == 0) {
            uint32_t combo = ((btns & VT_PAD_SHOULDER_MASK) == VT_PAD_L1_R1_MASK)
                             ? (btns & VT_PAD_SHORTCUT_MASK) : 0u;
            uint32_t edge = combo & ~g_pad_combo_held;
            if (edge != 0u) {
                if ((edge & VT_PAD_DPAD_DOWN) && g_st.cfg.fps > 30u &&
                    (now - g_last_shortcut_ms >= 800u)) {
                    uint8_t auto_lock = 0xffu;
                    g_last_shortcut_ms = now;
                    g_minigame_30_active = !g_minigame_30_active;
                    if (!g_pause_120_active) {
                        uint32_t tgt_fps = g_minigame_30_active ? 30u : g_st.cfg.fps;
                        uint32_t ft_us = 1000000u / tgt_fps;
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_target_frametime_us_rva,
                                       (const uint8_t *)&ft_us, 4u);
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_requested_framelock_rva,
                                       &auto_lock, 1u);
                    }
                    if (g_minigame_30_active) {
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "minigame30: L1+R1+Down -> 30 FPS");
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: Minigame Mode (30 FPS)\nPress L1+R1+Down to restore");
                    } else {
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "minigame30: L1+R1+Down -> restored %u FPS", g_st.cfg.fps);
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: Restored %u FPS", g_st.cfg.fps);
                    }
                } else if ((edge & (VT_PAD_DPAD_LEFT | VT_PAD_DPAD_RIGHT)) &&
                           (now - g_last_shortcut_ms >= 350u)) {
                    uint32_t next_p = (edge & VT_PAD_DPAD_RIGHT)
                        ? ((g_st.cfg.preset + 1u) % VT_PRESET_COUNT)
                        : ((g_st.cfg.preset + VT_PRESET_COUNT - 1u) % VT_PRESET_COUNT);
                    g_last_shortcut_ms = now;
                    g_st.cfg.preset = next_p;
                    vt_sliders_from_preset(&g_st.sliders, next_p);
                    g_st.cfg.sliders_custom = 0u;
                    g_st.cfg.no_vignette    = g_st.sliders.no_vignette ? 1u : 0u;
                    g_st.cfg.no_grain       = g_st.sliders.no_grain ? 1u : 0u;
                    g_st.cfg.no_ca          = g_st.sliders.no_ca ? 1u : 0u;
                    g_st.cfg.no_lens_dist   = g_st.sliders.no_lens_dist ? 1u : 0u;
                    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
                    push_shm_to_game(&g_st);
                    g_cfg_save_dirty  = 1;
                    g_cfg_save_due_ms = now + 500u;
                    if (g_io.log_fn)
                        g_io.log_fn("INFO", "shortcuts: L1+R1+%s -> preset %u (%s)",
                                    (edge & VT_PAD_DPAD_RIGHT) ? "Right" : "Left",
                                    next_p, vt_preset_name(next_p));
                    if (g_io.notify_fn)
                        g_io.notify_fn("ViceTuner: Preset %u/%u\n%s",
                                       next_p + 1u, VT_PRESET_COUNT, vt_preset_name(next_p));
                } else if ((edge & VT_PAD_DPAD_UP) && (now - g_last_shortcut_ms >= 800u)) {
                    g_last_shortcut_ms = now;
                    if (g_st.fg_reg_state != 0u && g_st.cfg.fg != 0u) {
                        static const char *const mnames[4] = { "Low-Latency 2x", "Smooth 2x", "Smooth 3x", "MOTION 2x" };
                        /* Keep 2 reserved for Smooth 3x on 120 Hz panels. */
                        const uint32_t next[] = {1u, 3u, 0u, g_st.hz120_active ? 2u : 0u};
                        g_st.cfg.fg_mode = next[g_st.cfg.fg_mode & 3u];
                        if (!g_pause_120_active)
                            push_fg_ctrl_to_game(&g_st);
                        g_cfg_save_dirty  = 1;
                        g_cfg_save_due_ms = now + 500u;
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "shortcuts: L1+R1+Up -> FG mode %s", mnames[g_st.cfg.fg_mode]);
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: FrameGen -> %s", mnames[g_st.cfg.fg_mode]);
                    } else if (g_io.notify_fn) {
                        g_io.notify_fn("ViceTuner: FrameGen is OFF\nEnable in Web UI before launch");
                    }
                } else if ((edge & VT_PAD_R3) && (now - g_last_shortcut_ms >= 350u)) {
                    g_last_shortcut_ms = now;
                    if (g_st.drs_max_pct == 0u) {
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: Live Render Scale\nSet Render Scale > 0%% before launch");
                    } else if (g_st.drs_max_pct <= 45u) {
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: Render Scale 45%%\nRaise boot Render Scale to cycle higher");
                    } else {
                        uint32_t cur_p = g_st.drs_pct ? g_st.drs_pct : g_st.drs_max_pct;
                        uint32_t next_p = next_live_res_pct(cur_p, g_st.drs_max_pct);
                        uint32_t rw = push_drs_scale_to_game(&g_st, next_p);
                        uint32_t rh = (rw * 9u) / 16u;
                        g_drs_manual_lock = 1;
                        g_drs_low_streak = 0;
                        g_drs_high_streak = 0;
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "shortcuts: L1+R1+R3 -> live render scale %u%% (%ux%u, max %u%%)",
                                        next_p, rw, rh, g_st.drs_max_pct);
                        if (g_io.notify_fn)
                            g_io.notify_fn("ViceTuner: Render Scale %u%% (%ux%u)\nL1+R1+R3 to cycle (max %u%%)",
                                           next_p, rw, rh, g_st.drs_max_pct);
                    }
                }
            }
            g_pad_combo_held = combo;
        }
    } else {
        g_pad_combo_held = 0u;
    }

    if (now - g_last_fps_ms < 500u) return;
    unsigned long dt = now - g_last_fps_ms;
    g_last_fps_ms = now;

    uint64_t fc = 0;
    if (g_io.read_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->vt_tc_shm_rva,
                      (uint8_t *)&fc, sizeof(fc)) != 0)
        return;

    g_st.shm.frame_count = fc;
    if (g_last_fc == 0 && fc > 0) {
        apply_antidowngrade_to_game(&g_st);
        push_shm_to_game(&g_st);
        push_camera_to_game(&g_st);
    }
    if (g_last_fc > 0 && fc >= g_last_fc && dt > 0) {
        uint64_t dfc = fc - g_last_fc;
        g_st.live_fps = (float)dfc * 1000.0f / (float)dt;
        /* Universal Auto 120 FPS in Pause/Map menu on 120 Hz displays (works in
         * FG, VRR LFC, and plain native modes — TAA2U/PSSR 3D upscaler stops in
         * Pause/Map while Timecycle keeps ticking, and resumes immediately in gameplay). */
        if (g_st.hz120_active &&
            (g_pause_120_active || (g_st.cfg.fps > 0u && g_st.cfg.fps < 120u)) &&
            g_io.write_mem) {
            uint32_t exec_now = 0u;
            if (g_io.read_mem((uint32_t)g_st.game_pid,
                              g_st.game_base + prof->fg_rt_ctx_rva + offsetof(struct fg_rt_ctx, exec_count),
                              (uint8_t *)&exec_now, sizeof(exec_now)) == 0) {
                if (g_last_exec_cnt > 0u && exec_now >= g_last_exec_cnt && exec_now > 60u) {
                    uint32_t exec_dt = exec_now - g_last_exec_cnt;
                    if (!g_pause_120_active && g_st.cfg.fps > 0u && g_st.cfg.fps < 120u &&
                        exec_dt <= 2u && g_st.live_fps >= 15.0f) {
                        uint32_t ft120 = 8333u;
                        uint8_t auto_lock = 0xffu;
                        g_pause_120_active = 1;
                        if (g_st.lfc_rate >= 0 || (g_st.cfg.lfc && !g_st.cfg.fg)) {
                            uint32_t lfc_off = 1u;
                            g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->lfc_rt_ctx_rva,
                                           (const uint8_t *)&lfc_off, sizeof(lfc_off));
                        }
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_target_frametime_us_rva,
                                       (const uint8_t *)&ft120, 4u);
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_requested_framelock_rva,
                                       &auto_lock, 1u);
                        if (g_st.fg_reg_state != 0u)
                            push_fg_ctrl_to_game(&g_st);
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "pause120: Pause/Map -> 120 FPS (exec_dt=%u)",
                                        (unsigned)exec_dt);
                    } else if (g_pause_120_active && exec_dt >= 5u) {
                        uint32_t restore_fps = g_minigame_30_active ? 30u : (g_st.cfg.fps ? g_st.cfg.fps : 60u);
                        uint32_t ft_user = 1000000u / restore_fps;
                        uint8_t auto_lock = 0xffu;
                        g_pause_120_active = 0;
                        if (g_st.fg_reg_state != 0u && g_io.read_mem) {
                            uint64_t fg_buf_va = 0ull;
                            uint64_t buf_va_addr = g_st.game_base + prof->fg_rt_ctx_rva + offsetof(struct fg_rt_ctx, fg_buf_va);
                            if (g_io.read_mem((uint32_t)g_st.game_pid, buf_va_addr,
                                            (uint8_t *)&fg_buf_va, sizeof(fg_buf_va)) == 0 && fg_buf_va != 0ull) {
                                uint32_t zero32 = 0u;
                                uint32_t unk_wait = FG_SCHED_WAIT_UNKNOWN;
                                uint64_t sched_va = fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF;
                                g_io.write_mem((uint32_t)g_st.game_pid, sched_va + offsetof(struct fg_pace_ctl, seen),
                                               (const uint8_t *)&zero32, sizeof(zero32));
                                g_io.write_mem((uint32_t)g_st.game_pid, sched_va + offsetof(struct fg_pace_ctl, prev_wait_us),
                                               (const uint8_t *)&unk_wait, sizeof(unk_wait));
                                g_io.write_mem((uint32_t)g_st.game_pid, sched_va + offsetof(struct fg_pace_ctl, paced_frame_us),
                                               (const uint8_t *)&zero32, sizeof(zero32));
                            }
                        }
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_target_frametime_us_rva,
                                       (const uint8_t *)&ft_user, 4u);
                        g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->g_requested_framelock_rva,
                                       &auto_lock, 1u);
                        if (g_st.fg_reg_state != 0u)
                            push_fg_ctrl_to_game(&g_st);
                        if (g_st.lfc_rate >= 0 || (g_st.cfg.lfc && !g_st.cfg.fg)) {
                            uint32_t lfc_on = 0u;
                            g_io.write_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->lfc_rt_ctx_rva,
                                           (const uint8_t *)&lfc_on, sizeof(lfc_on));
                        }
                        if (g_io.log_fn)
                            g_io.log_fn("INFO", "pause120: Gameplay -> restored %u FPS (exec_dt=%u)",
                                        restore_fps, (unsigned)exec_dt);
                    }
                }
                g_last_exec_cnt = exec_now;
            }
        }
        /* Hook DualSense shortcuts when FG is OFF (works on both 60 Hz and 120 Hz, any FPS) */
        if (!g_pad_shortcut_hooked && g_st.fg_reg_state == 0u && fc >= 60u && g_io.hook_pad_fn)
            g_pad_shortcut_hooked = g_io.hook_pad_fn((uint32_t)g_st.game_pid, g_st.game_base);
        if (g_st.cfg.auto_fps == 40u || g_st.cfg.auto_fps == 60u) {
            float target = (float)g_st.cfg.auto_fps;
            if (g_st.live_fps < target - 3.0f) {
                g_high_streak = 0;
                if (++g_low_streak >= 3 && g_st.auto_lod > 0.55f) {
                    g_st.auto_lod -= 0.05f;
                    g_low_streak = 0;
                    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
                    push_shm_to_game(&g_st);
                }
            } else if (g_st.live_fps >= target - 0.5f) {
                g_low_streak = 0;
                if (++g_high_streak >= 8 && g_st.auto_lod < 1.00f) {
                    g_st.auto_lod += 0.05f;
                    if (g_st.auto_lod > 1.00f) g_st.auto_lod = 1.00f;
                    g_high_streak = 0;
                    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
                    push_shm_to_game(&g_st);
                }
            }
        }
        /* Dynamic Resolution Scaling (DRS): smoothly scales down within boot VRAM ceiling.
         * Clamp DRS target to <= cfg.fps (#95) so e.g. drs=60 with fps=40 never forces
         * permanent downscaling below boot res_pct (which shifts planar mirror viewports). */
        if (g_st.cfg.drs > 0u && !g_drs_manual_lock && g_st.drs_max_pct >= 47u) {
            uint32_t eff_drs = g_st.cfg.drs;
            if (g_st.cfg.fps > 0u && eff_drs > g_st.cfg.fps)
                eff_drs = g_st.cfg.fps;
            float target = (float)eff_drs;
            uint32_t floor_pct = (g_st.drs_max_pct > 60u) ? (g_st.drs_max_pct - 15u) : 45u;
            if (floor_pct < 45u) floor_pct = 45u;
            if (g_st.live_fps < target - 2.5f) {
                int sharp_drop = (g_st.live_fps < target - 5.0f);
                g_drs_high_streak = 0;
                if ((sharp_drop || ++g_drs_low_streak >= 2) && g_st.drs_pct > floor_pct) {
                    uint32_t step = sharp_drop ? 4u : 2u;
                    uint32_t next_pct = (g_st.drs_pct >= floor_pct + step) ? (g_st.drs_pct - step) : floor_pct;
                    g_drs_low_streak = 0;
                    push_drs_scale_to_game(&g_st, next_pct);
                }
            } else if (g_st.live_fps >= target - 0.5f) {
                g_drs_low_streak = 0;
                if (++g_drs_high_streak >= 6 && g_st.drs_pct < g_st.drs_max_pct) {
                    uint32_t next_pct = (g_st.drs_pct + 2u <= g_st.drs_max_pct) ? (g_st.drs_pct + 2u) : g_st.drs_max_pct;
                    g_drs_high_streak = 0;
                    push_drs_scale_to_game(&g_st, next_pct);
                }
            }
        }
    }
    g_last_fc = fc;

    /* Sample live FrameGen telemetry from FG_RT_CTX_RVA if active */
    {
        struct fg_rt_ctx fctx;
        if (g_io.read_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->fg_rt_ctx_rva,
                          (uint8_t *)&fctx, sizeof(fctx)) == 0 &&
            fctx.reg_state != 0u) {
            g_st.fg_flips     = fctx.fg_flip_cnt;
            g_st.fg_skips     = fctx.fg_skip_cnt;
            g_st.fg_avg_dt_us = fctx.avg_dt_us;
            g_st.fg_rate      = (uint32_t)fctx.game_flip_rate;
            g_st.fg_reg_state = fctx.reg_state;
            if (fctx.exec_mode == 5u)
                g_st.is_pro = 1; /* PSSR active -> definitely PS5 Pro */
            if (g_st.vrr_on < 0 && fctx.fg_buf_va != 0ull) {
                struct fg_pace_ctl sched;
                if (g_io.read_mem((uint32_t)g_st.game_pid,
                                  fctx.fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF,
                                  (uint8_t *)&sched, sizeof(sched)) == 0 &&
                    sched.vrr_probed && sched.vrr_on >= 0) {
                    g_st.vrr_on     = sched.vrr_on;
                    g_st.vrr_min_hz = sched.vrr_min_hz;
                    g_st.vrr_max_hz = sched.vrr_max_hz;
                }
            }
        }
    }

    /* Sample live LFC telemetry from LFC_RT_CTX_RVA if active */
    {
        struct lfc_rt_ctx lctx;
        g_st.lfc_rate = -1;
        if (g_io.read_mem((uint32_t)g_st.game_pid, g_st.game_base + prof->lfc_rt_ctx_rva,
                          (uint8_t *)&lctx, sizeof(lctx)) == 0 &&
            lctx.flips != 0u && !lctx.off) {
            g_st.lfc_rate    = lctx.held_rate >= 0 ? lctx.held_rate : lctx.game_flip_rate;
            g_st.lfc_changes = lctx.rate_changes;
        }
    }
}

void vt_bridge_shutdown(void) {
    vt_web_stop(g_srv_fd);
    g_srv_fd = -1;
}

void vt_bridge_reload_config(void) {
    /* Flush pending debounced Visuals toggle/slider save so launching the game never reverts it */
    if (g_cfg_save_dirty) {
        g_cfg_save_dirty = 0;
        vt_config_save(&g_st.cfg, VT_CONFIG_PATH);
    }
    vt_config_load(&g_st.cfg, VT_CONFIG_PATH);
    g_st.lod_lock     = g_st.cfg.lod_lock;
    g_st.sky_fix      = g_st.cfg.sky_fix;
    g_st.quality_lock = g_st.cfg.quality_lock;
    vt_sliders_from_preset(&g_st.sliders, g_st.cfg.preset);
    if (g_st.cfg.sliders_custom) {
        g_st.sliders.saturation  = g_st.cfg.sl_saturation;
        g_st.sliders.contrast    = g_st.cfg.sl_contrast;
        g_st.sliders.exposure    = g_st.cfg.sl_exposure;
        g_st.sliders.bloom       = g_st.cfg.sl_bloom;
        g_st.sliders.neon_boost  = g_st.cfg.sl_neon_boost;
        g_st.sliders.black_level = g_st.cfg.sl_black_level;
        g_st.sliders.hdr_white   = g_st.cfg.sl_hdr_white;
        g_st.sliders.color_temp  = g_st.cfg.sl_color_temp;
        g_st.sliders.shadow_dist = g_st.cfg.sl_shadow_dist;
        g_st.sliders.lod_mult    = g_st.cfg.sl_lod_mult;
        vt_sliders_clamp(&g_st.sliders);
    }
    g_st.sliders.no_vignette  = g_st.cfg.no_vignette ? 1u : 0u;
    g_st.sliders.no_grain     = g_st.cfg.no_grain ? 1u : 0u;
    g_st.sliders.no_ca        = g_st.cfg.no_ca ? 1u : 0u;
    g_st.sliders.no_lens_dist = g_st.cfg.no_lens_dist ? 1u : 0u;
    vt_build_shm(&g_st.shm, g_st.cfg.preset, &g_st.sliders, g_st.auto_lod);
}

const struct vt_config *vt_bridge_config(void) {
    return &g_st.cfg;
}
