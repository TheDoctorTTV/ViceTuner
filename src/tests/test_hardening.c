/* test_hardening.c -- Host ASan/UBSan fault-injection tests for transactional
 * hook installation, heap rollback state machine, pause120/Web UI guards,
 * ABI/bit-packing contracts, fg_host helpers, and feature compatibility layer. */
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "build_profile.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "heap_patch.h"
#include "lfc_runtime.h"
#include "patch_data.h"
#include "proc_io.h"
#include "skip_intro.h"
#include "vt_bridge.h"
#include "vt_camera.h"
#include "vt_config.h"
#include "vt_mediatile.h"
#include "vt_timecycle.h"

/* Pull in fg_host.c under HOST_TEST so its pure & proc_io-based helpers are
 * exercised directly under ASan/UBSan without altering CI link flags. */
#include "fg_host.c"

extern int      vt_bridge_pause120_active(void);
extern uint32_t vt_pack_fg_pp_flags(const struct vt_config *cfg);
extern void     vt_bridge_test_rewind_fps_clock(unsigned long ms);

/* ---- Compile-time ABI & scratchpad layout assertions (P2-7) ---- */
_Static_assert(sizeof(struct fg_rt_ctrl) == 16u, "fg_rt_ctrl size");
_Static_assert(sizeof(struct fg_rt_syms) == 8848u, "fg_rt_syms size");
_Static_assert(sizeof(struct fg_rt_ctx) == 256u, "fg_rt_ctx size");
_Static_assert(FG_RT_CTX_RVA + sizeof(struct fg_rt_ctx) <= LFC_RT_CTX_RVA,
               "fg_rt_ctx overlaps lfc_rt_ctx");
_Static_assert(FG_SCHED_OFF + sizeof(struct fg_pace_ctl) <= FG_DESC0_OFF,
               "fg_pace_ctl overlaps FG_DESC0_OFF");
_Static_assert(FG_DESC0_OFF + 256u <= FG_DESC1_OFF,
               "FG_DESC0_OFF overlaps FG_DESC1_OFF");
_Static_assert(FG_DESC1_OFF + 256u <= FG_SHADER_OFF,
               "FG_DESC1_OFF overlaps FG_SHADER_OFF");
_Static_assert(FG_SHADER_OFF + sizeof(((struct fg_rt_syms *)0)->shader_code) <= FG_CB0_OFF,
               "shader_code overlaps FG_CB0_OFF");
_Static_assert(FG_CB0_OFF + 4096u <= FG_CB1_OFF,
               "FG_CB0_OFF overlaps FG_CB1_OFF");
_Static_assert(FG_SCRATCH_OFF + FG_CB1_OFF + 4096u <= FG_BUF3_OFF,
               "FG scratchpad overlaps FG_BUF3_OFF");
_Static_assert(FG_PASS2_END_RVA < VT_TC_CAVE_RVA && FG_PASS2_END_RVA > FG_RT_CAVE_MIN_RVA,
               "FG Pass 2 cave end must stay strictly below VT_TC_CAVE_RVA");

/* ---- Mock process memory with programmable fault injection ---- */
#define MOCK_BASE         0x00400000ull
#define MOCK_SIZE         0x00010000u
#define MOCK_GOT_OFF      0x00004000u /* 16 KB: FORCE120_GOT_START..FORCE120_GOT_END */
#define MOCK_PAD_SYM_OFF  0x00008000u /* 8 B:   FG_RT_SYMS_RVA + fn_pad_read_state */
#define MOCK_CAVE_OFF     0x00009000u /* 8368B: FG_RT_CAVE_MIN_RVA..FG_PASS2_END_RVA */
#define MOCK_WFIX_CLS47   0x0000c300u /* 64 B:  wfix_classic1_rva (47 B classic weather) */
#define MOCK_WFIX_CLS4    0x0000c340u /* 16 B:  wfix_classic2_rva (4 B classic weather) */

static uint8_t g_mem[MOCK_SIZE];
static int g_fail_write_at_call = -1;     /* fail write_mem when call_idx == this */
static int g_fail_all_writes_from = -1;   /* fail all writes when call_idx >= this */
static int g_corrupt_write_at_call = -1;  /* silently write wrong byte (readback mismatch) */
static int g_write_calls = 0;

static void mock_reset(void) {
    memset(g_mem, 0, sizeof(g_mem));
    g_fail_write_at_call = -1;
    g_fail_all_writes_from = -1;
    g_corrupt_write_at_call = -1;
    g_write_calls = 0;
}

static int mock_read(uint32_t pid, uint64_t addr, uint8_t *out, uint32_t len) {
    (void)pid;
    if (addr < MOCK_BASE) return -1;
    uint64_t off = addr - MOCK_BASE;
    if (off + len > MOCK_SIZE) return -1;
    memcpy(out, g_mem + off, len);
    return 0;
}

static int mock_write(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
    int idx = g_write_calls++;
    (void)pid;
    if (addr < MOCK_BASE) return -1;
    uint64_t off = addr - MOCK_BASE;
    if (off + len > MOCK_SIZE) return -1;
    if (g_fail_write_at_call == idx ||
        (g_fail_all_writes_from >= 0 && idx >= g_fail_all_writes_from))
        return -1;
    memcpy(g_mem + off, data, len);
    if (g_corrupt_write_at_call == idx && len > 0u)
        g_mem[off] ^= 0xffu; /* simulate partial/corrupted write caught by readback */
    return 0;
}

/* ---- Mock proc_io for heap_patch.c and fg_host.c ---- */
static uint64_t map_mock_addr(uint64_t addr, uint32_t len) {
    const struct vt_build_profile *prof = vt_profile_get();
    unsigned i;
    uint64_t rva;
    if (addr < MOCK_BASE)
        return addr;
    rva = addr - MOCK_BASE;
    for (i = 0; i < 10; i++) {
        if (rva == prof->pool_rvas[i])
            return MOCK_BASE + (uint64_t)i * 8u;
    }
    if (rva >= prof->got_start_rva && rva + len <= prof->got_end_rva)
        return MOCK_BASE + MOCK_GOT_OFF + (rva - prof->got_start_rva);
    if (rva == prof->fg_rt_syms_rva + offsetof(struct fg_rt_syms, fn_pad_read_state) && len <= 8u)
        return MOCK_BASE + MOCK_PAD_SYM_OFF;
    if (rva >= prof->fg_rt_cave_min_rva && rva + len <= prof->fg_pass2_end_rva)
        return MOCK_BASE + MOCK_CAVE_OFF + (rva - prof->fg_rt_cave_min_rva);
    if (prof->wfix_classic1_rva && rva == prof->wfix_classic1_rva && len <= 64u)
        return MOCK_BASE + MOCK_WFIX_CLS47;
    if (prof->wfix_classic2_rva && rva == prof->wfix_classic2_rva && len <= 16u)
        return MOCK_BASE + MOCK_WFIX_CLS4;
    return addr;
}

int proc_read(uint32_t pid, uint64_t addr, uint8_t *out, uint32_t len) {
    return mock_read(pid, map_mock_addr(addr, len), out, len);
}

int proc_write(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
    return mock_write(pid, map_mock_addr(addr, len), data, len);
}

void logmsg(const char *lvl, const char *fmt, ...) {
    (void)lvl;
    (void)fmt;
}

int region_clean_or_matches(const uint8_t *cur, const uint8_t *want, size_t len) {
    size_t i;
    int all_zero = 1, all_cc = 1;
    if (!memcmp(cur, want, len))
        return 1;
    for (i = 0; i < len; i++) {
        if (cur[i] != 0x00) all_zero = 0;
        if (cur[i] != 0xcc) all_cc = 0;
    }
    return (all_zero || all_cc) ? 0 : -1;
}

int vt_mediatile_setup(uint16_t web_port,
                       void (*log_fn)(const char *lvl, const char *fmt, ...)) {
    (void)web_port; (void)log_fn; return 0;
}
int vt_web_get_local_ip(char *buf, size_t cap) {
    if (buf && cap) snprintf(buf, cap, "127.0.0.1"); return 0;
}

static int g_web_start_rc = -1;
static struct vt_state *g_captured_vt_state = NULL;

int vt_web_start(uint16_t port) { (void)port; return g_web_start_rc; }
int vt_web_poll(int srv_fd, struct vt_state *st, int timeout_ms) {
    (void)srv_fd; (void)timeout_ms;
    g_captured_vt_state = st;
    return 0;
}
void vt_web_stop(int srv_fd) { (void)srv_fd; }

/* ---- Tests for vt_install_cave_hook & vt_restore_hook_site ---- */
static void test_transactional_hooks(void) {
    static const uint8_t orig[8]  = { 0x48, 0x8b, 0x05, 0x11, 0x22, 0x33, 0x44, 0x90 };
    static const uint8_t patch[8] = { 0xe8, 0xaa, 0xbb, 0xcc, 0xdd, 0x90, 0x90, 0x90 };
    static const uint8_t cave[16] = { 0x51, 0x52, 0x90, 0x90, 0x5a, 0x59, 0xc3, 0x90,
                                      0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    const uint64_t site_va = MOCK_BASE + 0x1000u;
    const uint64_t cave_va = MOCK_BASE + 0x2000u;
    enum vt_hook_rc rc;

    /* 1. Happy path + idempotent re-install + clean restore */
    mock_reset();
    memcpy(g_mem + 0x1000u, orig, sizeof(orig));
    memset(g_mem + 0x2000u, 0x90, sizeof(cave)); /* clean NOP cave */
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_OK);
    assert(memcmp(g_mem + 0x2000u, cave, sizeof(cave)) == 0);
    assert(memcmp(g_mem + 0x1000u, patch, sizeof(patch)) == 0);

    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_ALREADY);

    rc = vt_restore_hook_site(mock_read, mock_write, 1, site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_OK);
    assert(memcmp(g_mem + 0x1000u, orig, sizeof(orig)) == 0);

    /* 2. Original byte mismatch -> refuse without touching cave */
    mock_reset();
    memset(g_mem + 0x1000u, 0xde, sizeof(orig));
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_MISMATCH);
    assert(g_write_calls == 0);

    /* 3. Occupied cave -> refuse without touching site */
    mock_reset();
    memcpy(g_mem + 0x1000u, orig, sizeof(orig));
    g_mem[0x2004u] = 0xeb; /* another patch occupies cave */
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_CAVE_BUSY);
    assert(memcmp(g_mem + 0x1000u, orig, sizeof(orig)) == 0);

    /* 4. Corrupted cave write (readback mismatch) -> cave rolled back, site untouched */
    mock_reset();
    memcpy(g_mem + 0x1000u, orig, sizeof(orig));
    memset(g_mem + 0x2000u, 0xcc, sizeof(cave));
    g_corrupt_write_at_call = 0; /* corrupt cave write */
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_WRITE_FAIL);
    assert(memcmp(g_mem + 0x1000u, orig, sizeof(orig)) == 0);
    for (size_t i = 0; i < sizeof(cave); i++)
        assert(g_mem[0x2000u + i] == 0xcc);

    /* 5. Jump site write fails after cave succeeded -> BOTH site and cave rolled back */
    mock_reset();
    memcpy(g_mem + 0x1000u, orig, sizeof(orig));
    memset(g_mem + 0x2000u, 0x00, sizeof(cave));
    g_fail_write_at_call = 1; /* call 0 = cave succeeds, call 1 = site fails */
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_WRITE_FAIL);
    assert(memcmp(g_mem + 0x1000u, orig, sizeof(orig)) == 0);
    for (size_t i = 0; i < sizeof(cave); i++)
        assert(g_mem[0x2000u + i] == 0x00);

    /* 6. Rollback failure -> returns VT_HOOK_ROLLBACK_FAIL */
    mock_reset();
    memcpy(g_mem + 0x1000u, orig, sizeof(orig));
    g_fail_all_writes_from = 1; /* cave writes, site fails, rollback writes also fail */
    rc = vt_install_cave_hook(mock_read, mock_write, 1,
                              cave_va, cave, sizeof(cave),
                              site_va, orig, patch, sizeof(orig));
    assert(rc == VT_HOOK_ROLLBACK_FAIL);
}

/* ---- Tests for heap_patch.c rollback state machine ---- */
static void init_mock_pool(uint64_t val) {
    unsigned i;
    for (i = 0; i < 10; i++)
        memcpy(g_mem + i * 8u, &val, 8);
}

static void test_heap_rollback(void) {
    uint64_t pool_new = POOL_STOCK - 0x04000000ull;
    unsigned i;

    /* 1. Happy path -> HEAP_OP_COMMITTED */
    mock_reset();
    heap_reset_op_state();
    init_mock_pool(POOL_STOCK);
    assert(write_main_pool(1, MOCK_BASE, pool_new, "test_ok") == 1);
    assert(heap_last_op_state() == HEAP_OP_COMMITTED);
    for (i = 0; i < 10; i++) {
        uint64_t v = 0;
        memcpy(&v, g_mem + i * 8u, 8);
        assert(v == pool_new);
    }

    /* 2. Mid-write failure on slot 5 -> rolls back slots 0..5 cleanly */
    mock_reset();
    heap_reset_op_state();
    init_mock_pool(POOL_STOCK);
    g_fail_write_at_call = 5;
    assert(write_main_pool(1, MOCK_BASE, pool_new, "test_rb") == 0);
    assert(heap_last_op_state() == HEAP_OP_ROLLBACK);
    for (i = 0; i < 10; i++) {
        uint64_t v = 0;
        memcpy(&v, g_mem + i * 8u, 8);
        assert(v == POOL_STOCK);
    }

    /* 3. Rollback failure -> HEAP_OP_FAILED_RECOVERY blocks subsequent writes */
    mock_reset();
    heap_reset_op_state();
    init_mock_pool(POOL_STOCK);
    g_fail_all_writes_from = 4; /* slot 4 fails, rollback writes also fail */
    assert(write_main_pool(1, MOCK_BASE, pool_new, "test_fail_rec") == 0);
    assert(heap_last_op_state() == HEAP_OP_FAILED_RECOVERY);
    g_fail_all_writes_from = -1;
    assert(write_main_pool(1, MOCK_BASE, pool_new, "test_blocked") == 0);
    assert(heap_last_op_state() == HEAP_OP_FAILED_RECOVERY);
    heap_reset_op_state();
}

/* ---- Tests for Feature Compatibility Layer ---- */
static void test_compat_layer(void) {
    struct vt_config cfg;
    char warn[256];
    uint32_t f;

    vt_config_defaults(&cfg);
    cfg.fg = 1u;
    cfg.base_highres = 1u;
    cfg.fg_depth_fx = 1u;
    cfg.fg_sharpness = 0u;
    cfg.fps = 40u;
    cfg.drs = 60u;
    cfg.res_pct = 0u;
    cfg.lfc = 1u;
    cfg.lod_lock = 1u;

    f = vt_check_compat(&cfg, 0, warn, sizeof(warn));
    assert(f & VT_COMPAT_FG_BASE_HIGHRES);
    assert(f & VT_COMPAT_DEPTH_FX_NO_SHARP);
    assert(f & VT_COMPAT_DRS_EXCEEDS_FPS);
    assert(f & VT_COMPAT_DRS_NO_RES);
    assert(f & VT_COMPAT_LFC_WITH_FG);
    assert(f & VT_COMPAT_LOD_LOCK_WARN);
    assert(warn[0] != '\0');

    /* On PS5 Pro, base_highres flag does not fire; >90% pro_highres warns about OOM */
    cfg.pro_highres = 1u;
    cfg.res_pct = 100u;
    cfg.output_res = 0u;
    f = vt_check_compat(&cfg, 1, warn, sizeof(warn));
    assert(!(f & VT_COMPAT_FG_BASE_HIGHRES));
    assert(f & VT_COMPAT_PRO_100_OOM);
    cfg.res_pct = 90u;
    f = vt_check_compat(&cfg, 1, warn, sizeof(warn));
    assert(!(f & VT_COMPAT_PRO_100_OOM));
}

/* ---- Tests for pp_flags bit packing <-> fg_runtime.c dt[51] unpacking ---- */
static void test_pp_flags_abi(void) {
    static const uint32_t sharps[] = { 0u, 35u, 100u, 255u };
    static const uint32_t dfxs[]   = { 0u, 1u, 2u, 3u };
    static const uint32_t dofs[]   = { 0u, 42u, 100u, 255u };
    static const uint32_t refs[]   = { 0u, 1u };
    static const uint32_t bidis[]  = { 0u, 1u, 2u, 3u, 4u };
    size_t is, id, ifo, ir, ib;
    for (unsigned mode = 0; mode <= 3; mode++) {
        struct vt_config opts;
        vt_config_defaults(&opts);
        opts.fg_mode = mode;
        opts.fg_enhanced_hud = 1;
        assert((vt_pack_fg_pp_flags(&opts) >> 25) == (mode == 3 ? 3u : 0u));
        opts.fg_enhanced_hud = 0;
        assert((vt_pack_fg_pp_flags(&opts) >> 25) == (mode == 3 ? 1u : 0u));
    }

    for (is = 0; is < sizeof(sharps) / sizeof(sharps[0]); is++) {
        for (id = 0; id < sizeof(dfxs) / sizeof(dfxs[0]); id++) {
            for (ifo = 0; ifo < sizeof(dofs) / sizeof(dofs[0]); ifo++) {
                for (ir = 0; ir < sizeof(refs) / sizeof(refs[0]); ir++) {
                    struct vt_config cfg;
                    uint32_t pp;
                    vt_config_defaults(&cfg);
                    cfg.fg_sharpness = sharps[is];
                    cfg.fg_depth_fx  = dfxs[id];
                    cfg.fg_dof_focus = dofs[ifo];
                    cfg.reflex       = refs[ir];
                    pp = vt_pack_fg_pp_flags(&cfg);

                    assert((pp & 0xffu) == sharps[is]);
                    assert(((pp >> 8) & 0xffu) == dfxs[id]);
                    assert(((pp >> 16) & 0xffu) == dofs[ifo]);
                    assert(((pp >> 24) & 1u) == refs[ir]);
                    assert((pp & ~0x01ffffffu) == 0u);

                    for (ib = 0; ib < sizeof(bidis) / sizeof(bidis[0]); ib++) {
                        uint32_t bidi_mode = bidis[ib];
                        /* Exact dt[51] (+0xcc) unpacking from src/fg/fg_runtime.c:574-578 */
                        uint32_t dt51 = (bidi_mode & 3u)
                                      | ((bidi_mode & 4u) << 16)
                                      | ((pp & 0xffu) << 8)
                                      | (((pp >> 8) & 0x3u) << 16)
                                      | (((pp >> 16) & 0xffu) << 24);
                        assert((dt51 & 3u) == (bidi_mode & 3u));
                        assert(((dt51 >> 8) & 0xffu) == sharps[is]);
                        assert(((dt51 >> 16) & 3u) == (dfxs[id] & 3u));
                        assert(((dt51 >> 18) & 1u) == ((bidi_mode >> 2) & 1u));
                        assert(((dt51 >> 24) & 0xffu) == dofs[ifo]);
                        /* Bits [7:2] and [23:19] stay zero (reflex bit 24 never leaks into dt[51]) */
                        assert((dt51 & 0x00f800fcu) == 0u);
                    }
                }
            }
        }
    }
}

/* ---- Tests for vt_bridge pause120 + Web UI POST /api/config + RELRO guard ---- */
struct vt_mock_game {
    struct vt_shm        tc_shm;
    struct vt_camera_shm cam_shm;
    struct fg_rt_ctrl    fg_ctrl;
    uint32_t             fg_syms_magic;
    struct fg_rt_ctx     fg_ctx;
    struct lfc_rt_ctx    lfc_ctx;
    uint32_t             target_ft_us;
    uint32_t             min_frame_sec;
    uint32_t             target_frame_sec;
    uint32_t             pad_btns;
    float                drs_scale;
    float                lod_scale;
    uint8_t              req_framelock;
    uint8_t              applied_framelock;
    uint8_t              motion_blur;
    uint32_t             fwtimer_rva;
    uint8_t              fwtimer_blk[28];
    uint32_t             gfx_ptr_rva;
    uint64_t             gfx_p1_va;
    uint64_t             gfx_mgr_va;
    uint8_t              gfx_mgr_mem[0x2400];
    uint8_t              tc_hook[7];
    uint8_t              tc_cave[160];
    int                  on_cfg_change_calls;
    int                  on_cfg_saw_pause120;
    int                  text_accesses;
    int                  write_calls;
};

static struct vt_mock_game g_vgame;

static int vt_mock_rw(uint64_t addr, uint8_t *buf, uint32_t len, int is_write) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t rva;
    uint8_t *slot = NULL;
    size_t   cap = 0;

    if (addr < MOCK_BASE)
        return -1;
    /* Simulated heap pointers for XOM CSettingsManager (p1 -> mgr) */
    if (g_vgame.gfx_p1_va != 0ull && addr == g_vgame.gfx_p1_va + 8u && len == 8u && !is_write) {
        memcpy(buf, &g_vgame.gfx_mgr_va, 8u);
        return 0;
    }
    if (g_vgame.gfx_mgr_va != 0ull && addr >= g_vgame.gfx_mgr_va &&
        addr + len <= g_vgame.gfx_mgr_va + sizeof(g_vgame.gfx_mgr_mem)) {
        size_t off = (size_t)(addr - g_vgame.gfx_mgr_va);
        if (is_write) {
            g_vgame.write_calls++;
            memcpy(g_vgame.gfx_mgr_mem + off, buf, len);
        } else {
            memcpy(buf, g_vgame.gfx_mgr_mem + off, len);
        }
        return 0;
    }
    rva = addr - MOCK_BASE;

    if (rva >= prof->vt_tc_shm_rva && rva + len <= prof->vt_tc_shm_rva + sizeof(g_vgame.tc_shm)) {
        slot = (uint8_t *)&g_vgame.tc_shm + (rva - prof->vt_tc_shm_rva);
        cap = sizeof(g_vgame.tc_shm) - (size_t)(rva - prof->vt_tc_shm_rva);
    } else if (rva >= prof->vt_cam_shm_rva && rva + len <= prof->vt_cam_shm_rva + sizeof(g_vgame.cam_shm)) {
        slot = (uint8_t *)&g_vgame.cam_shm + (rva - prof->vt_cam_shm_rva);
        cap = sizeof(g_vgame.cam_shm) - (size_t)(rva - prof->vt_cam_shm_rva);
    } else if (rva >= prof->fg_rt_ctrl_rva && rva + len <= prof->fg_rt_ctrl_rva + sizeof(g_vgame.fg_ctrl)) {
        slot = (uint8_t *)&g_vgame.fg_ctrl + (rva - prof->fg_rt_ctrl_rva);
        cap = sizeof(g_vgame.fg_ctrl) - (size_t)(rva - prof->fg_rt_ctrl_rva);
    } else if (rva == prof->fg_rt_syms_rva && len <= sizeof(g_vgame.fg_syms_magic)) {
        slot = (uint8_t *)&g_vgame.fg_syms_magic;
        cap = sizeof(g_vgame.fg_syms_magic);
    } else if (rva >= prof->fg_rt_ctx_rva && rva + len <= prof->fg_rt_ctx_rva + sizeof(g_vgame.fg_ctx)) {
        slot = (uint8_t *)&g_vgame.fg_ctx + (rva - prof->fg_rt_ctx_rva);
        cap = sizeof(g_vgame.fg_ctx) - (size_t)(rva - prof->fg_rt_ctx_rva);
    } else if (rva >= prof->lfc_rt_ctx_rva && rva + len <= prof->lfc_rt_ctx_rva + sizeof(g_vgame.lfc_ctx)) {
        slot = (uint8_t *)&g_vgame.lfc_ctx + (rva - prof->lfc_rt_ctx_rva);
        cap = sizeof(g_vgame.lfc_ctx) - (size_t)(rva - prof->lfc_rt_ctx_rva);
    } else if (rva == prof->g_target_frametime_us_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.target_ft_us;
        cap = 4u;
    } else if (rva == prof->g_min_frame_sec_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.min_frame_sec;
        cap = 4u;
    } else if (rva == prof->g_target_frame_sec_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.target_frame_sec;
        cap = 4u;
    } else if (rva == prof->vt_pad_btn_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.pad_btns;
        cap = 4u;
    } else if (rva == prof->vt_drs_scale_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.drs_scale;
        cap = 4u;
    } else if (rva == prof->g_requested_framelock_rva && len == 1u) {
        slot = &g_vgame.req_framelock;
        cap = 1u;
    } else if (rva == prof->g_applied_framelock_rva && len == 1u) {
        slot = &g_vgame.applied_framelock;
        cap = 1u;
    } else if (rva == prof->g_motion_blur_rva && len == 1u) {
        slot = &g_vgame.motion_blur;
        cap = 1u;
    } else if (rva == prof->g_lod_scale_rva && len == 4u) {
        slot = (uint8_t *)&g_vgame.lod_scale;
        cap = 4u;
    } else if (!is_write && g_vgame.fwtimer_rva != 0u &&
               rva >= g_vgame.fwtimer_rva - 0x18000u &&
               rva + len <= g_vgame.fwtimer_rva + 0x18000u) {
        /* Read-only PH7 rw- window containing simulated 28-byte fwTimer & CSettingsManager ptr */
        memset(buf, 0, len);
        if (rva < g_vgame.fwtimer_rva + sizeof(g_vgame.fwtimer_blk) &&
            rva + len > g_vgame.fwtimer_rva) {
            uint64_t ov_lo = rva > g_vgame.fwtimer_rva ? rva : g_vgame.fwtimer_rva;
            uint64_t ov_hi = (rva + len) < (g_vgame.fwtimer_rva + sizeof(g_vgame.fwtimer_blk))
                                 ? (rva + len) : (g_vgame.fwtimer_rva + sizeof(g_vgame.fwtimer_blk));
            memcpy(buf + (ov_lo - rva),
                   g_vgame.fwtimer_blk + (ov_lo - g_vgame.fwtimer_rva),
                   (size_t)(ov_hi - ov_lo));
        }
        if (g_vgame.gfx_ptr_rva != 0u &&
            rva < g_vgame.gfx_ptr_rva + 8u && rva + len > g_vgame.gfx_ptr_rva) {
            uint64_t ov_lo = rva > g_vgame.gfx_ptr_rva ? rva : g_vgame.gfx_ptr_rva;
            uint64_t ov_hi = (rva + len) < (g_vgame.gfx_ptr_rva + 8u)
                                 ? (rva + len) : (g_vgame.gfx_ptr_rva + 8u);
            memcpy(buf + (ov_lo - rva),
                   (const uint8_t *)&g_vgame.gfx_p1_va + (ov_lo - g_vgame.gfx_ptr_rva),
                   (size_t)(ov_hi - ov_lo));
        }
        return 0;
    } else if (!is_write && g_vgame.gfx_ptr_rva != 0u &&
               rva == g_vgame.gfx_ptr_rva && len == 8u) {
        memcpy(buf, &g_vgame.gfx_p1_va, 8u);
        return 0;
    } else if (rva == prof->vt_tc_hook_rva && len <= sizeof(g_vgame.tc_hook)) {
        g_vgame.text_accesses++;
        slot = g_vgame.tc_hook;
        cap = sizeof(g_vgame.tc_hook);
    } else if (rva == prof->tc_cave_rva && len <= sizeof(g_vgame.tc_cave)) {
        g_vgame.text_accesses++;
        slot = g_vgame.tc_cave;
        cap = sizeof(g_vgame.tc_cave);
    } else {
        return -1;
    }

    if (len > cap)
        return -1;
    if (is_write) {
        g_vgame.write_calls++;
        memcpy(slot, buf, len);
    } else {
        memcpy(buf, slot, len);
    }
    return 0;
}

static int vt_mock_read(uint32_t pid, uint64_t addr, uint8_t *out, uint32_t len) {
    (void)pid;
    return vt_mock_rw(addr, out, len, 0);
}

static int vt_mock_write(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
    uint8_t tmp[256];
    (void)pid;
    if (len > sizeof(tmp))
        return -1;
    memcpy(tmp, data, len);
    return vt_mock_rw(addr, tmp, len, 1);
}

static void vt_mock_on_cfg_change(const struct vt_config *cfg, int live_only) {
    g_vgame.on_cfg_change_calls++;
    g_vgame.on_cfg_saw_pause120 = vt_bridge_pause120_active();
    /* Mirrors gtavi-unlockfps.c on_vt_cfg_change() / update_live_globals() / apply_lfc():
     * must NOT clobber g_TargetFrameTimeUs or wake LFC while pause120 is active. */
    if (live_only && !vt_bridge_pause120_active()) {
        if (cfg->fps > 0u)
            g_vgame.target_ft_us = 1000000u / cfg->fps;
        if (cfg->lfc && !cfg->fg)
            g_vgame.lfc_ctx.off = 0u;
    }
}

static void test_pause120_and_config_save(void) {
    struct vt_bridge_io io;
    struct vt_config out_cfg;
    char url[64];

    memset(&g_vgame, 0, sizeof(g_vgame));
    g_vgame.target_ft_us = 25000u; /* 40 FPS */
    g_vgame.fg_syms_magic = FG_CTX_MAGIC;
    g_vgame.fg_ctx.reg_state = FG_BUFFER_REGISTERED;
    g_vgame.fg_ctx.exec_count = 100u;
    g_vgame.tc_shm.frame_count = 10u;

    memset(&io, 0, sizeof(io));
    io.read_mem      = vt_mock_read;
    io.write_mem     = vt_mock_write;
    io.on_cfg_change = vt_mock_on_cfg_change;

    g_web_start_rc = 1;
    g_captured_vt_state = NULL;
    vt_bridge_init(&io, &out_cfg, url, sizeof(url));
    vt_bridge_attach(42u, MOCK_BASE);
    vt_bridge_set_compat(1, 0, "PPSA38500");

    /* Capture g_st via vt_web_poll and configure FG=1, FPS=40 */
    vt_bridge_poll(0);
    assert(g_captured_vt_state != NULL);
    g_captured_vt_state->cfg.fg = 1u;
    g_captured_vt_state->cfg.fps = 40u;
    g_captured_vt_state->cfg.fg_mode = 1u;
    g_captured_vt_state->cfg.fg_sharpness = 30u;

    /* Tick 1: seed g_last_fc and fg_reg_state */
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 0);
    assert(g_captured_vt_state->fg_reg_state == FG_BUFFER_REGISTERED);

    /* Tick 2: seed g_last_exec_cnt during active gameplay */
    g_vgame.tc_shm.frame_count = 40u;
    g_vgame.fg_ctx.exec_count = 100u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 0);

    /* Tick 3: Timecycle ticks (+30 frames in 600ms = 50 FPS >= 15) while 3D upscaler stops (exec_dt=0) */
    g_vgame.tc_shm.frame_count = 70u;
    g_vgame.fg_ctx.exec_count = 100u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 1);
    assert(g_vgame.target_ft_us == 8333u);
    assert(g_vgame.fg_ctrl.fg_paused == 1u);

    /* Simulate Web UI POST /api/config save while paused (P1-7):
     * Must NOT unpause FG (fg_paused stays 1) and must NOT clobber 120 FPS (8333 us). */
    g_captured_vt_state->cfg.fg = 1u;
    g_captured_vt_state->cfg.fps = 30u;
    g_captured_vt_state->cfg.fg_mode = 2u;
    g_captured_vt_state->cfg.fg_sharpness = 75u;
    g_captured_vt_state->on_config_save(g_captured_vt_state);

    assert(g_vgame.on_cfg_change_calls == 1);
    assert(g_vgame.on_cfg_saw_pause120 == 1);
    assert(vt_bridge_pause120_active() == 1);
    assert(g_vgame.fg_ctrl.fg_paused == 1u);
    assert(g_vgame.fg_ctrl.fg_mode == 2u);
    assert((g_vgame.fg_ctrl.pp_flags & 0xffu) == 75u);
    assert(g_vgame.target_ft_us == 8333u);

    /* Tick 4: Resume gameplay (exec_dt = 20 >= 5) -> unpauses FG and restores saved 30 FPS */
    g_vgame.tc_shm.frame_count = 100u;
    g_vgame.fg_ctx.exec_count = 120u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 0);
    assert(g_vgame.fg_ctrl.fg_paused == 0u);
    assert(g_vgame.target_ft_us == 1000000u / 30u);

    /* Edge case: Enter pause120, change fps to 120 in Web UI, then resume gameplay ->
     * pause120 must still exit cleanly and unpause FG instead of sticking at 1. */
    g_vgame.tc_shm.frame_count = 130u;
    g_vgame.fg_ctx.exec_count = 120u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 1);
    assert(g_vgame.fg_ctrl.fg_paused == 1u);

    g_captured_vt_state->cfg.fps = 120u;
    g_captured_vt_state->on_config_save(g_captured_vt_state);
    assert(g_vgame.fg_ctrl.fg_paused == 1u);

    g_vgame.tc_shm.frame_count = 160u;
    g_vgame.fg_ctx.exec_count = 140u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 0);
    assert(g_vgame.fg_ctrl.fg_paused == 0u);

    /* LFC + pause120: config save while paused must NOT wake LFC (off stays 1). */
    g_captured_vt_state->cfg.fg = 0u;
    g_captured_vt_state->cfg.lfc = 1u;
    g_captured_vt_state->cfg.fps = 60u;
    g_vgame.lfc_ctx.off = 0u;
    g_vgame.lfc_ctx.flips = 100u;
    g_vgame.lfc_ctx.held_rate = 1;
    g_vgame.tc_shm.frame_count = 190u;
    g_vgame.fg_ctx.exec_count = 140u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 1);
    assert(g_vgame.lfc_ctx.off == 1u);

    g_captured_vt_state->on_config_save(g_captured_vt_state);
    assert(g_vgame.lfc_ctx.off == 1u); /* LFC stays paused */

    g_vgame.tc_shm.frame_count = 220u;
    g_vgame.fg_ctx.exec_count = 160u;
    vt_bridge_test_rewind_fps_clock(600u);
    vt_bridge_poll(0);
    assert(vt_bridge_pause120_active() == 0);
    assert(g_vgame.lfc_ctx.off == 0u); /* LFC resumed on gameplay */

    /* DualSense L1+R1+R3 live render scale cycling (#101) & shortcuts=0 guard */
    {
        const uint32_t L1_R1_R3 = 0x00000c04u;
        const uint32_t seq[] = { 45u, 50u, 55u, 60u, 65u, 66u, 45u };
        size_t si;
        vt_bridge_set_drs_bounds(66u, 0u);
        g_captured_vt_state->cfg.shortcuts = 1u;
        g_captured_vt_state->cfg.drs = 0u;
        g_vgame.drs_scale = 0.0f;
        for (si = 0; si < sizeof(seq) / sizeof(seq[0]); si++) {
            g_vgame.pad_btns = L1_R1_R3;
            vt_bridge_test_rewind_fps_clock(500u);
            vt_bridge_poll(0);
            assert(g_captured_vt_state->drs_pct == seq[si]);
            assert(g_vgame.drs_scale > 0.40f && g_vgame.drs_scale <= 0.68f);
            /* Holding chord must not double-step */
            vt_bridge_test_rewind_fps_clock(500u);
            vt_bridge_poll(0);
            assert(g_captured_vt_state->drs_pct == seq[si]);
            /* Release before next press */
            g_vgame.pad_btns = 0u;
            vt_bridge_poll(0);
        }
        /* Holding L2 alongside L1+R1+R3 must be ignored */
        g_vgame.pad_btns = L1_R1_R3 | 0x00000100u;
        vt_bridge_test_rewind_fps_clock(500u);
        vt_bridge_poll(0);
        assert(g_captured_vt_state->drs_pct == 45u);
        g_vgame.pad_btns = 0u;
        vt_bridge_poll(0);
        /* Disabling DualSense Shortcuts (shortcuts=0) must disable L1+R1+R3 too */
        g_captured_vt_state->cfg.shortcuts = 0u;
        g_vgame.pad_btns = L1_R1_R3;
        vt_bridge_test_rewind_fps_clock(500u);
        vt_bridge_poll(0);
        assert(g_captured_vt_state->drs_pct == 45u);
        g_vgame.pad_btns = 0u;
        vt_bridge_poll(0);
        /* Saving config from Web UI with drs=0 restores boot ceiling 66% */
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        assert(g_captured_vt_state->drs_pct == 66u);
    }

    /* RELRO cleanliness guard (P2-6): non-valid RELRO data at FG_RT_CTRL_RVA must not be clobbered */
    vt_bridge_detach();
    assert(vt_bridge_pause120_active() == 0);
    g_vgame.fg_ctrl.fg_paused = 0xdeadbeefu;
    g_vgame.fg_ctrl.atw_disabled = 0x00000008u;
    g_captured_vt_state->cfg.fg = 1u;
    vt_bridge_attach(43u, MOCK_BASE);
    assert(g_vgame.fg_ctrl.fg_paused == 0xdeadbeefu);
    assert(g_vgame.fg_ctrl.atw_disabled == 0x00000008u);

    vt_bridge_detach();
    vt_bridge_shutdown();
    g_web_start_rc = -1;
}

/* ---- Tests for fg_host.c helpers, cave bounds & GOT rollback (P1-10, P2-6, P2-7) ---- */
static void test_fg_host_helpers(void) {
    /* 1. patch_fg_blob_base() exact relocation count & matches_our_blob() */
    {
        uint8_t blob[64], blob2[64];
        uint64_t magic = FG_RT_BASE_MAGIC;
        uint64_t base1 = 0x0000000800400000ull;
        uint64_t base2 = 0x0000000912340000ull;
        size_t magic_off = 0, magic_off2 = 0;

        memset(blob, 0x90, sizeof(blob));
        assert(patch_fg_blob_base(blob, sizeof(blob), base1, &magic_off) == 0);
        assert(magic_off == (size_t)-1);

        memcpy(blob + 17u, &magic, 8u);
        memcpy(blob2, blob, sizeof(blob));
        assert(patch_fg_blob_base(blob, sizeof(blob), base1, &magic_off) == 1);
        assert(magic_off == 17u);
        assert(memcmp(blob + 17u, &base1, 8u) == 0);

        assert(patch_fg_blob_base(blob2, sizeof(blob2), base2, &magic_off2) == 1);
        assert(magic_off2 == 17u);
        /* Different ASLR base must still match our blob, while any other byte diff fails */
        assert(matches_our_blob(blob, blob2, sizeof(blob), magic_off) == 1);
        blob2[5u] ^= 0x01u;
        assert(matches_our_blob(blob, blob2, sizeof(blob), magic_off) == 0);

        /* Two magic occurrences -> returns 2 (installers require == 1) */
        memset(blob, 0x90, sizeof(blob));
        memcpy(blob + 8u, &magic, 8u);
        memcpy(blob + 40u, &magic, 8u);
        assert(patch_fg_blob_base(blob, sizeof(blob), base1, &magic_off) == 2);
    }

    /* 2. PRX 16-byte tail safety margin (fg_find_prx_tail_offset) */
    {
        static uint8_t scan[0x4000];
        uint8_t dummy_blob[9216];
        size_t off = 0, clean_tail = 0;
        int reused = -1;

        memset(dummy_blob, 0x55, sizeof(dummy_blob));

        /* Exact libc.prx budget: 9232 B clean tail, 9216 B blob -> fits with 16 B guard */
        memset(scan, 0xc3, sizeof(scan));
        memset(scan + (sizeof(scan) - 9232u), 0x00, 9232u);
        assert(fg_find_prx_tail_offset(scan, sizeof(scan), dummy_blob, 9216u,
                                       (size_t)-1, &off, &clean_tail, &reused) == 1);
        assert(clean_tail == 9232u);
        assert(reused == 0);
        assert((off & 0x0fu) == 0u);
        assert(off >= (sizeof(scan) - clean_tail) + FG_PRX_TAIL_GUARD);

        /* 9217 B blob in 9232 B tail -> rejected (leaves < 16 B guard) */
        assert(fg_find_prx_tail_offset(scan, sizeof(scan), NULL, 9217u,
                                       (size_t)-1, &off, &clean_tail, &reused) == 0);

        /* 9217 B blob in 9233 B tail -> STILL rejected because 16B alignment pulls
         * cand_off down to 1 B past previous PRX code (< FG_PRX_TAIL_GUARD) */
        memset(scan, 0xc3, sizeof(scan));
        memset(scan + (sizeof(scan) - 9233u), 0x00, 9233u);
        assert(fg_find_prx_tail_offset(scan, sizeof(scan), NULL, 9217u,
                                       (size_t)-1, &off, &clean_tail, &reused) == 0);

        /* Reuse of already-installed blob at aligned tail with different ASLR base */
        {
            uint8_t b1[256], b2[256];
            uint64_t magic = FG_RT_BASE_MAGIC;
            size_t moff = 0;
            memset(b1, 0x48, sizeof(b1));
            memcpy(b1 + 32u, &magic, 8u);
            memcpy(b2, b1, sizeof(b1));
            assert(patch_fg_blob_base(b1, sizeof(b1), 0x800000000ull, &moff) == 1);
            assert(patch_fg_blob_base(b2, sizeof(b2), 0x900000000ull, &moff) == 1);

            memset(scan, 0xc3, sizeof(scan));
            memcpy(scan + sizeof(scan) - sizeof(b1), b1, sizeof(b1));
            assert(fg_find_prx_tail_offset(scan, sizeof(scan), b2, sizeof(b2),
                                           moff, &off, &clean_tail, &reused) == 1);
            assert(reused == 1);
            assert(off == sizeof(scan) - sizeof(b1));
        }
    }

    /* 3. Pass 2 eboot cave bounds (< 0x08f6b3b0, never overlapping 0x08f6b400..0x08f6c000) */
    {
        uint8_t tail[FG_PASS2_END_RVA - FG_RT_CAVE_MIN_RVA];
        uint32_t rva = 0;
        uint64_t cave_va = 0;

        memset(tail, 0xcc, sizeof(tail));
        /* LFC blob (624 B) fits cleanly below 0x08f6b3b0 */
        assert(fg_find_eboot_cave_rva(tail, sizeof(tail), NULL, 624u, (size_t)-1, &rva) == 1);
        assert(rva >= FG_RT_CAVE_MIN_RVA);
        assert((rva & 0x3fu) == 0u);
        assert(rva + 624u <= FG_PASS2_END_RVA);
        assert(rva + 624u < VT_TC_CAVE_RVA);

        /* FG blob (9117 B > 8368 B) must be rejected instead of overlapping VT/VI-Patch */
        assert(fg_find_eboot_cave_rva(tail, sizeof(tail), NULL, 9117u, (size_t)-1, &rva) == 0);

        /* Top of cave occupied -> walks down by 0x40 to a clean slot */
        tail[sizeof(tail) - 1u] = 0xe9;
        assert(fg_find_eboot_cave_rva(tail, sizeof(tail), NULL, 624u, (size_t)-1, &rva) == 1);
        assert(rva + 624u <= FG_PASS2_END_RVA - 1u);

        /* Full find_clean_exec_cave() via mock proc_read */
        mock_reset();
        memset(g_mem + MOCK_CAVE_OFF, 0x90, sizeof(tail));
        assert(find_clean_exec_cave(1u, MOCK_BASE, NULL, 624u, (size_t)-1, &cave_va) == 1);
        assert(cave_va >= MOCK_BASE + FG_RT_CAVE_MIN_RVA);
        assert(cave_va + 624u <= MOCK_BASE + FG_PASS2_END_RVA);
        assert(find_clean_exec_cave(1u, MOCK_BASE, NULL, 9117u, (size_t)-1, &cave_va) == 0);
    }

    /* 4. build_pad_btn_stub() & build_exec_cnt_stub() opcodes and branch offsets */
    {
        uint8_t pstub[48], estub[32];
        uint64_t orig_va = 0x0000000811223344ull;
        uint64_t btn_va  = 0x00000008deadc0deull;
        uint64_t cnt_va  = 0x00000008cafebabeull;
        uint64_t imm = 0;

        build_pad_btn_stub(pstub, orig_va, btn_va);
        assert(pstub[0] == 0x56 && pstub[1] == 0x48 && pstub[2] == 0xb8);
        memcpy(&imm, pstub + 3, 8);
        assert(imm == orig_va);
        assert(pstub[11] == 0xff && pstub[12] == 0xd0 && pstub[13] == 0x5e);
        /* jne target: 18 + (int8_t)pstub[17] == 37 (ret) */
        assert(18 + (int8_t)pstub[17] == 37);
        /* je  target: 23 + (int8_t)pstub[22] == 37 (ret) */
        assert(23 + (int8_t)pstub[22] == 37);
        memcpy(&imm, pstub + 27, 8);
        assert(imm == btn_va);
        assert(pstub[37] == 0xc3);
        for (size_t i = 38; i < sizeof(pstub); i++)
            assert(pstub[i] == 0x90);

        build_exec_cnt_stub(estub, cnt_va, orig_va);
        assert(estub[0] == 0x48 && estub[1] == 0xb8);
        memcpy(&imm, estub + 2, 8);
        assert(imm == cnt_va);
        assert(estub[10] == 0xf0 && estub[11] == 0xff && estub[12] == 0x00);
        assert(estub[13] == 0x48 && estub[14] == 0xb8);
        memcpy(&imm, estub + 15, 8);
        assert(imm == orig_va);
        assert(estub[23] == 0xff && estub[24] == 0xe0);
        for (size_t i = 25; i < sizeof(estub); i++)
            assert(estub[i] == 0x90);
    }

    /* 5. fg_hook_pad_got_slots(): already-hooked guard, scePadReadState preference, rollback */
    {
        const uint64_t cave_va = 0x0000000900010000ull;
        const uint64_t fn_rs   = 0x0000000820001111ull;
        const uint64_t fn_rd   = 0x0000000820002222ull;
        const uint64_t hook_rs = cave_va + FG_ENTRY_PAD_READ_STATE;
        const uint64_t slot_rd_off = 0x0080u; /* earlier slot in GOT */
        const uint64_t slot_rs_off = 0x0100u; /* later slot in GOT */
        uint64_t v = 0;

        /* 5a. Both scePadRead (earlier) and scePadReadState (later) present:
         * must prefer scePadReadState and never touch scePadRead. */
        mock_reset();
        fg_host_reset_session();
        memcpy(g_mem + MOCK_GOT_OFF + slot_rd_off, &fn_rd, 8);
        memcpy(g_mem + MOCK_GOT_OFF + slot_rs_off, &fn_rs, 8);
        memcpy(g_mem + MOCK_PAD_SYM_OFF, &fn_rs, 8);
        assert(fg_hook_pad_got_slots(1u, MOCK_BASE, cave_va, fn_rs, fn_rd) == 1);
        memcpy(&v, g_mem + MOCK_GOT_OFF + slot_rs_off, 8);
        assert(v == hook_rs);
        memcpy(&v, g_mem + MOCK_GOT_OFF + slot_rd_off, 8);
        assert(v == fn_rd);
        memcpy(&v, g_mem + MOCK_PAD_SYM_OFF, 8);
        assert(v == fn_rs);

        /* 5b. Re-scan after session reset when scePadReadState is ALREADY hooked and
         * scePadRead is ALSO in GOT: must detect hook_rs and NEVER overwrite fn_pad_read_state
         * with scePadRead! (Regression test for P0/P1 #6.1) */
        g_fg_pad_hooked = 0;
        g_write_calls = 0;
        assert(fg_hook_pad_got_slots(1u, MOCK_BASE, cave_va, fn_rs, fn_rd) == 1);
        assert(g_write_calls == 0);
        memcpy(&v, g_mem + MOCK_PAD_SYM_OFF, 8);
        assert(v == fn_rs);
        memcpy(&v, g_mem + MOCK_GOT_OFF + slot_rd_off, 8);
        assert(v == fn_rd);

        /* 5c. Fault injection: readback mismatch on GOT slot must roll back BOTH slot and sym_va */
        mock_reset();
        fg_host_reset_session();
        {
            uint64_t prev_sym = 0x00000008dead0000ull;
            memcpy(g_mem + MOCK_GOT_OFF + slot_rd_off, &fn_rd, 8);
            memcpy(g_mem + MOCK_PAD_SYM_OFF, &prev_sym, 8);
            /* call 0 = write sym_va (succeeds), call 1 = write GOT slot (corrupted -> mismatch) */
            g_corrupt_write_at_call = 1;
            assert(fg_hook_pad_got_slots(1u, MOCK_BASE, cave_va, fn_rs, fn_rd) == 0);
            assert(g_fg_pad_hooked == 0);
            memcpy(&v, g_mem + MOCK_GOT_OFF + slot_rd_off, 8);
            assert(v == fn_rd);      /* slot restored */
            memcpy(&v, g_mem + MOCK_PAD_SYM_OFF, 8);
            assert(v == prev_sym);   /* sym_va restored */
        }
    }

    /* 6. fg_commit_vo_gots() mandatory GetFlipStatus rollback & fg_runtime_cave_va() */
    {
        const uint64_t cave_va = 0x0000000900020000ull;
        struct fg_rt_syms syms;
        uint64_t v = 0;

        memset(&syms, 0, sizeof(syms));
        syms.fn_reg_bufs2     = 0x0000000830001000ull;
        syms.fn_submit_flip   = 0x0000000830002000ull;
        syms.fn_set_flip_rate = 0x0000000830003000ull;
        syms.fn_get_flip_st   = 0x0000000830004000ull;

        /* 6a. Happy path + fg_runtime_cave_va() detection */
        mock_reset();
        memcpy(g_mem + MOCK_GOT_OFF + (VO_REG_BUFS2_GOT_RVA - FORCE120_GOT_START), &syms.fn_reg_bufs2, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SUBMIT_FLIP_GOT_RVA - FORCE120_GOT_START), &syms.fn_submit_flip, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SET_FLIP_RATE_GOT_RVA - FORCE120_GOT_START), &syms.fn_set_flip_rate, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_GET_FLIP_STATUS_GOT_RVA - FORCE120_GOT_START), &syms.fn_get_flip_st, 8);
        assert(fg_runtime_cave_va(1u, MOCK_BASE) == 0ull);
        assert(fg_commit_vo_gots(1u, MOCK_BASE, cave_va, &syms) == 1);
        assert(fg_runtime_cave_va(1u, MOCK_BASE) == cave_va);

        /* 6b. GetFlipStatus write corrupted (call 3) -> MUST roll back ALL 4 GOT slots! */
        mock_reset();
        memcpy(g_mem + MOCK_GOT_OFF + (VO_REG_BUFS2_GOT_RVA - FORCE120_GOT_START), &syms.fn_reg_bufs2, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SUBMIT_FLIP_GOT_RVA - FORCE120_GOT_START), &syms.fn_submit_flip, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SET_FLIP_RATE_GOT_RVA - FORCE120_GOT_START), &syms.fn_set_flip_rate, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_GET_FLIP_STATUS_GOT_RVA - FORCE120_GOT_START), &syms.fn_get_flip_st, 8);
        /* call 0 = RegBufs2, call 1 = SubmitFlip, call 2 = SetFlipRate, call 3 = GetFlipStatus */
        g_corrupt_write_at_call = 3;
        assert(fg_commit_vo_gots(1u, MOCK_BASE, cave_va, &syms) == 0);
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_REG_BUFS2_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == syms.fn_reg_bufs2);
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_SUBMIT_FLIP_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == syms.fn_submit_flip);
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_SET_FLIP_RATE_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == syms.fn_set_flip_rate);
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_GET_FLIP_STATUS_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == syms.fn_get_flip_st);
        assert(fg_runtime_cave_va(1u, MOCK_BASE) == 0ull);

        /* 6c. SetFlipRate write corrupted (call 2) -> SetFlipRate rolled back, mandatory 3 succeed */
        mock_reset();
        memcpy(g_mem + MOCK_GOT_OFF + (VO_REG_BUFS2_GOT_RVA - FORCE120_GOT_START), &syms.fn_reg_bufs2, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SUBMIT_FLIP_GOT_RVA - FORCE120_GOT_START), &syms.fn_submit_flip, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_SET_FLIP_RATE_GOT_RVA - FORCE120_GOT_START), &syms.fn_set_flip_rate, 8);
        memcpy(g_mem + MOCK_GOT_OFF + (VO_GET_FLIP_STATUS_GOT_RVA - FORCE120_GOT_START), &syms.fn_get_flip_st, 8);
        g_corrupt_write_at_call = 2;
        assert(fg_commit_vo_gots(1u, MOCK_BASE, cave_va, &syms) == 1);
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_SET_FLIP_RATE_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == syms.fn_set_flip_rate); /* rolled back cleanly */
        memcpy(&v, g_mem + MOCK_GOT_OFF + (VO_GET_FLIP_STATUS_GOT_RVA - FORCE120_GOT_START), 8);
        assert(v == cave_va + FG_ENTRY_GET_FLIP_STATUS);
    }

#ifdef FG_PM4_INIT_TABLE
    /* 7. fg_fill_syms_tables() RELRO pm4_init[74] + res_desc[3][14] ABI check */
    {
        struct fg_rt_syms syms;
        memset(&syms, 0, sizeof(syms));
        fg_fill_syms_tables(&syms);
        assert(offsetof(struct fg_rt_syms, pm4_init) == 0x20a0u);
        assert(offsetof(struct fg_rt_syms, res_desc) == 0x21c8u);
        assert(offsetof(struct fg_rt_syms, fn_pad_read_state) == 0x2270u);
        assert(syms.pm4_init[0]  == 0xc0027602u); /* SET_SH_REG COMPUTE_PGM_LO/HI */
        assert(syms.pm4_init[31] == 0x00000004u); /* ACQUIRE_MEM 1 KB range COHER_SIZE */
        assert(syms.pm4_init[36] == 0x000053a0u); /* ACQUIRE_MEM ranged GL2_INV + GL1/GLV/GLK/GLM */
        assert(syms.pm4_init[65] == 0xc0064900u); /* PKT3_RELEASE_MEM */
        assert(syms.pm4_init[66] == 0x0620e528u); /* CS_DONE EOP + GL2_WB (no GL2_INV) + GL1/GLV/GLM */
        assert(syms.pm4_init[67] == 0x23010000u); /* P2-1 INT_SEL=3 write confirm */
        assert(syms.res_desc[0][1] == 3839u && syms.res_desc[0][2] == 2159u); /* 4K */
        assert(syms.res_desc[1][1] == 2559u && syms.res_desc[1][2] == 1439u); /* 1440p */
        assert(syms.res_desc[2][1] == 1919u && syms.res_desc[2][2] == 1079u); /* 1080p */
    }
#endif
}

static void test_profiles_and_classic_weather(void) {
    int already = 0;

    /* 1. Profile 0 & Profile 1 (01.003.001, #107) invariants + TC & Camera builders */
    {
        vt_profile_set(vt_profile_by_index(0));
        assert(vt_profile_count() >= 2u);
        const struct vt_build_profile *p0 = vt_profile_by_index(0);
        const struct vt_build_profile *p1 = vt_profile_by_index(1);
        assert(p0 != NULL && p1 != NULL);

        uint8_t orig[7], patch[7], cave[160];
        uint8_t fo[8], fp[8], fc[45], ao[8], ap[8], ac[28];
        vt_tc_build_hook(p0->vt_tc_hook_rva, p0->tc_cave_rva,
                         p0->vt_tc_shm_rva, p0->vt_tc_update_rva, p0->vt_tc_render_rva,
                         p0->vt_tc_var_count, p0->vt_tc_canary_rva,
                         orig, patch, cave);
        assert(memcmp(orig, VT_TC_HOOK_ORIG, 7) == 0);
        assert(memcmp(patch, VT_TC_HOOK_PATCH, 7) == 0);
        assert(memcmp(cave, VT_TC_CAVE_BYTES, 160) == 0);

        vt_camera_build_hooks(p0->vt_cam_fov_rva, p0->cam_fov_cave_rva,
                              p0->vt_cam_asp_rva, p0->cam_asp_cave_rva,
                              p0->vt_cam_shm_rva, p0->vt_cam_asp_stack_disp,
                              p0->vt_cam_fov_reg_modrm,
                              fo, fp, fc, ao, ap, ac);
        assert(memcmp(fo, VT_CAM_FOV_ORIG, 8) == 0);
        assert(memcmp(fp, VT_CAM_FOV_PATCH, 8) == 0);
        assert(memcmp(fc, VT_CAM_FOV_CAVE, 45) == 0);
        assert(memcmp(ao, VT_CAM_ASP_ORIG, 8) == 0);
        assert(memcmp(ap, VT_CAM_ASP_PATCH, 8) == 0);
        assert(memcmp(ac, VT_CAM_ASP_CAVE, 28) == 0);

        /* Verify Profile 1 (01.003.001) RELRO (read-only) vs zero-xref PH7 RW .bss scratch */
        assert(p1->force120_sym_rva >= 0x0a349b50u);
        assert(p1->vt_drs_scale_rva - p1->force120_sym_rva == 0x20u);
        assert(p1->fg_rt_ctrl_rva - p1->force120_sym_rva == 0x30u);
        assert(p1->fg_rt_syms_rva - p1->fg_rt_ctrl_rva == sizeof(struct fg_rt_ctrl));
        assert(p1->fg_rt_syms_rva - p1->force120_sym_rva == FG_RT_SYMS_RVA - FORCE120_SYM_RVA);
        assert(p1->fg_rt_syms_rva + sizeof(struct fg_rt_syms) <= 0x0a34c000u);
        /* Real .data.rel.ro vtable slots (NOT .rela.dyn in PH8!) */
        assert(p1->taa2u_exec_vtable_rva == 0x0a2a8638u && p1->pssr_exec_vtable_rva == 0x0a2a8598u);
        assert(p1->taa2u_exec_vtable_rva < 0x0a34c000u && p1->pssr_exec_vtable_rva < 0x0a34c000u);
        /* All game-writable fields MUST be in PH7 RW .bss (>= 0x0a34c000), after new_array! */
        assert(p1->new_array_end_rva - p1->new_array_rva == NEW_ARRAY_END_RVA - NEW_ARRAY_RVA);
        assert(p1->vt_tc_shm_rva == 0x0dba2680u);
        assert(p1->new_array_end_rva <= p1->vt_tc_shm_rva);
        assert(p1->vt_tc_shm_rva >= 0x0a34c000u && p1->vt_tc_shm_rva < 0x0e6e1db0u);
        assert(p1->force120_status_rva == p1->vt_tc_shm_rva + 0x600u);
        assert(p1->fg_rt_ctx_rva - p1->force120_status_rva == FG_RT_CTX_RVA - FORCE120_STATUS_RVA);
        assert(p1->fg_rt_ctx_rva - p1->vt_pad_btn_rva == FG_RT_CTX_RVA - VT_PAD_BTN_RVA);
        assert(p1->g_target_frametime_us_rva - p1->fg_rt_ctx_rva == FG_TARGET_FT_US_RVA - FG_RT_CTX_RVA);
        assert(p1->lfc_rt_ctx_rva == p1->vt_tc_shm_rva + 0xa00u);
        assert(p1->fg_pass2_end_rva - p1->fg_rt_cave_min_rva == FG_PASS2_END_RVA - FG_RT_CAVE_MIN_RVA);
        assert(p1->fg_pass2_end_rva < p1->tc_cave_rva);
        assert(p1->has_heap_patch == 1u && p1->has_fg_runtime == 1u &&
               p1->has_weather_classic == 1u && p1->has_camera_hooks == 1u &&
               p1->has_sky_fix == 1u && p1->has_antidowngrade == 1u);
        assert(p1->vt_tc_render_rva - p1->vt_tc_update_rva == 0x1700u);
        assert(p1->vt_tc_var_count == 1411u && p1->vt_tc_idx_mode == 1u);
        vt_tc_build_hook(p1->vt_tc_hook_rva, p1->tc_cave_rva,
                         p1->vt_tc_shm_rva, p1->vt_tc_update_rva, p1->vt_tc_render_rva,
                         p1->vt_tc_var_count, p1->vt_tc_canary_rva,
                         orig, patch, cave);
        static const uint8_t p1_orig[7] = { 0x48, 0x8b, 0x05, 0x09, 0xbf, 0xf7, 0x03 };
        assert(memcmp(orig, p1_orig, 7) == 0);
        uint32_t vc_003 = (uint32_t)cave[68] | ((uint32_t)cave[69] << 8) |
                          ((uint32_t)cave[70] << 16) | ((uint32_t)cave[71] << 24);
        uint32_t stride_003 = (uint32_t)cave[123] | ((uint32_t)cave[124] << 8) |
                              ((uint32_t)cave[125] << 16) | ((uint32_t)cave[126] << 24);
        assert(vc_003 == 1411u && stride_003 == 0x1700u);

        /* Verify Profile 1 camera hook builder ([rbp-0xef0] & [r13+0x6e8]) */
        vt_camera_build_hooks(p1->vt_cam_fov_rva, p1->cam_fov_cave_rva,
                              p1->vt_cam_asp_rva, p1->cam_asp_cave_rva,
                              p1->vt_cam_shm_rva, p1->vt_cam_asp_stack_disp,
                              p1->vt_cam_fov_reg_modrm,
                              fo, fp, fc, ao, ap, ac);
        static const uint8_t p1_asp_orig[8] = { 0xc5,0xfa,0x11,0x8d,0x10,0xf1,0xff,0xff };
        assert(memcmp(ao, p1_asp_orig, 8) == 0);
        assert(fc[38] == 0x85u); /* [r13 + 0x6e8] */
        assert(memcmp(ac + 19, p1_asp_orig, 8) == 0);

        /* Profile 1 Timecycle index shift (+4/+5) & Classic 181-cycle weather unlock */
        vt_profile_set(p1);
        {
            struct vt_sliders sl;
            struct vt_shm shm;
            vt_sliders_defaults(&sl);
            sl.no_vignette = 1u;
            sl.no_grain = 1u;
            sl.no_ca = 1u;
            sl.no_lens_dist = 1u;
            memset(&shm, 0, sizeof(shm));
            vt_build_shm(&shm, VT_PRESET_STOCK, &sl, 1.0f);
            assert(shm.enabled == 1u && shm.count == 5u);
            assert(shm.entries[0].idx == 746u); /* postfx_vignette_intensity (+5) */
            assert(shm.entries[1].idx == 660u); /* postfx_noise (+5) */
            assert(shm.entries[2].idx == 827u); /* chrom_aberration_coeff (+5) */
            assert(shm.entries[3].idx == 828u); /* chrom_aberration_coeff2 (+5) */
            assert(shm.entries[4].idx == 825u); /* lens_dist_coeff (+5) */
            assert(vt_tc_map_idx(TC_POSTFX_BLOOM, 1u) == 653u);
            assert(vt_tc_map_idx(TC_SKY_STARS_ITEN, 1u) == 476u);
            assert(vt_tc_map_idx(TC_LOD_MULT, 1u) == 1336u);
        }
        mock_reset();
        {
            uint8_t p1_orig47[47] = {
                0x48,0x8b,0x74,0xd6,0x08,0x48,0x8d,0x3c,0xbf,0x31,0xd2,0x44,0x0f,0xb7,0x4c,0xfe,
                0x10,0x41,0xf7,0xf1,0x41,0x89,0x57,0x08,0x4c,0x8b,0x44,0xfe,0x08,0x48,0x8b,0x3d,
                0x00,0x00,0x00,0x00,0x41,0x8b,0x04,0x90,0x48,0x8d,0x34,0x80,0x8d,0x42,0xff
            };
            static const uint8_t p1_orig4[4] = { 0x41,0x8b,0x0c,0x90 };
            put32le(p1_orig47 + 32, p1->wfix_classic1_disp);
            memcpy(g_mem + MOCK_WFIX_CLS47, p1_orig47, sizeof(p1_orig47));
            memcpy(g_mem + MOCK_WFIX_CLS4, p1_orig4, sizeof(p1_orig4));
            already = 0;
            assert(apply_weather_classic_fix(13u, MOCK_BASE, 1, &already) == 1);
            assert(already == 0);
            assert(apply_weather_classic_fix(13u, MOCK_BASE, 1, &already) == 1);
            assert(already == 1);
            assert(apply_weather_classic_fix(13u, MOCK_BASE, 0, NULL) == 1);
            assert(memcmp(g_mem + MOCK_WFIX_CLS47, p1_orig47, sizeof(p1_orig47)) == 0);
            assert(memcmp(g_mem + MOCK_WFIX_CLS4, p1_orig4, sizeof(p1_orig4)) == 0);
        }
        vt_profile_set(p0);
    }

    /* 5. Classic 181-cycle weather unlock (weather_fix=1, #108): enable, idempotent,
     *    live restore to stock, transactional rollback on 2nd-write fault, and config clamp */
    {
        static const uint8_t orig47[47] = {
            0x48,0x8b,0x74,0xd6,0x08,0x48,0x8d,0x3c,0xbf,0x31,0xd2,0x44,0x0f,0xb7,0x4c,0xfe,
            0x10,0x41,0xf7,0xf1,0x41,0x89,0x57,0x08,0x4c,0x8b,0x44,0xfe,0x08,0x48,0x8b,0x3d,
            0x63,0xfc,0x2a,0x0c,0x41,0x8b,0x04,0x90,0x48,0x8d,0x34,0x80,0x8d,0x42,0xff
        };
        static const uint8_t orig4[4] = { 0x41,0x8b,0x0c,0x90 };
        struct vt_config cfg;
        vt_config_defaults(&cfg);
        assert(cfg.close_fix == 0u);
        assert(vt_config_set_kv(&cfg, "close_fix", "1") == 0 && cfg.close_fix == 1u);
        assert(vt_config_set_kv(&cfg, "close_fix", "0") == 0 && cfg.close_fix == 0u);
        assert(vt_profile_by_index(0)->close_fix_rva == CLOSE_FIX_RVA);
        assert(vt_profile_by_index(1)->close_fix_rva == 0u);
        assert(vt_config_set_kv(&cfg, "weather_fix", "6") == 0 && cfg.weather_fix == 1u);
        assert(vt_config_set_kv(&cfg, "weather_fix", "0") == 0 && cfg.weather_fix == 0u);
        assert(vt_config_set_kv(&cfg, "weather_fix", "1") == 0 && cfg.weather_fix == 1u);

        mock_reset();
        memcpy(g_mem + MOCK_WFIX_CLS47, orig47, sizeof(orig47));
        memcpy(g_mem + MOCK_WFIX_CLS4, orig4, sizeof(orig4));
        already = 0;
        assert(apply_weather_classic_fix(14u, MOCK_BASE, 1, &already) == 1);
        assert(already == 0);
        assert(memcmp(g_mem + MOCK_WFIX_CLS47, orig47, sizeof(orig47)) != 0);
        assert(memcmp(g_mem + MOCK_WFIX_CLS4, orig4, sizeof(orig4)) != 0);
        /* Idempotent re-run */
        assert(apply_weather_classic_fix(14u, MOCK_BASE, 1, &already) == 1);
        assert(already == 1);
        /* Live disable restores stock bytes */
        assert(apply_weather_classic_fix(14u, MOCK_BASE, 0, NULL) == 1);
        assert(memcmp(g_mem + MOCK_WFIX_CLS47, orig47, sizeof(orig47)) == 0);
        assert(memcmp(g_mem + MOCK_WFIX_CLS4, orig4, sizeof(orig4)) == 0);

        /* Fault on 2nd write (0x14e749f) rolls back 0x14e7421 to stock */
        mock_reset();
        memcpy(g_mem + MOCK_WFIX_CLS47, orig47, sizeof(orig47));
        memcpy(g_mem + MOCK_WFIX_CLS4, orig4, sizeof(orig4));
        g_fail_write_at_call = 1;
        assert(apply_weather_classic_fix(15u, MOCK_BASE, 1, &already) == 0);
        assert(memcmp(g_mem + MOCK_WFIX_CLS47, orig47, sizeof(orig47)) == 0);
        assert(memcmp(g_mem + MOCK_WFIX_CLS4, orig4, sizeof(orig4)) == 0);
    }
}

static void test_xom_data_only_mode(void) {
    struct vt_bridge_io io;
    struct vt_config cfg;
    char diag[1024];

    vt_profile_set(vt_profile_by_index(1)); /* Test on Profile 1 (01.003.001, FW 14.42 case) */
    memset(&g_vgame, 0, sizeof(g_vgame));
    g_vgame.min_frame_sec = 0x3d088889u;    /* stock 1/30s */
    g_vgame.target_frame_sec = 0x3d088889u;
    g_vgame.target_ft_us = 33333u;          /* stock 30 FPS */
    g_vgame.req_framelock = 2u;
    g_vgame.applied_framelock = 2u;
    g_vgame.motion_blur = 1u;
    g_vgame.lod_scale = 1.0f;

    memset(&io, 0, sizeof(io));
    io.read_mem  = vt_mock_read;
    io.write_mem = vt_mock_write;
    io.on_cfg_change = vt_mock_on_cfg_change;
    g_web_start_rc = 1;
    g_captured_vt_state = NULL;
    vt_bridge_init(&io, &cfg, NULL, 0);
    assert(vt_profile_by_index(0)->g_lod_scale_rva == 0x0d796908u);
    assert(vt_profile_by_index(1)->g_lod_scale_rva == 0x0d6b2348u);

    /* Detached: diagnostics must report dry_ok:-1 (not tested), xom_mode:0 */
    vt_bridge_diagnostics_json(diag, sizeof(diag), 1);
    assert(strstr(diag, "\"attached\":0") != NULL);
    assert(strstr(diag, "\"xom_mode\":0") != NULL);
    assert(strstr(diag, "\"dry_ok\":-1") != NULL);
    assert(vt_bridge_xom_active() == 0);

    /* Attach in XOM Data-Only mode: MUST NEVER touch .text (tc_hook / tc_cave) */
    vt_bridge_attach_ex(77u, MOCK_BASE, 1);
    assert(vt_bridge_xom_active() == 1);
    assert(g_vgame.text_accesses == 0);
    assert(g_vgame.min_frame_sec == 0x39aec33eu);
    assert(g_vgame.target_frame_sec == 0x39aec33eu);
    assert(g_vgame.target_ft_us == 1000000u / cfg.fps);
    assert(g_vgame.req_framelock == 0xffu);
    assert(g_vgame.lod_scale > 0.99f && g_vgame.lod_scale < 1.01f); /* untouched when lod_scale=0 */

    /* Diagnostics in XOM mode must pass via rw- check with ZERO .text reads */
    vt_bridge_diagnostics_json(diag, sizeof(diag), 1);
    assert(strstr(diag, "\"attached\":1") != NULL);
    assert(strstr(diag, "\"xom_mode\":1") != NULL);
    assert(strstr(diag, "\"dry_ok\":1") != NULL);
    assert(g_vgame.text_accesses == 0);

    /* Poll once values are synced -> ZERO redundant writes, capture g_st */
    int writes_before = g_vgame.write_calls;
    vt_bridge_test_rewind_fps_clock(1000u);
    vt_bridge_poll(0);
    assert(g_captured_vt_state != NULL);
    assert(g_vgame.write_calls == writes_before);
    assert(g_vgame.text_accesses == 0);

    /* Game resets g_TargetFrameTimeUs back to 30 FPS on loading screen -> keepalive re-applies */
    g_vgame.target_ft_us = 33333u;
    g_vgame.req_framelock = 2u;
    vt_bridge_test_rewind_fps_clock(1000u);
    vt_bridge_poll(0);
    assert(g_vgame.target_ft_us == 1000000u / cfg.fps);
    assert(g_vgame.req_framelock == 0xffu);
    assert(g_vgame.text_accesses == 0);

    /* Live LOD Scale & Motion Blur via Web UI on_config_save (0.80f -> reset -> 1.0f) */
    g_captured_vt_state->cfg.lod_scale = 80u;
    g_captured_vt_state->cfg.motion_blur = 0u;
    g_captured_vt_state->on_config_save(g_captured_vt_state);
    assert(g_vgame.lod_scale > 0.79f && g_vgame.lod_scale < 0.81f);
    assert(g_vgame.motion_blur == 0u);
    assert(g_vgame.text_accesses == 0);

    /* Calling Visuals/Camera/Anti-Downgrade callbacks in XOM mode must still touch ZERO .text */
    g_captured_vt_state->on_live_update(g_captured_vt_state);
    g_captured_vt_state->on_camera_update(g_captured_vt_state);
    g_captured_vt_state->sky_fix = 1u;
    g_captured_vt_state->on_lod_lock_update(g_captured_vt_state);
    assert(g_vgame.text_accesses == 0);

    /* Reset lod_scale back to 0 (Stock) -> restores 1.0f */
    g_captured_vt_state->cfg.lod_scale = 0u;
    g_captured_vt_state->cfg.motion_blur = 1u;
    g_captured_vt_state->on_config_save(g_captured_vt_state);
    assert(g_vgame.lod_scale > 0.99f && g_vgame.lod_scale < 1.01f);
    assert(g_vgame.motion_blur == 1u);
    assert(g_vgame.text_accesses == 0);

    /* Live XOM FPS counter on Profile 1 (01.003.001): exact verified RVA 0x0e6873b0 */
    {
        struct {
            uint32_t cur_ms, fc, prev_ms;
            float dt_sec;
            uint32_t dt_ms;
            float inv_dt, frac_ms;
        } ft;
        assert(vt_profile_by_index(1)->fwtimer_sys_rva == 0x0e6873b0u);
        assert(vt_profile_by_index(1)->settings_mgr_ptr_rva == 0x0e68bc40u);
        g_vgame.fwtimer_rva = 0x0e6873b0u;
        ft.cur_ms  = 10000u;
        ft.fc      = 500u;
        ft.prev_ms = 9983u;
        ft.dt_sec  = 1.0f / 60.0f;
        ft.dt_ms   = 16u;
        ft.inv_dt  = 60.0f;
        ft.frac_ms = 0.666f;
        memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));

        /* Tick 1: locks candidate at exact 0x0e6873b0 */
        vt_bridge_test_rewind_fps_clock(1100u);
        vt_bridge_poll(0);
        assert(g_vgame.text_accesses == 0);

        /* Advance 30 frames / 500 ms -> Tick 2 verifies progression & locks ~60 FPS */
        ft.prev_ms = 10483u;
        ft.cur_ms  = 10500u;
        ft.fc      = 530u;
        memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));
        vt_bridge_test_rewind_fps_clock(500u);
        vt_bridge_poll(0);
        assert(g_captured_vt_state->live_fps > 55.0f && g_captured_vt_state->live_fps < 65.0f);
        assert(g_captured_vt_state->shm.frame_count == 530ull);
        vt_bridge_diagnostics_json(diag, sizeof(diag), 1);
        assert(strstr(diag, "\"xom_fps_rva\":241726384") != NULL); /* 0x0e6873b0 */

        /* Tick 3 (locked): 20 frames / 500 ms -> ~40 FPS with ZERO .text access */
        ft.prev_ms = 10975u;
        ft.cur_ms  = 11000u;
        ft.fc      = 550u;
        memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));
        vt_bridge_test_rewind_fps_clock(500u);
        vt_bridge_poll(0);
        assert(g_captured_vt_state->live_fps > 37.0f && g_captured_vt_state->live_fps < 43.0f);
        assert(g_captured_vt_state->shm.frame_count == 550ull);
        assert(g_vgame.text_accesses == 0);

        /* XOM Auto-FPS Dynamic LOD (target 60): 3 consecutive ~40 FPS ticks lower LOD 1.00 -> 0.95 */
        g_captured_vt_state->cfg.fps = 60u;
        g_captured_vt_state->cfg.auto_fps = 60u;
        for (int k = 0; k < 3; k++) {
            ft.prev_ms = ft.cur_ms + 475u;
            ft.cur_ms += 500u;
            ft.fc += 20u;
            memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));
            vt_bridge_test_rewind_fps_clock(500u);
            vt_bridge_poll(0);
        }
        assert(g_captured_vt_state->auto_lod > 0.94f && g_captured_vt_state->auto_lod < 0.96f);
        assert(g_vgame.lod_scale > 0.94f && g_vgame.lod_scale < 0.96f);

        /* Suspended in PS5 Media Tile (0 FPS): MUST NOT lower auto_lod further */
        for (int k = 0; k < 4; k++) {
            vt_bridge_test_rewind_fps_clock(500u);
            vt_bridge_poll(0);
        }
        assert(g_captured_vt_state->auto_lod > 0.94f && g_captured_vt_state->auto_lod < 0.96f);

        /* Disabling auto_fps restores auto_lod and g_lod_scale back to 1.00x */
        g_captured_vt_state->cfg.auto_fps = 0u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        assert(g_captured_vt_state->auto_lod > 0.99f && g_captured_vt_state->auto_lod < 1.01f);
        assert(g_vgame.lod_scale > 0.99f && g_vgame.lod_scale < 1.01f);
        assert(g_vgame.text_accesses == 0);
    }

    /* XOM live CSettingsManager (exact 0x0e68bc40), apply & stock restore on Profile 1 */
    {
        uint32_t u32;
        float f1 = 1.0f;
        g_vgame.gfx_ptr_rva = 0x0e68bc40u;
        g_vgame.gfx_p1_va   = 0x200010000ull;
        g_vgame.gfx_mgr_va  = 0x200020000ull;
        memset(g_vgame.gfx_mgr_mem, 0, sizeof(g_vgame.gfx_mgr_mem));
        u32 = 0u;    memcpy(g_vgame.gfx_mgr_mem + 0x0c64u, &u32, 4u); /* stock dir shadows */
        u32 = 2u;    memcpy(g_vgame.gfx_mgr_mem + 0x0c68u, &u32, 4u); /* stock FsrQuality (67%) */
        u32 = 2u;    memcpy(g_vgame.gfx_mgr_mem + 0x0c6cu, &u32, 4u); /* stock GI (Pro) */
        u32 = 2u;    memcpy(g_vgame.gfx_mgr_mem + 0x0c88u, &u32, 4u); /* stock reflections */
        u32 = 3u;    memcpy(g_vgame.gfx_mgr_mem + 0x0cbcu, &u32, 4u); /* stock BVH */
        memcpy(g_vgame.gfx_mgr_mem + 0x0ce8u, &f1, 4u);               /* stock LodScale 1.0 */
        g_vgame.gfx_mgr_mem[0x0d30u] = 1u;                            /* stock MotionBlur */
        g_vgame.gfx_mgr_mem[0x0d54u] = 1u;                            /* stock RtLODLightShadows */
        g_vgame.gfx_mgr_mem[0x0d55u] = 1u;                            /* stock RtDynShadows */
        u32 = 2u;    memcpy(g_vgame.gfx_mgr_mem + 0x0d70u, &u32, 4u); /* stock SoftShadows */
        u32 = 1u;    memcpy(g_vgame.gfx_mgr_mem + 0x0da4u, &u32, 4u); /* stock VolLight */
        u32 = 1u;    memcpy(g_vgame.gfx_mgr_mem + 0x0da8u, &u32, 4u); /* stock VolRaymarch */
        u32 = 3840u; memcpy(g_vgame.gfx_mgr_mem + 0x0e10u, &u32, 4u); /* OutputWidth */
        u32 = 2160u; memcpy(g_vgame.gfx_mgr_mem + 0x0e14u, &u32, 4u); /* OutputHeight */
        u32 = 30u;   memcpy(g_vgame.gfx_mgr_mem + 0x0e1cu, &u32, 4u); /* TargetFPS */

        /* Issue #132: leftover Pro res_pct=60 at boot MUST NOT auto-trigger ApplySettings
         * even once frame_count >= 180 (avoids loading-screen crash), and changing only FPS
         * must not spuriously fire ApplySettings either. */
        vt_bridge_detach();
        g_captured_vt_state->is_pro = 1;
        g_captured_vt_state->cfg.fps = 60u;
        g_captured_vt_state->cfg.res_pct = 60u;
        g_captured_vt_state->cfg.low_shadows = 0u;
        g_captured_vt_state->cfg.low_reflections = 0u;
        g_captured_vt_state->cfg.low_volumetric = 0u;
        g_captured_vt_state->cfg.low_bvh = 0u;
        g_captured_vt_state->cfg.pro_rt_half = 0u;
        vt_bridge_attach_ex(77u, MOCK_BASE, 1);
        vt_bridge_set_xom_fps_scan(0x0e6873b0u, 0x0e68bc48u);
        {
            struct {
                uint32_t cur_ms, fc, prev_ms;
                float dt_sec;
                uint32_t dt_ms;
                float inv_dt, frac_ms;
            } ft2;
            ft2.cur_ms = 12000u; ft2.fc = 560u; ft2.prev_ms = 11983u;
            ft2.dt_sec = 1.0f / 60.0f; ft2.dt_ms = 16u; ft2.inv_dt = 60.0f; ft2.frac_ms = 0.666f;
            memcpy(g_vgame.fwtimer_blk, &ft2, sizeof(ft2));
            vt_bridge_test_rewind_fps_clock(1100u);
            vt_bridge_poll(0);
            ft2.prev_ms = 12483u; ft2.cur_ms = 12500u; ft2.fc = 590u;
            memcpy(g_vgame.fwtimer_blk, &ft2, sizeof(ft2));
            vt_bridge_test_rewind_fps_clock(500u);
            vt_bridge_poll(0);
        }
        vt_bridge_test_rewind_fps_clock(1100u);
        vt_bridge_poll(0);
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 0u);
        vt_bridge_diagnostics_json(diag, sizeof(diag), 1);
        assert(strstr(diag, "\"xom_gfx_rva\":241744960") != NULL); /* 0x0e68bc40 */

        /* Changing FPS alone with leftover res_pct=60 MUST NOT trigger ApplySettings */
        g_captured_vt_state->cfg.fps = 40u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 0u);
        g_captured_vt_state->cfg.fps = 60u;

        /* Toggling Low Shadows alone applies shadows without sneaking in leftover res_pct=60 */
        g_captured_vt_state->cfg.low_shadows = 1u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c64u, 4u); assert(u32 == 1u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c68u, 4u); assert(u32 == 2u); /* stayed stock */
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 1u);
        g_vgame.gfx_mgr_mem[0x22f0u] = 0u;

        /* Boot-readiness guard: while frame_count < 180, ApplySettings stays deferred */
        g_captured_vt_state->shm.frame_count = 60ull;
        g_captured_vt_state->cfg.low_shadows = 2u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 0u);
        g_captured_vt_state->shm.frame_count = 590ull;

        /* Enable Shadows T3 + Reflections + Volumetrics + BVH + Pro Half-Res RT + Pro PSSR 50% */
        g_captured_vt_state->is_pro = 1;
        g_captured_vt_state->cfg.res_pct = 50u;
        g_captured_vt_state->cfg.output_res = 1440u; /* ignored in XOM (boot-only swapchain) */
        g_captured_vt_state->cfg.low_shadows = 3u;
        g_captured_vt_state->cfg.low_reflections = 1u;
        g_captured_vt_state->cfg.low_volumetric = 1u;
        g_captured_vt_state->cfg.low_bvh = 1u;
        g_captured_vt_state->cfg.pro_rt_half = 1u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);

        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c64u, 4u); assert(u32 == 1u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c68u, 4u); assert(u32 == 4u); /* 50% PSSR */
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c6cu, 4u); assert(u32 == 0u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c88u, 4u); assert(u32 == 0u); /* 128px refl */
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0d70u, 4u); assert(u32 == 0u);
        assert(g_vgame.gfx_mgr_mem[0x0d54u] == 0u);                         /* RtLODLightShadows */
        assert(g_vgame.gfx_mgr_mem[0x0d55u] == 0u);                         /* RtDynShadows */
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0da4u, 4u); assert(u32 == 0u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0da8u, 4u); assert(u32 == 0u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0cbcu, 4u); assert(u32 == 0u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0e10u, 4u); assert(u32 == 3840u); /* untouched */
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0e14u, 4u); assert(u32 == 2160u); /* untouched */
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0e1cu, 4u); assert(u32 == 60u);
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 1u);
        assert(g_vgame.text_accesses == 0);

        /* Pro res_pct=60 -> PSSR tier 3 (59%); res_pct=80 -> safely clamped to tier 2 (67%) */
        g_vgame.gfx_mgr_mem[0x22f0u] = 0u;
        g_captured_vt_state->cfg.res_pct = 60u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c68u, 4u); assert(u32 == 3u);
        g_vgame.gfx_mgr_mem[0x22f0u] = 0u;
        g_captured_vt_state->cfg.res_pct = 80u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c68u, 4u); assert(u32 == 2u);

        /* Disable all tweaks -> restores exact stock values & triggers reapply again */
        g_vgame.gfx_mgr_mem[0x22f0u] = 0u;
        g_captured_vt_state->cfg.res_pct = 0u;
        g_captured_vt_state->cfg.output_res = 0u;
        g_captured_vt_state->cfg.low_shadows = 0u;
        g_captured_vt_state->cfg.low_reflections = 0u;
        g_captured_vt_state->cfg.low_volumetric = 0u;
        g_captured_vt_state->cfg.low_bvh = 0u;
        g_captured_vt_state->cfg.pro_rt_half = 0u;
        g_captured_vt_state->on_config_save(g_captured_vt_state);

        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c64u, 4u); assert(u32 == 0u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c68u, 4u); assert(u32 == 2u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c6cu, 4u); assert(u32 == 2u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0c88u, 4u); assert(u32 == 2u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0d70u, 4u); assert(u32 == 2u);
        assert(g_vgame.gfx_mgr_mem[0x0d54u] == 1u);
        assert(g_vgame.gfx_mgr_mem[0x0d55u] == 1u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0da4u, 4u); assert(u32 == 1u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0da8u, 4u); assert(u32 == 1u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0cbcu, 4u); assert(u32 == 3u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0e10u, 4u); assert(u32 == 3840u);
        memcpy(&u32, g_vgame.gfx_mgr_mem + 0x0e14u, 4u); assert(u32 == 2160u);
        assert(g_vgame.gfx_mgr_mem[0x22f0u] == 1u);
        assert(g_vgame.text_accesses == 0);
    }

    /* Profile 0 (01.000-01.002): exact fwTimer RVA 0x0e76ac80 locks directly without scanning */
    vt_bridge_detach();
    vt_profile_set(vt_profile_by_index(0));
    {
        struct {
            uint32_t cur_ms, fc, prev_ms;
            float dt_sec;
            uint32_t dt_ms;
            float inv_dt, frac_ms;
        } ft;
        g_vgame.fwtimer_rva = 0x0e76ac80u;
        g_vgame.gfx_ptr_rva = 0x0e76f510u;
        ft.cur_ms  = 20000u;
        ft.fc      = 900u;
        ft.prev_ms = 19967u;
        ft.dt_sec  = 1.0f / 30.0f;
        ft.dt_ms   = 33u;
        ft.inv_dt  = 30.0f;
        ft.frac_ms = 0.333f;
        memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));

        vt_bridge_attach_ex(78u, MOCK_BASE, 1);
        vt_bridge_set_xom_fps_scan(0x0e76ac80u, 0x0e76f518u);
        vt_bridge_test_rewind_fps_clock(1100u);
        vt_bridge_poll(0);
        ft.prev_ms = 20467u;
        ft.cur_ms  = 20500u;
        ft.fc      = 915u;
        memcpy(g_vgame.fwtimer_blk, &ft, sizeof(ft));
        vt_bridge_test_rewind_fps_clock(500u);
        vt_bridge_poll(0);
        assert(g_captured_vt_state->live_fps > 27.0f && g_captured_vt_state->live_fps < 33.0f);
        assert(g_captured_vt_state->shm.frame_count == 915ull);
        vt_bridge_diagnostics_json(diag, sizeof(diag), 1);
        assert(strstr(diag, "\"xom_gfx_rva\":242677008") != NULL); /* 0x0e76f510 */
        assert(g_vgame.text_accesses == 0);
    }

    vt_bridge_detach();
    assert(vt_bridge_xom_active() == 0);
    vt_bridge_shutdown();
    vt_profile_set(vt_profile_by_index(0));
}

static void test_skip_intro(void) {
    const uint32_t rva = 0x500;
    uint8_t stock[29];
    mock_reset();
    memset(stock, 0xcc, sizeof(stock));
    memcpy(stock + 13, (uint8_t[]){0xe9,0x4b,0xe8,0xff,0xff}, 5);
    uint8_t *slot = g_mem + rva - 13;
    memcpy(slot, stock, sizeof(stock));
    slot[0] = 0;
    assert(!apply_skip_intro(1, MOCK_BASE, rva) && !g_write_calls);
    slot[0] = 0xcc;
    slot[13] = 0;
    assert(!apply_skip_intro(1, MOCK_BASE, rva) && !g_write_calls);
    for (int i = 0; i < 2; i++) {
        mock_reset();
        memcpy(slot, stock, sizeof(stock));
        g_corrupt_write_at_call = i;
        assert(!apply_skip_intro(1, MOCK_BASE, rva));
        assert(!memcmp(slot, stock, sizeof(stock)));
    }
    mock_reset();
    memcpy(slot, stock, sizeof(stock));
    assert(apply_skip_intro(1, MOCK_BASE, rva));
    assert(slot[0] == 0xc7 && slot[13] == 0x81 && g_write_calls == 2);
    assert(apply_skip_intro(1, MOCK_BASE, rva) && g_write_calls == 2);

    /* PRX prot=0x4 mdbg readability probe: rejects all-zero XOM, accepts real code */
    mock_reset();
    memset(g_mem + 0x1000u, 0x00, 64u);
    assert(prx_text_mdbg_readable(1, MOCK_BASE, 0x4000u) == 0);
    g_mem[0x1000u] = 0x55u; /* push rbp */
    g_mem[0x1001u] = 0x48u;
    assert(prx_text_mdbg_readable(1, MOCK_BASE, 0x4000u) == 1);
    assert(prx_text_mdbg_readable(1, MOCK_BASE, 8u) == 0);
}

int main(void) {
    test_skip_intro();
    test_transactional_hooks();
    test_heap_rollback();
    test_compat_layer();
    test_pp_flags_abi();
    test_pause120_and_config_save();
    test_fg_host_helpers();
    test_profiles_and_classic_weather();
    test_xom_data_only_mode();
    printf("all hardening, fault-injection & compat tests passed\n");
    return 0;
}
