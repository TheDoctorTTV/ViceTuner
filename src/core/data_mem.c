/* data_mem.c -- Leaves 64 MB of graphics memory unclaimed (see data_mem.h). */
#include "data_mem.h"
#include "build_profile.h"
#include "patch_data.h"
#include "proc_io.h"
#include "ps5_sys.h"

#include <unistd.h>

#define WAIT_TRIES 800u /* x 0.5 ms: the eboot is not mapped yet right after exec */
#define WAIT_USEC  500u
#define REDUCED    (BASE_HEAP2_STOCK - DATA_MEM_BYTES)

static enum data_mem_state g_st;
static int g_changed_before; /* this payload has changed the table in an earlier launch */

void data_mem_reset(void) { g_st = DATA_MEM_OFF; }
enum data_mem_state data_mem_status(void) { return g_st; }

/* The build is not identified yet (its pointers are not relocated), so the table itself
 * has to match: the base PS5 entry and, 0x50 further on, the PS5 Pro one. */
static const struct vt_build_profile *find_table(uint32_t pid, uint64_t base, uint64_t *cur) {
    size_t i;
    for (i = 0; i < vt_profile_count(); i++) {
        const struct vt_build_profile *p = vt_profile_by_index(i);
        uint64_t pro = 0;
        if (!proc_read_verified(pid, base + p->base_heap2_rva, cur, 8u) &&
            (*cur == BASE_HEAP2_STOCK || *cur == REDUCED) &&
            !proc_read_verified(pid, base + p->heap2_rva, &pro, 8u) && pro == HEAP2_STOCK)
            return p;
    }
    return NULL;
}

static enum data_mem_state change(uint32_t pid, uint64_t base, const struct vt_build_profile *p, uint64_t want) {
    uint64_t heap = 0, back = 0;
    if (proc_read_verified(pid, base + p->heap_size_g_rva, &heap, 8u))
        return DATA_MEM_UNKNOWN;
    if (heap)
        return DATA_MEM_LATE;
    if (proc_write_rodata(pid, base + p->base_heap2_rva, (const uint8_t *)&want, 8u) ||
        proc_read_verified(pid, base + p->base_heap2_rva, &back, 8u) || back != want)
        return DATA_MEM_REFUSED;
    return DATA_MEM_SET;
}

void data_mem_launch(uint32_t pid, int on) {
    static const char *const why[4] = { "", "too late, the game already has its heaps", "table not recognised", "write refused" };
    const struct vt_build_profile *p = NULL;
    uint64_t base = 0, cur = 0, want = on ? REDUCED : BASE_HEAP2_STOCK;
    unsigned i;

    g_st = DATA_MEM_OFF;
    if (!on && !g_changed_before)
        return;
    for (i = 0; i < WAIT_TRIES && !p; i++) {
        if (!eboot_base(pid, &base))
            p = find_table(pid, base, &cur);
        if (!p)
            usleep(WAIT_USEC);
    }
    if (!p) {
        g_st = DATA_MEM_UNKNOWN;
    } else if (cur == want) {
        g_st = on ? DATA_MEM_SET : DATA_MEM_OFF;
        if (on)
            logmsg("INFO", "data_mem: heap table already reduced");
        return;
    } else {
        if (proc_pause(pid, 1)) {
            g_st = DATA_MEM_REFUSED;
        } else {
            g_st = change(pid, base, p, want);
            proc_pause(pid, 0);
        }
    }
    if (g_st == DATA_MEM_SET) {
        g_changed_before = on;
        logmsg("OK", "data_mem: heap #2 %u -> %u MB (table 0x%x, found after %u tries)",
               (unsigned)(cur >> 20), (unsigned)(want >> 20), (unsigned)p->base_heap2_rva, i);
        if (!on)
            g_st = DATA_MEM_OFF;
    } else {
        logmsg("WARN", "data_mem: %s; memory left as it is", why[-(int)g_st]);
    }
}
