/* data_fg.c -- Frame Generation for data-only mode (see data_fg.h). */
#include "data_fg.h"
#include "build_profile.h"
#include "fg_host.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PAGE          DATA_FG_PAGE
#define SUBPAGE       0x1000u
#define PROT_X        0x4
#define BLOB_MAX      0x3000u   /* the last 4 KB of the code page hold the stubs */
#define STUBS_OFF     0x3000u
#define STUB_LEN      64u
#define STUBS_MAX     6u
#define SYMS_OFF      0x100u
#define SLOTS         2048u     /* 16 KB from got_start_rva: every import in both builds */
#define INSTALL_MS    15000u
#define SYMS_TRIES    20u
#define WARM_TRIES    2000u     /* x 1 ms */
#define RESTORE_TRIES 10u /* about 15 ms each */
#define TICK_MS       500u
#define CARRY_PROVEN  600u      /* generated frames: 20 s */
#define SUMMARY_MS    60000u
#define MISSED_FRAMES 1200u     /* drawn frames without a registration: 40 s at 30 FPS */
#define LATE_TRIES    20u
#define STUCK_TRIES   6000u     /* x 1 ms: the whole set-up, normally well under a second */
#define STACK_BYTES   0x80000u
#define WIPE_TRIES    6000u     /* x 0.5 ms */
#define MARK          0xc0de57abc0de57abull

_Static_assert(FG_ENTRY_TAA2U_EXEC == DATA_FG_EXEC_OFF, "data_fg_exec_va() returns this entry");
/* The runtime looks this far in front of its table for the 120 Hz symbols: must be zero there. */
_Static_assert(SYMS_OFF >= FG_RT_SYMS_RVA - FORCE120_SYM_RVA, "120 Hz table");
_Static_assert(SYMS_OFF + sizeof(struct fg_rt_syms) <= PAGE, "table page");

struct hook { uint64_t slot, from, to; };

static struct {
    enum data_fg_state st;
    int in_game;            /* the hooks are set */
    int adopt;              /* look for a runtime an earlier payload left in the game */
    unsigned long until, next_ms, last_ms, summary_ms;
    unsigned syms_tries, late_tries;
    int setflip_ok, reg_seen;
    uint64_t hot[STUBS_MAX];
    unsigned hot_n;
    int hot_done;
    uint32_t last_exec;
    int carry;              /* this launch has the passes for the carried motion */
    int look_done;          /* g_look is what the runtime uses, or it could not be changed */
    struct data_fg_stats s;
} g;

/* The runtime reads this in front of its function table. Kept across sessions. */
static struct fg_rt_ctrl g_look = { .fg_paused = 0u, .atw_disabled = 1u, .fg_mode = 1u, .pp_flags = FG_PP_DEPTH_HISTORY };

static int g_classic;       /* the setting */
static int g_carry_guard;   /* this payload made the guard file ... */
static int g_carry_ran;     /* ... and the passes went to the GPU since */

/* The set-up runs in its own thread so that a step that never returns cannot take the
 * dashboard down. The main thread only waits meanwhile: the kernel access is not made for two. */
static struct {
    const char *volatile step;
    volatile int writing;   /* this step writes to the game */
    volatile int done, give_up;
    int stuck;              /* stays set until the payload restarts */
    uint32_t pid;
    uint64_t base;
} g_job;

static struct fg_rt_syms g_syms, g_back;
static uint64_t g_got[SLOTS];
static uint8_t g_page[PAGE], g_code[PAGE];

void data_fg_begin(int want, int fresh_launch, int memory_ok) {
    memset(&g, 0, sizeof(g));
    g.adopt = !fresh_launch;
    if (!want || !fresh_launch)
        return;
    if (g_job.stuck) {
        g.st = DATA_FG_STUCK;
        return;
    }
    if (!memory_ok) {
        logmsg("WARN", "data_fg: the 64 MB were not reserved at this launch; Frame Generation stays off");
        g.st = DATA_FG_NO_MEM;
        return;
    }
    g.st = DATA_FG_WAITING;
}

void data_fg_set_look(uint32_t fg_mode, uint32_t enhanced_hud, uint32_t classic) {
    uint32_t mode = fg_mode == 3u ? 3u : 1u;
    uint32_t pp = mode == 3u ? (enhanced_hud ? 6u : 2u) << 24 : 0u; /* as vt_pack_fg_pp_flags() */
    if (classic && !g_classic)
        remove(DATA_FG_CARRY_GUARD); /* the user gives it another chance */
    g_classic = classic != 0u;
    pp |= FG_PP_DEPTH_HISTORY | (g.carry && !g_classic ? FG_PP_CARRY : 0u);
    if (g_look.fg_mode == mode && g_look.pp_flags == pp)
        return;
    g_look.fg_mode = mode;
    g_look.pp_flags = pp;
    g.look_done = 0;
}

/* Whether this launch gets the carried motion. The guard comes first: if a pass brings the
 * console down, the next launch has to know. */
static void choose_method(void) {
    FILE *f;
    g.carry = 0;
    if (g_carry_guard && !g_carry_ran)
        remove(DATA_FG_CARRY_GUARD); /* the last launch never got that far */
    g_carry_guard = g_carry_ran = 0;
    if (!g_classic && access(DATA_FG_CARRY_GUARD, F_OK) == 0)
        logmsg("WARN", "data_fg: the last launch with the new method did not last; using the classic one. "
               "To try it again, switch Classic Method on, off, and start GTA again");
    else if (!g_classic && (f = fopen(DATA_FG_CARRY_GUARD, "w")) != NULL) {
        fsync(fileno(f));
        fclose(f);
        g_carry_guard = 1;
        g.carry = 1;
        fg_add_carry(&g_syms);
    }
    if (g.carry)
        g_look.pp_flags |= FG_PP_CARRY;
    else
        g_look.pp_flags &= ~FG_PP_CARRY;
    logmsg("INFO", "data_fg: method: %s", g.carry ? "carried motion" : "classic");
}

enum data_fg_state data_fg_status(void) { return g.st; }
void data_fg_stats(struct data_fg_stats *out) { *out = g.s; }
int data_fg_holds_30(void) { return g.st > DATA_FG_OFF; }
int data_fg_in_game(void) { return g.in_game; }
int data_fg_complete(void) { return g.in_game && g.setflip_ok; }

int data_fg_identify(uint32_t pid, uint64_t base) {
    size_t i;
    for (i = 0; i < vt_profile_count(); i++) {
        const struct vt_build_profile *p = vt_profile_by_index(i);
        uint64_t taa = 0, pssr = 0;
        if (proc_read_verified(pid, base + p->taa2u_exec_vtable_rva, &taa, 8u) ||
            proc_read_verified(pid, base + p->pssr_exec_vtable_rva, &pssr, 8u))
            continue;
        if (taa == base + p->taa2u_exec_rva && pssr == base + p->pssr_exec_rva) {
            vt_profile_set(p);
            return 1;
        }
    }
    return 0;
}

static uint64_t code_page(uint64_t base) { return data_fg_page(vt_profile_get(), base, DATA_FG_PAGE_CODE); }
/* The game itself writes the counter while the mapping is executable, which can leave that page
 * executable for good. So nothing else may live there. */
static uint64_t count_page(uint64_t base) { return data_fg_page(vt_profile_get(), base, DATA_FG_PAGE_COUNT); }
static uint64_t table_page(uint64_t base) { return data_fg_page(vt_profile_get(), base, DATA_FG_PAGE_TABLE); }

static void setup_failed(const char *why) {
    if (g_job.give_up)
        return; /* already reported as stuck */
    logmsg("WARN", "data_fg: %s; Frame Generation stays off", why);
    if (g_carry_guard) { /* nothing of it ever ran */
        remove(DATA_FG_CARRY_GUARD);
        g_carry_guard = 0;
    }
    ps5_log_flush();
    g.st = DATA_FG_SETUP;
}

/* Names the step in the log before it starts. 0 = the main thread has stopped waiting. */
static int step(const char *name, int writing) {
    if (g_job.give_up)
        return 0;
    g_job.writing = writing;
    g_job.step = name;
    logmsg("INFO", "data_fg: step: %s", name);
    return 1;
}

static int read64(uint32_t pid, uint64_t va, uint64_t *v) { return proc_read_verified(pid, va, v, 8u); }

static int write_slot(uint32_t pid, uint64_t va, uint64_t v) {
    uint64_t back = 0;
    return !proc_write_rodata(pid, va, (const uint8_t *)&v, 8u) && !read64(pid, va, &back) && back == v;
}

/* All slots or none, in one stop of the game. Returns 1 when all hold their new value. */
static int swap_slots(uint32_t pid, const struct hook *h, unsigned n) {
    unsigned i, done;
    uint64_t cur = 0;
    if (proc_pause(pid, 1))
        return 0;
    for (i = 0; i < n; i++)
        if (read64(pid, h[i].slot, &cur) || cur != h[i].from) {
            proc_pause(pid, 0);
            logmsg("WARN", "data_fg: slot %u holds 0x%llx, not 0x%llx", i, (unsigned long long)cur,
                   (unsigned long long)h[i].from);
            return 0;
        }
    for (done = 0; done < n && write_slot(pid, h[done].slot, h[done].to); done++) {}
    if (done < n)
        for (i = 0; i <= done; i++)
            write_slot(pid, h[i].slot, h[i].from);
    proc_pause(pid, 0);
    return done == n;
}

static int read_got(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    memset(g_got, 0, sizeof(g_got));
    return !proc_read(pid, base + p->got_start_rva, (uint8_t *)g_got, sizeof(g_got));
}

static uint64_t find_import(uint64_t base, uint64_t fn) {
    unsigned i;
    for (i = 0; fn && i < SLOTS; i++)
        if (g_got[i] == fn)
            return base + vt_profile_get()->got_start_rva + i * 8u;
    return 0;
}

static int page_is_zero(uint32_t pid, uint64_t va) {
    unsigned i;
    memset(g_page, 0xa5, PAGE);
    if (proc_read(pid, va, g_page, PAGE))
        return 0;
    for (i = 0; i < PAGE && !g_page[i]; i++) {}
    return i == PAGE;
}

/* Imports the game calls all the time from every thread: one of them runs the stub. */
static void find_hot(uint32_t pid) {
    static const char *const names[] = {
        "scePthreadMutexLock", "scePthreadMutexUnlock", "scePthreadSelf", "sceKernelGetProcessTime",
        "sceKernelUsleep", "scePthreadCondSignal", "sceKernelReadTsc", "pthread_mutex_lock"
    };
    unsigned i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]) && g.hot_n < STUBS_MAX; i++) {
        uint64_t fn = proc_libkernel_sym(pid, names[i]);
        if (fn)
            g.hot[g.hot_n++] = fn;
    }
    g.hot_done = 1;
}

/* Calls one `ret` byte in every 4 KB the runtime covers, so each gets mapped executable,
 * counts, then goes on to the function the game wanted, all argument registers untouched:
 *   call r0; [call r1; call r2;] mov r11, counter; lock inc dword [r11]; mov r11, fn; jmp r11 */
static int make_stub(uint8_t *out, uint32_t at, const uint32_t *rets, unsigned n, uint64_t counter, uint64_t fn) {
    unsigned i, k = 0;
    memset(out, 0xcc, STUB_LEN);
    for (i = 0; i < n; i++) {
        int32_t rel = (int32_t)rets[i] - (int32_t)(at + k + 5u);
        out[k] = 0xe8;
        memcpy(out + k + 1u, &rel, 4u);
        k += 5u;
    }
    memcpy(out + k, "\x49\xbb", 2u); memcpy(out + k + 2u, &counter, 8u); k += 10u;
    memcpy(out + k, "\xf0\x41\xff\x03", 4u); k += 4u;
    memcpy(out + k, "\x49\xbb", 2u); memcpy(out + k + 2u, &fn, 8u); k += 10u;
    memcpy(out + k, "\x41\xff\xe3", 3u); k += 3u;
    return k <= STUB_LEN;
}

/* Fills g_code with the runtime and the stubs. */
static int make_code(uint64_t base, struct hook hot[STUBS_MAX], unsigned *hot_n) {
    uint64_t code = code_page(base), table = table_page(base), counter = count_page(base);
    uint32_t rets[BLOB_MAX / SUBPAGE], off;
    unsigned n = 0, i;
    size_t len = 0;
    const uint8_t *blob = fg_runtime_blob(&len);
    if (!blob || !len || len > BLOB_MAX)
        return 0;
    memset(g_code, 0, PAGE);
    memcpy(g_code, blob, len);
    if (patch_fg_blob_base(g_code, len, table + SYMS_OFF, NULL) != 1)
        return 0;
    for (off = 0; off < len; off += SUBPAGE) {
        uint32_t end = off + SUBPAGE < len ? off + SUBPAGE : (uint32_t)len, r = off;
        while (r < end && g_code[r] != 0xc3u)
            r++;
        if (r == end)
            return 0;
        rets[n++] = r;
    }
    *hot_n = 0;
    for (i = 0; i < g.hot_n; i++) {
        uint32_t at = STUBS_OFF + *hot_n * STUB_LEN;
        struct hook h = { find_import(base, g.hot[i]), g.hot[i], code + at };
        if (!h.slot || !make_stub(g_code + at, at, rets, n, counter, h.from))
            continue;
        hot[(*hot_n)++] = h;
    }
    return *hot_n != 0;
}

/* Puts the mapping's protection back. The kernel's map can change under the lookup while the
 * game allocates memory, so after a plain first try the game is stopped for each round. */
static int restore_prot(uint32_t pid, uint64_t va, int prot) {
    int set, now, stopped;
    unsigned i;
    for (i = 0; i < RESTORE_TRIES && proc_alive(pid); i++) {
        stopped = i && !proc_pause(pid, 1);
        set = proc_set_map_prot(pid, va, PAGE, prot);
        now = proc_map_prot(pid, va, PAGE);
        if (stopped)
            proc_pause(pid, 0);
        if (now == prot) {
            if (i)
                logmsg("OK", "data_fg: page protection restored on try %u", i + 1u);
            return 1;
        }
        logmsg("WARN", "data_fg: protection restore try %u: set returned %d, reads 0x%x, want 0x%x",
               i + 1u, set, (unsigned)now, (unsigned)prot);
        usleep(10000);
    }
    logmsg("WARN", "data_fg: could not restore the page protection");
    return 0;
}

/* Gets the code page mapped executable: the game has to run every part of it once while the
 * mapping allows it. Afterwards the mapping is plain rw- again, as the write guard needs. */
static int warm_up(uint32_t pid, uint64_t base, struct hook *hot, unsigned n) {
    uint64_t code = code_page(base), counter = count_page(base);
    struct hook undo[STUBS_MAX];
    uint32_t runs = 0;
    unsigned i;
    int restored, back = 0, prot = proc_map_prot(pid, code, PAGE);

    if (prot < 0 || (prot & 7) != 3)
        return 0;
    for (i = 0; i < n; i++)
        undo[i] = (struct hook){ hot[i].slot, hot[i].to, hot[i].from };
    if (proc_set_map_prot(pid, code, PAGE, prot | PROT_X))
        return 0;
    if (swap_slots(pid, hot, n)) {
        for (i = 0; i < WARM_TRIES && !runs && proc_alive(pid); i++) {
            usleep(1000);
            if (proc_read_verified(pid, counter, &runs, 4u))
                runs = 0;
        }
        back = swap_slots(pid, undo, n) || swap_slots(pid, undo, n);
        usleep(5000); /* a thread that had just read a slot is through the stub by now */
        if (!back) {
            logmsg("WARN", "data_fg: could not put the borrowed import slots back");
            if (!runs)
                return 0; /* the game may still jump there: the page has to stay executable */
        }
        logmsg(runs ? "OK" : "WARN", "data_fg: code page %s (%u import slots, %u ms)",
               runs ? "is executable" : "never ran", n, i);
    }
    restored = restore_prot(pid, code, prot);
    return runs != 0u && restored && back;
}

static int write_checked(uint32_t pid, uint64_t va, const void *src, void *back, uint32_t len) {
    memset(back, 0xa5, len);
    return !proc_write(pid, va, (const uint8_t *)src, len) && !proc_read(pid, va, (uint8_t *)back, len) &&
           !memcmp(back, src, len);
}

static int write_tables(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    struct fg_rt_ctrl ctrl_back;
    struct fg_rt_ctx ctx, ctx_back;
    uint64_t syms = table_page(base) + SYMS_OFF;
    memset(&ctx, 0, sizeof(ctx));
    ctx.game_flip_rate = 1; /* this mode is always 60 Hz, also if the game set its rate earlier */
    return write_checked(pid, syms, &g_syms, &g_back, sizeof(g_syms)) &&
           write_checked(pid, syms - sizeof(g_look), &g_look, &ctrl_back, sizeof(g_look)) &&
           write_checked(pid, base + p->fg_rt_ctx_rva, &ctx, &ctx_back, sizeof(ctx));
}

/* The imports the runtime replaces are linked. */
static int linked(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    const uint32_t need[4] = { p->vo_reg_bufs2_got_rva, p->vo_submit_flip_got_rva,
                               p->agc_submit_dcb_got_rva, p->agc_compute_got_rva };
    uint64_t v = 0;
    unsigned i;
    for (i = 0; i < 4u; i++)
        if (read64(pid, base + need[i], &v) || !v)
            return 0;
    return 1;
}

/* About 0.3 s after launch the game's start-up code clears its whole .bss, and with it
 * anything put there earlier. The display buffers are registered a moment after its settings
 * appear, about 0.3 s later. So: mark the memory, and go the instant the marks are gone. */
static void mark_places(uint64_t base, uint64_t at[3]) {
    at[0] = table_page(base) + SYMS_OFF; /* every mark is overwritten by what goes there */
    at[1] = code_page(base);
    at[2] = base + vt_profile_get()->fg_rt_ctx_rva + sizeof(struct fg_rt_ctx) - 8u; /* cleared last */
}

static int wait_for_wipe(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    const uint64_t mark = MARK;
    uint64_t at[3], v, heap = 0, set = 0;
    unsigned i, t, gone;
    mark_places(base, at);
    for (i = 0; i < 3u; i++)
        if (proc_write(pid, at[i], (const uint8_t *)&mark, 8u))
            return 0;
    for (t = 0; t < WIPE_TRIES && !g_job.give_up && proc_alive(pid); t++) {
        for (gone = i = 0; i < 3u; i++)
            gone += !read64(pid, at[i], &v) && v == 0u;
        if (gone == 3u) {
            logmsg("INFO", "data_fg: the game has cleared its memory");
            return 1;
        }
        /* Marked too late to see it: these are filled in after the clearing. */
        if (!read64(pid, base + p->settings_mgr_ptr_rva, &set) && !read64(pid, base + p->heap_size_g_rva, &heap) &&
            (heap || (set && !(set & 7u)))) {
            logmsg("INFO", "data_fg: the game had already cleared its memory");
            return 1;
        }
        usleep(500);
    }
    return 0;
}

static void install_steps(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    uint64_t code = code_page(base), table = table_page(base), count = count_page(base), sf;
    struct hook hot[STUBS_MAX], h[7];
    unsigned hot_n = 0, n = 0;

    if (!step("find system functions", 0))
        return;
    if (!fg_build_syms(pid, base, 0u, &g_syms) || !g_syms.fn_reg_bufs2 || !g_syms.fn_submit_flip ||
        !g_syms.fn_get_flip_st || !g_syms.fn_set_flip_rate || !g_syms.fn_unreg_bufs ||
        !g_syms.fn_alloc_dmem || !g_syms.fn_map_dmem || !g_syms.fn_dmem_size ||
        !g_syms.fn_proc_time_us || !g_syms.fn_pth_create || !g_syms.fn_usleep) {
        if (++g.syms_tries >= SYMS_TRIES)
            setup_failed("not all system functions were found");
        return;
    }
    if (!step("check the memory is empty", 0))
        return;
    if (!code || !table || !count || !page_is_zero(pid, code) || !page_is_zero(pid, table) ||
        !page_is_zero(pid, count)) {
        setup_failed("the memory for it is not empty");
        return;
    }
    if (!step("read the import table", 0))
        return;
    if (!read_got(pid, base) || !make_code(base, hot, &hot_n)) {
        setup_failed("no import slot to start the code with");
        return;
    }
    choose_method(); /* before the wait: after it every millisecond counts */
    if (!step("wait for the game to clear its memory", 1))
        return;
    if (!wait_for_wipe(pid, base)) {
        setup_failed("the game did not get far enough in time");
        return;
    }
    if (!step("write the tables", 1))
        return;
    if (!write_tables(pid, base)) {
        setup_failed("the tables could not be written");
        return;
    }
    if (!step("write the code", 1))
        return;
    if (!write_checked(pid, code, g_code, g_page, PAGE)) {
        setup_failed("the code could not be written");
        return;
    }
    h[n++] = (struct hook){ base + p->vo_reg_bufs2_got_rva, g_syms.fn_reg_bufs2, code + FG_ENTRY_REG_BUFS2 };
    h[n++] = (struct hook){ base + p->vo_submit_flip_got_rva, g_syms.fn_submit_flip, code + FG_ENTRY_SUBMIT_FLIP };
    h[n++] = (struct hook){ base + p->vo_get_flip_status_got_rva, g_syms.fn_get_flip_st, code + FG_ENTRY_GET_FLIP_STATUS };
    h[n++] = (struct hook){ base + p->vo_set_flip_rate_got_rva, g_syms.fn_set_flip_rate, code + FG_ENTRY_SET_FLIP_RATE };
    h[n++] = (struct hook){ base + p->agc_submit_dcb_got_rva, g_syms.fn_submit_dcb, code + FG_ENTRY_SUBMIT_DCB };
    h[n++] = (struct hook){ base + p->taa2u_exec_vtable_rva, base + p->taa2u_exec_rva, code + FG_ENTRY_TAA2U_EXEC };
    sf = find_import(base, g_syms.fn_dcb_set_flip);
    if (sf)
        h[n++] = (struct hook){ sf, g_syms.fn_dcb_set_flip, code + FG_ENTRY_DCB_SET_FLIP };
    g.setflip_ok = sf != 0u;

    logmsg("INFO", "data_fg: code at 0x%x, tables at 0x%x, %u hooks%s", (unsigned)(code - base),
           (unsigned)(table - base), n, sf ? "" : " (SetFlip later)");
    if (!step("make the code executable", 1))
        return;
    ps5_log_flush(); /* if the game or console dies now, the log says where */
    if (!warm_up(pid, base, hot, hot_n)) {
        setup_failed("the code page could not be made executable");
        return;
    }
    if (!step("set the hooks", 1))
        return;
    if (!swap_slots(pid, h, n)) {
        setup_failed("the hooks could not be set");
        return;
    }
    g.st = DATA_FG_HOOKED;
    g.in_game = 1;
    g.look_done = 1;
    logmsg("OK", "data_fg: Frame Generation is in the game (%s%s)", g_look.fg_mode == 3u ? "MOTION 2x" : "Smooth 2x",
           (g_look.pp_flags >> 26) & 1u ? ", Enhanced HUD" : "");
    ps5_log_flush();
}

static void *install_thread(void *arg) {
    (void)arg;
    install_steps(g_job.pid, g_job.base);
    g_job.done = 1;
    return NULL;
}

static void install(uint32_t pid, uint64_t base, unsigned long now) {
    pthread_attr_t attr;
    pthread_t thr;
    unsigned i;
    int rc;
    FILE *f;

    if (!g.hot_done) {
        logmsg("INFO", "data_fg: looking up common imports");
        find_hot(pid);
        logmsg("INFO", "data_fg: %u found", g.hot_n);
    }
    if (now > g.until) {
        setup_failed("the game's imports were not linked in time");
        return;
    }
    if (!linked(pid, base))
        return;

    if ((f = fopen(DATA_FG_GUARD, "w")) != NULL)
        fclose(f);
    g_job.pid = pid;
    g_job.base = base;
    g_job.done = 0;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, STACK_BYTES);
    rc = pthread_create(&thr, &attr, install_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {
        remove(DATA_FG_GUARD);
        setup_failed("no thread for the set-up");
        return;
    }
    for (i = 0; i < STUCK_TRIES && !g_job.done; i++)
        usleep(1000);
    if (g_job.done) {
        pthread_join(thr, NULL);
        remove(DATA_FG_GUARD);
        return;
    }
    g_job.give_up = 1;
    g_job.stuck = 1;
    g.st = DATA_FG_STUCK;
    if (g_job.writing)
        proc_block_writes(1);
    proc_pause(pid, 0); /* it may have been stopped for that step */
    logmsg("WARN", "data_fg: STUCK in \"%s\"; Frame Generation is skipped until the payload restarts%s",
           g_job.step, g_job.writing ? ", and so are changes to the running game" : "");
    ps5_log_flush();
}

/* The game links sceAgcDcbSetFlip only after the other hooks are in. By then the table page may
 * be mapped executable (the game first touched it during the warm-up), where the write guard
 * allows nothing. The runtime also looks in its own graphics memory, which never was. */
static uint64_t setflip_va(const struct fg_rt_ctx *c) {
    return c->fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF + offsetof(struct fg_pace_ctl, fn_dcb_set_flip);
}

static void late_setflip(uint32_t pid, uint64_t base, const struct fg_rt_ctx *c) {
    uint64_t fn, slot = 0, back = 0;
    struct hook h;
    int stored = 0;
    if (g.setflip_ok || g.late_tries >= LATE_TRIES || !c->fg_buf_va)
        return;
    if (c->exec_count >= 10u)
        g.late_tries++; /* before that it may simply not be loaded yet */
    /* Only this function: the other slots hold our hooks by now. */
    fn = fg_setflip_sym(pid);
    if (fn && read_got(pid, base) && (slot = find_import(base, fn)) != 0u) {
        stored = !proc_write(pid, setflip_va(c), (const uint8_t *)&fn, 8u) &&
                 !read64(pid, setflip_va(c), &back) && back == fn;
        h = (struct hook){ slot, fn, code_page(base) + FG_ENTRY_DCB_SET_FLIP };
        g.setflip_ok = stored && swap_slots(pid, &h, 1u);
    }
    if (g.setflip_ok)
        logmsg("OK", "data_fg: SetFlip hooked at 0x%x after %u frames", (unsigned)(slot - base), c->exec_count);
    else if (g.late_tries == LATE_TRIES)
        logmsg("WARN", "data_fg: SetFlip not hooked (function %s, import slot %s, address stored %s); no frames can be generated",
               fn ? "yes" : "no", slot ? "yes" : "no", stored ? "yes" : "no");
    if (g.setflip_ok)
        ps5_log_flush();
}

/* One try per change: where the write guard says no, the setting waits for the next launch. */
static void push_look(uint32_t pid, uint64_t base) {
    uint64_t va = table_page(base) + SYMS_OFF - sizeof(g_look);
    struct fg_rt_ctrl back;
    int ok;
    if (g.look_done)
        return;
    g.look_done = 1;
    memset(&back, 0xa5, sizeof(back));
    if (!proc_read(pid, va, (uint8_t *)&back, sizeof(back)) && !memcmp(&back, &g_look, sizeof(back)))
        return;
    ok = write_checked(pid, va, &g_look, &back, sizeof(g_look));
    logmsg(ok ? "OK" : "INFO", "data_fg: %s%s, %s method %s", g_look.fg_mode == 3u ? "MOTION 2x" : "Smooth 2x",
           (g_look.pp_flags >> 26) & 1u ? " + Enhanced HUD" : "",
           g_look.pp_flags & FG_PP_CARRY ? "new" : "classic", ok ? "active" : "starts with the next game launch");
}

static void summary(uint32_t pid, const struct fg_rt_ctx *c) {
    struct fg_pace_ctl sc;
    uint32_t vel[2] = { 0u, 0u }, hist[2] = { 0u, 0u }; /* what the shader was last given */
    memset(&sc, 0, sizeof(sc));
    if (c->fg_buf_va) {
        uint64_t scratch = c->fg_buf_va + FG_SCRATCH_OFF;
        proc_read(pid, scratch + FG_SCHED_OFF, (uint8_t *)&sc, sizeof(sc));
        proc_read(pid, scratch + FG_DESC0_OFF + 0x80u, (uint8_t *)vel, sizeof(vel));
        proc_read(pid, scratch + FG_DESC0_OFF + 0xd8u, (uint8_t *)hist, sizeof(hist));
    }
    logmsg("INFO", "data_fg: %.1f FPS rendered, %u generated, %u skipped (fence %u, gap %u, late %u, queue %u, rc %u), "
           "%ux%u, state 0x%x", (double)g.s.fps, c->fg_flip_cnt, c->fg_skip_cnt, sc.skip_fence, sc.skip_gap,
           sc.skip_late, sc.skip_pend, sc.skip_rc, c->swap_w, c->swap_h, c->reg_state);
    logmsg("INFO", "data_fg: rate %d, thread 0x%x, gpu 0x%x, setflip %u, submits %u, frame %u us",
           c->game_flip_rate, (unsigned)c->pace_thr_rc, (unsigned)c->gpu_rc1, sc.sf_calls, sc.dcb_calls, c->avg_dt_us);
    logmsg("INFO", "data_fg: motion %ux%u, depth history %s, method %s", vel[0], vel[1],
           hist[1] ? "in use" : hist[0] ? "saved, not used by this frame" : "off",
           g_look.pp_flags & FG_PP_CARRY ? "carried motion" : "classic");
}

static void watch(uint32_t pid, uint64_t base, unsigned long now) {
    struct fg_rt_ctx c;
    enum data_fg_state was = g.st;

    if (now < g.next_ms)
        return;
    g.next_ms = now + TICK_MS;
    memset(&c, 0, sizeof(c));
    if (proc_read(pid, base + vt_profile_get()->fg_rt_ctx_rva, (uint8_t *)&c, sizeof(c)))
        return;
    if (g.last_ms && now > g.last_ms && c.exec_count >= g.last_exec)
        g.s.fps = (float)(c.exec_count - g.last_exec) * 1000.0f / (float)(now - g.last_ms);
    g.last_exec = c.exec_count;
    g.last_ms = now;
    g.s.reg_state = c.reg_state;
    g.s.flips = c.fg_flip_cnt;
    g.s.skips = c.fg_skip_cnt;
    g.s.avg_us = c.avg_dt_us;

    if ((c.reg_state & 0x10u) && !g.reg_seen) {
        g.reg_seen = 1;
        logmsg("OK", "data_fg: GTA REGISTERED ITS DISPLAY BUFFERS THROUGH THE HOOK (alloc 0x%x, map 0x%x, register 0x%x, "
               "state 0x%x, %ux%u)", (unsigned)c.fg_alloc_rc, (unsigned)c.fg_map_rc, (unsigned)c.fg_buf_rc,
               c.reg_state, c.swap_w, c.swap_h);
        ps5_log_flush();
    }
    if (g_carry_guard) {
        g_carry_ran |= c.pending_seq != 0u;
        if (c.fg_flip_cnt >= CARRY_PROVEN) {
            remove(DATA_FG_CARRY_GUARD);
            g_carry_guard = 0;
        }
    }
    late_setflip(pid, base, &c);
    push_look(pid, base);
    if (c.fg_flip_cnt && (c.reg_state & FG_BUFFER_REGISTERED))
        g.st = DATA_FG_ACTIVE;
    else if (c.fg_alloc_rc || c.fg_map_rc)
        g.st = DATA_FG_NO_MEM;
    else if (c.fg_buf_rc < 0 || (c.reg_state & FG_BUFFER_UNSUPPORTED))
        g.st = DATA_FG_BUFFERS;
    else if (!c.fg_buf_va && c.exec_count >= MISSED_FRAMES)
        g.st = DATA_FG_MISSED;
    else
        g.st = DATA_FG_HOOKED;

    if (g.st != was) {
        static const char *const why[3] = { "the game registered its display buffers too early",
                                            "the game has no 64 MB for it", "the display buffers were refused" };
        if (g.st <= DATA_FG_MISSED && g.st >= DATA_FG_BUFFERS)
            logmsg("WARN", "data_fg: %s (alloc 0x%x, map 0x%x, register 0x%x, state 0x%x)", why[-(int)g.st - 2],
                   (unsigned)c.fg_alloc_rc, (unsigned)c.fg_map_rc, (unsigned)c.fg_buf_rc, c.reg_state);
        else if (g.st == DATA_FG_ACTIVE)
            logmsg("OK", "data_fg: GENERATED FRAMES ARE BEING SHOWN");
        g.summary_ms = now + 10000u;
        ps5_log_flush();
    } else if (g.summary_ms && now >= g.summary_ms) {
        g.summary_ms = now + SUMMARY_MS;
        summary(pid, &c);
    }
}

static void adopt(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *p = vt_profile_get();
    uint64_t code = code_page(base), reg = 0, exec = 0;
    uint32_t pm4[74] = { 0u };
    g.adopt = 0;
    if (!code || read64(pid, base + p->vo_reg_bufs2_got_rva, &reg) || reg != code + FG_ENTRY_REG_BUFS2 ||
        read64(pid, base + p->taa2u_exec_vtable_rva, &exec) || exec != code + FG_ENTRY_TAA2U_EXEC)
        return;
    g.setflip_ok = read_got(pid, base) && find_import(base, code + FG_ENTRY_DCB_SET_FLIP) != 0u;
    if (!proc_read(pid, table_page(base) + SYMS_OFF + offsetof(struct fg_rt_syms, pm4_init),
                   (uint8_t *)pm4, sizeof(pm4)))
        g.carry = fg_has_carry(pm4);
    g.st = DATA_FG_HOOKED;
    g.in_game = 1;
    logmsg("OK", "data_fg: Frame Generation is already in the game%s", g.setflip_ok ? "" : ", SetFlip still missing");
}

void data_fg_tick(uint32_t pid, uint64_t base, unsigned long now) {
    if (g.adopt)
        adopt(pid, base);
    if (g.st == DATA_FG_WAITING) {
        if (!g.until)
            g.until = now + INSTALL_MS;
        install(pid, base, now);
    } else if (g.in_game) {
        watch(pid, base, now);
    }
}
