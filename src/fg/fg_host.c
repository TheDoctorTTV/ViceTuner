/* fg_host.c -- Host-side Frame Generation runtime installer & telemetry dumper. */
#include "fg_host.h"
#include "build_profile.h"
#include "fg_runtime.h"
#include "fg_sched.h"
#include "patch_data.h"
#include "proc_io.h"
#include "vt_bridge.h"

#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef HOST_TEST
#define FG_HOST_TESTABLE static __attribute__((unused))
#else
#define FG_HOST_TESTABLE static
#endif

static uint64_t g_fg_cave_va = 0ull;
static int      g_fg_pad_hooked = 0;

void fg_host_reset_session(void) {
    g_fg_cave_va = 0ull;
    g_fg_pad_hooked = 0;
}

int patch_fg_blob_base(uint8_t *blob, size_t len, uint64_t eboot_base,
                       size_t *out_magic_off) {
    uint64_t magic = FG_RT_BASE_MAGIC;
    uint8_t pat[8], rep[8];
    size_t i;
    int patched = 0;

    if (out_magic_off)
        *out_magic_off = (size_t)-1;
    memcpy(pat, &magic, 8u);
    memcpy(rep, &eboot_base, 8u);
    for (i = 0; i + 8u <= len; i++) {
        if (!memcmp(blob + i, pat, 8u)) {
            if (out_magic_off && *out_magic_off == (size_t)-1)
                *out_magic_off = i;
            memcpy(blob + i, rep, 8u);
            patched++;
            i += 7u;
        }
    }
    return patched;
}

static int is_clean_padding(const uint8_t *buf, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        uint8_t b = buf[i];
        if (b != 0x00 && b != 0x90 && b != 0xcc)
            return 0;
    }
    return 1;
}

static int matches_our_blob(const uint8_t *cur, const uint8_t *patched_blob,
                            size_t len, size_t magic_off) {
    size_t i;
    for (i = 0; i < len; i++) {
        if (magic_off != (size_t)-1 && i >= magic_off && i < magic_off + 8u)
            continue;
        if (cur[i] != patched_blob[i])
            return 0;
    }
    return 1;
}

/* Locate a 16B-aligned placement inside a private PRX RX tail buffer, enforcing
 * at least FG_PRX_TAIL_GUARD (16 B) of untouched padding after the previous
 * PRX instruction so trailing 0x00 immediates can never be clipped. */
FG_HOST_TESTABLE int fg_find_prx_tail_offset(const uint8_t *scan_buf, size_t scan_sz,
                                   const uint8_t *patched_blob, size_t blob_sz,
                                   size_t magic_off, size_t *out_off,
                                   size_t *out_clean_tail, int *out_reused) {
    size_t k = scan_sz, clean_tail, cand_off;

    while (k > 0u) {
        uint8_t b = scan_buf[k - 1u];
        if (b != 0x00 && b != 0x90 && b != 0xcc)
            break;
        k--;
    }
    clean_tail = scan_sz - k;
    if (out_clean_tail)
        *out_clean_tail = clean_tail;

    if (blob_sz == 0u || blob_sz > scan_sz)
        return 0;

    cand_off = (scan_sz - blob_sz) & ~(size_t)0x0fu;
    if (clean_tail >= FG_PRX_TAIL_GUARD &&
        cand_off >= (scan_sz - clean_tail) + FG_PRX_TAIL_GUARD) {
        if (out_off)
            *out_off = cand_off;
        if (out_reused)
            *out_reused = 0;
        return 1;
    }
    if (patched_blob &&
        is_clean_padding(scan_buf + cand_off + blob_sz,
                         scan_sz - (cand_off + blob_sz)) &&
        matches_our_blob(scan_buf + cand_off, patched_blob, blob_sz, magic_off)) {
        if (out_off)
            *out_off = cand_off;
        if (out_reused)
            *out_reused = 1;
        return 1;
    }
    return 0;
}

/* Pass 2 fallback cave selector inside eboot.bin .text tail: strictly capped
 * below FG_PASS2_END_RVA (0x08f6b3b0 < VT_TC_CAVE_RVA) so it can never overlap
 * ViceTuner caves (0x08f6b400..0x08f6b62f) or VI-Patch caves (0x08f6b3b1+). */
static int fg_find_eboot_cave_rva(const uint8_t *tail, size_t tail_sz,
                                  const uint8_t *patched_blob, size_t blob_sz,
                                  size_t magic_off, uint32_t *out_rva) {
    _Static_assert(FG_PASS2_END_RVA < VT_TC_CAVE_RVA &&
                   FG_PASS2_END_RVA > FG_RT_CAVE_MIN_RVA,
                   "FG_PASS2_END_RVA must sit cleanly below VT_TC_CAVE_RVA");
    const struct vt_build_profile *prof = vt_profile_get();
    const size_t max_sz = (size_t)(prof->fg_pass2_end_rva - prof->fg_rt_cave_min_rva);
    size_t off;

    if (tail_sz > max_sz)
        tail_sz = max_sz;
    if (blob_sz == 0u || blob_sz > tail_sz)
        return 0;

    off = (tail_sz - blob_sz) & ~(size_t)0x3fu;
    for (;;) {
        if (is_clean_padding(tail + off, blob_sz) ||
            (patched_blob && matches_our_blob(tail + off, patched_blob, blob_sz, magic_off))) {
            if (out_rva)
                *out_rva = prof->fg_rt_cave_min_rva + (uint32_t)off;
            return 1;
        }
        if (off < 0x40u)
            break;
        off -= 0x40u;
    }
    return 0;
}

uint64_t fg_runtime_cave_va(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t reg = 0, flip = 0;

    if (!prof->vo_reg_bufs2_got_rva || !prof->vo_submit_flip_got_rva)
        return 0;
    if (proc_read(pid, base + prof->vo_reg_bufs2_got_rva, (uint8_t *)&reg, 8) ||
        proc_read(pid, base + prof->vo_submit_flip_got_rva, (uint8_t *)&flip, 8))
        return 0;
    if (reg != 0ull && (reg & 7ull) == 0ull &&
        flip == reg - FG_ENTRY_REG_BUFS2 + FG_ENTRY_SUBMIT_FLIP)
        return reg - FG_ENTRY_REG_BUFS2;
    return 0;
}

/* Write a single 64-bit GOT/vtable slot with readback verification and automatic
 * rollback to orig_fn on write error, readback error, or readback mismatch. */
static int hook_got_slot(uint32_t pid, uint64_t slot_va,
                         uint64_t orig_fn, uint64_t hook_va) {
    uint64_t rb = 0;
    if (!proc_write(pid, slot_va, (const uint8_t *)&hook_va, 8) &&
        !proc_read(pid, slot_va, (uint8_t *)&rb, 8) && rb == hook_va)
        return 1;
    proc_write(pid, slot_va, (const uint8_t *)&orig_fn, 8);
    return 0;
}

/* Transactional commit of VideoOut GOT hooks: RegisterBuffers2, SubmitFlip, and
 * GetFlipStatus are mandatory (GetFlipStatus drives pacing and masks FG_BUF_IDX_A/B
 * 14..15 from GTA VI's 2-slot array). SetFlipRate is optional and rolled back on
 * mismatch; failure of any mandatory hook rolls back all previously hooked slots. */
FG_HOST_TESTABLE int fg_commit_vo_gots(uint32_t pid, uint64_t base, uint64_t cave_va,
                             const struct fg_rt_syms *syms) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t hook_reg  = cave_va + FG_ENTRY_REG_BUFS2;
    uint64_t hook_flip = cave_va + FG_ENTRY_SUBMIT_FLIP;
    uint64_t hook_fst  = cave_va + FG_ENTRY_GET_FLIP_STATUS;
    int sfr_hooked = 0;

    if (!hook_got_slot(pid, base + prof->vo_reg_bufs2_got_rva, syms->fn_reg_bufs2, hook_reg)) {
        logmsg("WARN", "fg_rt: RegisterBuffers2 GOT hook failed");
        return 0;
    }
    logmsg("OK", "fg_rt: hooked RegisterBuffers2 -> 0x%llx", (unsigned long long)hook_reg);

    if (!hook_got_slot(pid, base + prof->vo_submit_flip_got_rva, syms->fn_submit_flip, hook_flip)) {
        proc_write(pid, base + prof->vo_reg_bufs2_got_rva, (const uint8_t *)&syms->fn_reg_bufs2, 8);
        logmsg("WARN", "fg_rt: SubmitFlip GOT hook failed (rolled back RegisterBuffers2)");
        return 0;
    }
    logmsg("OK", "fg_rt: hooked SubmitFlip -> 0x%llx", (unsigned long long)hook_flip);

    if (syms->fn_set_flip_rate) {
        uint64_t cur_sfr = 0;
        uint64_t hook_sfr = cave_va + FG_ENTRY_SET_FLIP_RATE;
        if (!proc_read(pid, base + prof->vo_set_flip_rate_got_rva, (uint8_t *)&cur_sfr, 8) &&
            cur_sfr == syms->fn_set_flip_rate) {
            if (hook_got_slot(pid, base + prof->vo_set_flip_rate_got_rva,
                              syms->fn_set_flip_rate, hook_sfr)) {
                sfr_hooked = 1;
                logmsg("OK", "fg_rt: hooked SetFlipRate -> 0x%llx", (unsigned long long)hook_sfr);
            } else {
                logmsg("WARN", "fg_rt: SetFlipRate GOT hook failed (rolled back)");
            }
        }
    }

    if (!syms->fn_get_flip_st ||
        !hook_got_slot(pid, base + prof->vo_get_flip_status_got_rva, syms->fn_get_flip_st, hook_fst)) {
        if (sfr_hooked)
            proc_write(pid, base + prof->vo_set_flip_rate_got_rva,
                       (const uint8_t *)&syms->fn_set_flip_rate, 8);
        proc_write(pid, base + prof->vo_submit_flip_got_rva, (const uint8_t *)&syms->fn_submit_flip, 8);
        proc_write(pid, base + prof->vo_reg_bufs2_got_rva, (const uint8_t *)&syms->fn_reg_bufs2, 8);
        logmsg("WARN", "fg_rt: GetFlipStatus GOT hook failed (rolled back RegisterBuffers2/SubmitFlip%s)",
               sfr_hooked ? "/SetFlipRate" : "");
        return 0;
    }
    logmsg("OK", "fg_rt: hooked GetFlipStatus -> 0x%llx (tsc_khz=%u)",
           (unsigned long long)hook_fst, syms->tsc_khz);

    return 1;
}

/* Scan eboot GOT for an existing ATW pad hook first so we never double-hook or
 * overwrite live fn_pad_read_state with 3-arg scePadRead. Prefer scePadReadState
 * over scePadRead; roll back BOTH sym_va and slot on any write/readback failure. */
FG_HOST_TESTABLE int fg_hook_pad_got_slots(uint32_t pid, uint64_t base, uint64_t cave_va,
                                 uint64_t fn_rs, uint64_t fn_rd) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t hook_rs, hook_rd;
    uint64_t page[512];
    uint32_t rva;
    uint64_t rs_slot = 0, rd_slot = 0;
    uint32_t rs_rva = 0, rd_rva = 0;

    if (!cave_va)
        return 0;
    if (g_fg_pad_hooked)
        return 1;

    hook_rs = cave_va + FG_ENTRY_PAD_READ_STATE;
    hook_rd = cave_va + FG_ENTRY_PAD_READ;

    for (rva = prof->got_start_rva; rva < prof->got_end_rva; rva += sizeof(page)) {
        uint32_t chunk = (prof->got_end_rva - rva < sizeof(page))
                         ? (prof->got_end_rva - rva) : (uint32_t)sizeof(page);
        if (proc_read(pid, base + rva, (uint8_t *)page, chunk))
            continue;
        for (uint32_t i = 0; i < chunk / 8u; i++) {
            if (page[i] == hook_rs || page[i] == hook_rd) {
                g_fg_pad_hooked = 1;
                return 1;
            }
            if (!rs_slot && fn_rs && page[i] == fn_rs) {
                rs_rva = rva + i * 8u;
                rs_slot = base + rs_rva;
            }
            if (!rd_slot && fn_rd && page[i] == fn_rd) {
                rd_rva = rva + i * 8u;
                rd_slot = base + rd_rva;
            }
        }
    }

    {
        uint64_t slot      = rs_slot ? rs_slot : rd_slot;
        uint32_t slot_rva  = rs_slot ? rs_rva  : rd_rva;
        uint64_t target_fn = rs_slot ? fn_rs   : fn_rd;
        uint64_t hook_va   = rs_slot ? hook_rs : hook_rd;
        const char *name   = rs_slot ? "scePadReadState" : "scePadRead";
        uint64_t sym_va, prev_fn = 0, sym_rb = 0;

        if (!slot || !target_fn)
            return 0;

        sym_va = base + prof->fg_rt_syms_rva + offsetof(struct fg_rt_syms, fn_pad_read_state);
        if (proc_read(pid, sym_va, (uint8_t *)&prev_fn, 8))
            return 0;

        if (prev_fn != target_fn) {
            if (proc_write(pid, sym_va, (const uint8_t *)&target_fn, 8) ||
                proc_read(pid, sym_va, (uint8_t *)&sym_rb, 8) || sym_rb != target_fn) {
                proc_write(pid, sym_va, (const uint8_t *)&prev_fn, 8);
                return 0;
            }
        }

        if (hook_got_slot(pid, slot, target_fn, hook_va)) {
            g_fg_pad_hooked = 1;
            logmsg("OK", "fg_rt: hooked %s GOT 0x%x -> 0x%llx (ATW)",
                   name, slot_rva, (unsigned long long)hook_va);
            return 1;
        }

        /* hook_got_slot() already restored `slot`; restore `sym_va` too. */
        if (prev_fn != target_fn)
            proc_write(pid, sym_va, (const uint8_t *)&prev_fn, 8);
        return 0;
    }
}

FG_HOST_TESTABLE void build_pad_btn_stub(uint8_t out[48], uint64_t orig_va, uint64_t btn_va) {
    memset(out, 0x90, 48);
    out[0]  = 0x56;                                     /* push rsi (save ScePadData*, 16B align) */
    out[1]  = 0x48; out[2]  = 0xb8;                     /* movabs rax, orig_scePadReadState */
    memcpy(out + 3, &orig_va, 8);
    out[11] = 0xff; out[12] = 0xd0;                     /* call rax */
    out[13] = 0x5e;                                     /* pop rsi */
    out[14] = 0x85; out[15] = 0xc0;                     /* test eax, eax */
    out[16] = 0x75; out[17] = 0x13;                     /* jne +19 -> ret (0x25) */
    out[18] = 0x48; out[19] = 0x85; out[20] = 0xf6;     /* test rsi, rsi */
    out[21] = 0x74; out[22] = 0x0e;                     /* je  +14 -> ret (0x25) */
    out[23] = 0x8b; out[24] = 0x0e;                     /* mov ecx, dword ptr [rsi] */
    out[25] = 0x48; out[26] = 0xba;                     /* movabs rdx, btn_va */
    memcpy(out + 27, &btn_va, 8);
    out[35] = 0x89; out[36] = 0x0a;                     /* mov dword ptr [rdx], ecx */
    out[37] = 0xc3;                                     /* ret */
}

FG_HOST_TESTABLE void build_exec_cnt_stub(uint8_t out[32], uint64_t cnt_va, uint64_t orig_va) {
    memset(out, 0x90, 32);
    out[0] = 0x48; out[1] = 0xb8;                       /* movabs rax, cnt_va */
    memcpy(out + 2, &cnt_va, 8);
    out[10] = 0xf0; out[11] = 0xff; out[12] = 0x00;     /* lock inc dword ptr [rax] */
    out[13] = 0x48; out[14] = 0xb8;                     /* movabs rax, orig_va */
    memcpy(out + 15, &orig_va, 8);
    out[23] = 0xff; out[24] = 0xe0;                     /* jmp rax */
}

#ifdef FG_PM4_INIT_TABLE
/* Populate fg_rt_syms RELRO tables (pm4_init[74] + res_desc[3][14]) from the
 * shared fg_runtime.h initializers so fg_runtime.c emits compute CBs and
 * resolution descriptors with zero XOM .rodata and minimal .text footprint. */
FG_HOST_TESTABLE void fg_fill_syms_tables(struct fg_rt_syms *syms) {
    static const uint32_t pm4_tpl[74] = FG_PM4_INIT_TABLE;
    static const uint32_t res_tpl[3][14] = FG_RES_DESC_TABLE;
    _Static_assert(sizeof(pm4_tpl) == sizeof(syms->pm4_init),
                   "FG_PM4_INIT_TABLE size mismatch with fg_rt_syms.pm4_init");
    _Static_assert(sizeof(res_tpl) == sizeof(syms->res_desc),
                   "FG_RES_DESC_TABLE size mismatch with fg_rt_syms.res_desc");
    memcpy(syms->pm4_init, pm4_tpl, sizeof(syms->pm4_init));
    memcpy(syms->res_desc, res_tpl, sizeof(syms->res_desc));
}

/* Adds the two passes of the carried motion to the command template. */
void fg_add_carry(struct fg_rt_syms *syms) {
    static const uint32_t carry[] = FG_PM4_CARRY;
    _Static_assert(sizeof(carry) == 23u * 4u, "FG_PM4_CARRY must fill the NOP exactly");
    memcpy(&syms->pm4_init[FG_PM4_CARRY_AT], carry, sizeof(carry));
}
int fg_has_carry(const uint32_t *pm4) {
    return pm4[FG_PM4_CARRY_AT] == 0xc0017602u;
}
#endif

/* Safe mdbg_copyout readability probe for prot=0x4 FPKG/FSELF private PRXs.
 * Returns 1 ONLY if proc_read() actually copies real non-zero code bytes from
 * the PRX .text segment (rejecting hardware-XOM PRXs where mdbg leaves the
 * sentinel untouched or returns all-zero bytes, preventing SYSTEM_XO_VIOLATION). */
FG_HOST_TESTABLE int prx_text_mdbg_readable(uint32_t pid, uint64_t start, uint64_t seg_sz) {
    uint8_t a[64], b[64];
    uint64_t probe = start + (seg_sz >= 0x2000ull ? 0x1000ull : 0ull);
    uint32_t len = (seg_sz >= 64ull) ? 64u : (uint32_t)seg_sz;
    uint32_t i;
    int all_a = 1, all_b = 1, all_zero = 1;

    if (len < 16u)
        return 0;
    memset(a, 0x5a, len);
    if (proc_read(pid, probe, a, len) != 0)
        return 0;
    for (i = 0; i < len; i++) {
        if (a[i] != 0x5au) all_a = 0;
        if (a[i] != 0x00u) all_zero = 0;
    }
    if (all_zero)
        return 0;
    if (all_a) {
        memset(b, 0xa5, len);
        if (proc_read(pid, probe, b, len) != 0)
            return 0;
        for (i = 0; i < len; i++) {
            if (b[i] != 0xa5u) {
                all_b = 0;
                break;
            }
        }
        if (all_b)
            return 0;
    }
    return 1;
}

#ifndef HOST_TEST
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>
#include "fg_runtime_blob.h"
#include "fg_shader_blob.h"

uint64_t sceKernelGetTscFrequency(void);

static int ends_with_prx_only(const char *path) {
    size_t n = strlen(path);
    if (n < 5u)
        return 0;
    /* Must end with ".prx" and NOT ".sprx" */
    if (memcmp(path + n - 4u, ".prx", 4u) != 0)
        return 0;
    if (n >= 5u && path[n - 5u] == 's')
        return 0;
    return 1;
}

static int find_private_prx_cave(uint32_t pid, uint64_t base,
                                 const uint8_t *patched_blob, size_t blob_sz,
                                 size_t magic_off, uint64_t *out_va) {
    static const char *const PRIVATE_PRXS[] = {
        "libc.prx",
        "libSceFios2.prx",
        "libSceAgc.prx",
        "libSceAgcCore.prx",
        "libSceAgcDriver.prx",
        "libSceAudio3d.prx",
        "libSceNpToolkit2.prx",
        "libSceJobManager.prx",
        "libSceFiber.prx",
        "libSceUlt.prx",
        "libSceRazorCpu.prx",
        "libScePosixForWebkit.prx",
    };
    enum { N_PRXS = sizeof(PRIVATE_PRXS) / sizeof(PRIVATE_PRXS[0]) };
    uint64_t prx_bases[N_PRXS];
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0, i;
    uint8_t *vm_buf = NULL, *ptr;
    uint8_t scan_buf[0x4000];
    uint64_t best_va = 0;
    size_t best_tail = 0;
    int best_clean = 0;
    char best_label[64];

    memset(prx_bases, 0, sizeof(prx_bases));
    memset(best_label, 0, sizeof(best_label));

    for (i = 0; i < N_PRXS; i++) {
        uint32_t h = 0;
        if (kernel_dynlib_handle((pid_t)pid, PRIVATE_PRXS[i], &h) == 0 && h != 0) {
            intptr_t mb = kernel_dynlib_mapbase_addr((pid_t)pid, h);
            if (mb > 0)
                prx_bases[i] = (uint64_t)mb;
        }
    }

    if (sysctl(mib, 4, NULL, &vm_sz, NULL, 0) != 0 || vm_sz == 0)
        return 0;
    vm_sz += vm_sz / 4u + 4096u;
    vm_buf = (uint8_t *)malloc(vm_sz);
    if (!vm_buf)
        return 0;
    if (sysctl(mib, 4, vm_buf, &vm_sz, NULL, 0) != 0) {
        free(vm_buf);
        return 0;
    }

    for (ptr = vm_buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= vm_buf + vm_sz;) {
        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
        char pbuf[256];
        const char *label = NULL;
        size_t path_off = offsetof(struct kinfo_vmentry, kve_path);
        uint64_t start, end, seg_sz;
        size_t scan_sz, clean_tail = 0, cand_off = 0;
        int reused = 0;

        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;

        /* Allow prot=0x4 (PF_X without PF_R) for FPKG/FSELF private PRXs on FW 14.xx,
         * gated below by a safe read-only mdbg_copyout probe before scanning or writing. */
        if (!(kv->kve_protection & KVME_PROT_EXEC) ||
            (kv->kve_protection & KVME_PROT_WRITE) ||
            kv->kve_end <= kv->kve_start)
            continue;
        start = kv->kve_start;
        end = kv->kve_end;
        seg_sz = end - start;

        /* Skip eboot.bin itself (reserved for Pass 2 fallback). */
        if (base >= start && base < end)
            continue;

        pbuf[0] = '\0';
        if ((size_t)kv->kve_structsize > path_off) {
            size_t avail = (size_t)kv->kve_structsize - path_off;
            if (avail >= sizeof(pbuf))
                avail = sizeof(pbuf) - 1u;
            memcpy(pbuf, kv->kve_path, avail);
            pbuf[avail] = '\0';
        }

        /* STRICT SAFETY: never touch shared system libraries (.sprx / /system). */
        if (strstr(pbuf, "/system/") || strstr(pbuf, "/system_ex/") ||
            strstr(pbuf, "/system_tmp/") || strstr(pbuf, ".sprx"))
            continue;

        for (i = 0; i < N_PRXS; i++) {
            if (prx_bases[i] && start == prx_bases[i]) {
                label = PRIVATE_PRXS[i];
                break;
            }
        }
        if (!label && strstr(pbuf, "/app0/") && ends_with_prx_only(pbuf)) {
            const char *slash = strrchr(pbuf, '/');
            label = slash ? (slash + 1) : pbuf;
        }
        if (!label)
            continue;

        if (!(kv->kve_protection & KVME_PROT_READ) &&
            !prx_text_mdbg_readable(pid, start, seg_sz)) {
            logmsg("INFO", "exec_cave: skipping %s (prot=0x%x unreadable XOM)",
                   label, (unsigned)kv->kve_protection);
            continue;
        }

        scan_sz = (seg_sz > sizeof(scan_buf)) ? sizeof(scan_buf) : (size_t)seg_sz;
        memset(scan_buf, 0x5a, scan_sz);
        if (proc_read(pid, end - scan_sz, scan_buf, (uint32_t)scan_sz))
            continue;
        {
            size_t k;
            int untouched = 1;
            for (k = 0; k < scan_sz; k++) {
                if (scan_buf[k] != 0x5au) {
                    untouched = 0;
                    break;
                }
            }
            if (untouched) {
                logmsg("INFO", "exec_cave: skipping %s (prot=0x%x tail untouched XOM)",
                       label, (unsigned)kv->kve_protection);
                continue;
            }
        }

        if (fg_find_prx_tail_offset(scan_buf, scan_sz, patched_blob, blob_sz,
                                    magic_off, &cand_off, &clean_tail, &reused)) {
            uint64_t cand_va = (end - scan_sz) + cand_off;
            logmsg("INFO", "exec_cave: %s rx=[0x%llx..0x%llx] prot=0x%x (%llu KB) tail=%u B",
                   label, (unsigned long long)start, (unsigned long long)end,
                   (unsigned)kv->kve_protection,
                   (unsigned long long)(seg_sz / 1024ull), (unsigned)clean_tail);
            if (!reused) {
                if (!best_clean || clean_tail > best_tail) {
                    best_va = cand_va;
                    best_tail = clean_tail;
                    best_clean = 1;
                    snprintf(best_label, sizeof(best_label), "%s", label);
                }
            } else if (!best_clean) {
                best_va = cand_va;
                best_tail = blob_sz;
                snprintf(best_label, sizeof(best_label), "%s (reused)", label);
            }
        } else {
            logmsg("INFO", "exec_cave: %s rx=[0x%llx..0x%llx] prot=0x%x (%llu KB) tail=%u B",
                   label, (unsigned long long)start, (unsigned long long)end,
                   (unsigned)kv->kve_protection,
                   (unsigned long long)(seg_sz / 1024ull), (unsigned)clean_tail);
        }
    }

    free(vm_buf);
    if (best_va) {
        logmsg("OK", "exec_cave: selected private PRX %s @ 0x%llx (%u B, tail=%u B)",
               best_label, (unsigned long long)best_va,
               (unsigned)blob_sz, (unsigned)best_tail);
        *out_va = best_va;
        return 1;
    }
    return 0;
}

int find_clean_exec_cave(uint32_t pid, uint64_t base,
                         const uint8_t *patched_blob, size_t blob_sz,
                         size_t magic_off, uint64_t *out_va) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint8_t tail[FG_PASS2_END_RVA - FG_RT_CAVE_MIN_RVA];
    size_t tail_sz = (size_t)(prof->fg_pass2_end_rva - prof->fg_rt_cave_min_rva);
    uint32_t rva = 0;

    /* Pass 1 (preferred): game-private app0 PRX .text tail. Keeps eboot.bin's
     * .text tail clear for VI-Patch / other mods and removes the eboot cap. */
    if (find_private_prx_cave(pid, base, patched_blob, blob_sz, magic_off, out_va))
        return 1;

    /* Pass 2 (fallback): eboot.bin .text tail strictly below tc_cave_rva. */
    if (tail_sz > sizeof(tail))
        tail_sz = sizeof(tail);
    if (blob_sz == 0u || blob_sz > tail_sz)
        return 0;
    if (proc_read(pid, base + prof->fg_rt_cave_min_rva, tail, (uint32_t)tail_sz))
        return 0;
    if (fg_find_eboot_cave_rva(tail, tail_sz, patched_blob, blob_sz, magic_off, &rva)) {
        logmsg("OK", "exec_cave: fallback to eboot .text cave 0x%x (%u B)",
               rva, (unsigned)blob_sz);
        *out_va = base + rva;
        return 1;
    }
    return 0;
}

/* Verify that AGC_COMPUTE_GOT_RVA and AGC_SUBMIT_DCB_GOT_RVA resolve to distinct
 * executable addresses inside libSceAgcDriver.{sprx,prx} before modifying any
 * RELRO/ctx/cave memory. */
static int verify_agc_driver_addrs(uint32_t pid, uint64_t fn_compute, uint64_t fn_dcb) {
    uint32_t agcd_h = 0;
    uint64_t mod_base = 0;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0;
    uint8_t *vm_buf = NULL, *ptr;
    int comp_ok = 0, dcb_ok = 0, matched_any = 0;

    if (!fn_compute || !fn_dcb || fn_compute == fn_dcb)
        return 0;

    if ((kernel_dynlib_handle((pid_t)pid, "libSceAgcDriver.sprx", &agcd_h) != 0 || agcd_h == 0) &&
        (kernel_dynlib_handle((pid_t)pid, "libSceAgcDriver.prx", &agcd_h) != 0 || agcd_h == 0))
        return 0;

    {
        intptr_t mb = kernel_dynlib_mapbase_addr((pid_t)pid, agcd_h);
        if (mb > 0)
            mod_base = (uint64_t)mb;
    }

    if (sysctl(mib, 4, NULL, &vm_sz, NULL, 0) != 0 || vm_sz == 0)
        return 0;
    vm_sz += vm_sz / 4u + 4096u;
    vm_buf = (uint8_t *)malloc(vm_sz);
    if (!vm_buf)
        return 0;
    if (sysctl(mib, 4, vm_buf, &vm_sz, NULL, 0) != 0) {
        free(vm_buf);
        return 0;
    }

    for (ptr = vm_buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= vm_buf + vm_sz;) {
        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
        char pbuf[256];
        size_t path_off = offsetof(struct kinfo_vmentry, kve_path);
        int is_mod;

        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;

        if (!(kv->kve_protection & KVME_PROT_EXEC) || kv->kve_end <= kv->kve_start)
            continue;

        pbuf[0] = '\0';
        if ((size_t)kv->kve_structsize > path_off) {
            size_t avail = (size_t)kv->kve_structsize - path_off;
            if (avail >= sizeof(pbuf))
                avail = sizeof(pbuf) - 1u;
            memcpy(pbuf, kv->kve_path, avail);
            pbuf[avail] = '\0';
        }

        is_mod = (mod_base != 0ull && kv->kve_start == mod_base) ||
                 (strstr(pbuf, "libSceAgcDriver") != NULL);
        if (!is_mod)
            continue;
        matched_any = 1;
        if (fn_compute >= kv->kve_start && fn_compute < kv->kve_end)
            comp_ok = 1;
        if (fn_dcb >= kv->kve_start && fn_dcb < kv->kve_end)
            dcb_ok = 1;
    }

    /* Fallback if libSceAgcDriver has a leading non-exec segment before .text and
     * an empty kve_path: match the nearest executable segment above mod_base. */
    if (!matched_any && mod_base != 0ull) {
        uint64_t best_start = 0, best_end = 0;
        for (ptr = vm_buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= vm_buf + vm_sz;) {
            struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
            if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
                break;
            ptr += (size_t)kv->kve_structsize;
            if (!(kv->kve_protection & KVME_PROT_EXEC) || kv->kve_end <= kv->kve_start)
                continue;
            if (kv->kve_start >= mod_base && kv->kve_start - mod_base <= 0x100000ull) {
                if (best_start == 0ull || kv->kve_start < best_start) {
                    best_start = kv->kve_start;
                    best_end = kv->kve_end;
                }
            }
        }
        if (best_start != 0ull) {
            if (fn_compute >= best_start && fn_compute < best_end)
                comp_ok = 1;
            if (fn_dcb >= best_start && fn_dcb < best_end)
                dcb_ok = 1;
        }
    }

    free(vm_buf);
    return (comp_ok && dcb_ok) ? 1 : 0;
}

static void fg_syms_init(struct fg_rt_syms *syms, uint64_t base, uint32_t output_res) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t out_w = (output_res == 1440u) ? 2560u : ((output_res == 1080u) ? 1920u : 3840u);
    uint32_t out_h = (output_res == 1440u) ? 1440u : ((output_res == 1080u) ? 1080u : 2160u);

    memset(syms, 0, sizeof(*syms));
    syms->magic = FG_CTX_MAGIC;
    syms->flags = 15u; /* bit0: buf2, bit1: dma, bit2: pace, bit3: RDNA2 CS blend */
    /* Store exact fg_rt_ctx VA in syms->base (XOM-safe multi-build addressing). */
    syms->base = base + prof->fg_rt_ctx_rva;
    syms->fn_taa2u_exec = base + prof->taa2u_exec_rva;
    syms->fn_pssr_exec = base + prof->pssr_exec_rva;
    syms->out_w = out_w;
    syms->out_h = out_h;
    syms->inv_out_w_bits = float_bits(1.0f / (float)out_w);
    syms->inv_out_h_bits = float_bits(1.0f / (float)out_h);
    syms->half_out_w_bits = float_bits(0.5f * (float)out_w);
    syms->half_out_h_bits = float_bits(0.5f * (float)out_h);
    syms->tsc_khz = (uint32_t)(sceKernelGetTscFrequency() / 1000ull);
}

static void fg_syms_videoout(uint32_t pid, uint32_t vo_h, struct fg_rt_syms *syms) {
    syms->fn_reg_bufs2 = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutRegisterBuffers2");
    syms->fn_submit_flip = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutSubmitFlip");
    syms->fn_get_flip_st = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutGetFlipStatus");
    syms->fn_set_flip_rate = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutSetFlipRate");
    syms->fn_unreg_bufs = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, vo_h, "sceVideoOutUnregisterBuffers");
}

uint64_t fg_setflip_sym(uint32_t pid) {
    uint32_t agc_h = 0;
    uint64_t fn;
    if (kernel_dynlib_handle((pid_t)pid, "libSceAgc.sprx", &agc_h) != 0 || agc_h == 0)
        return 0;
    fn = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, agc_h, "sceAgcDcbSetFlip");
    return fn ? fn : (uint64_t)kernel_dynlib_dlsym((pid_t)pid, agc_h, "sceAgcAcbSetFlip");
}

/* Everything but VideoOut: libkernel, AGC, the shader and the constant tables. */
static int fg_syms_rest(uint32_t pid, uint64_t base, struct fg_rt_syms *syms) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint32_t kern_h = 0;
    if (kernel_dynlib_handle((pid_t)pid, "libkernel.sprx", &kern_h) == 0 && kern_h != 0) {
        syms->fn_alloc_dmem = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelAllocateDirectMemory");
        syms->fn_map_dmem = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelMapDirectMemory");
        syms->fn_dmem_size = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelGetDirectMemorySize");
        syms->fn_proc_time_us = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelGetProcessTime");
        syms->fn_pth_create = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "scePthreadCreate");
        syms->fn_usleep = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, kern_h, "sceKernelUsleep");
        memcpy(syms->thr_name, "fg_pace", 8);
    }
    {
        uint32_t pad_h = 0;
        if (kernel_dynlib_handle((pid_t)pid, "libScePad.sprx", &pad_h) == 0 && pad_h != 0)
            syms->fn_pad_read_state = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, pad_h, "scePadReadState");
    }
    if (proc_read(pid, base + prof->agc_compute_got_rva, (uint8_t *)&syms->fn_agc_compute, 8) ||
        proc_read(pid, base + prof->agc_submit_dcb_got_rva, (uint8_t *)&syms->fn_submit_dcb, 8)) {
        logmsg("WARN", "fg_rt: failed to read AGC GOT slots");
        return 0;
    }
    if (!verify_agc_driver_addrs(pid, syms->fn_agc_compute, syms->fn_submit_dcb)) {
        logmsg("WARN", "fg_rt: AGC GOT slots (compute=0x%llx dcb=0x%llx) failed libSceAgcDriver check",
               (unsigned long long)syms->fn_agc_compute, (unsigned long long)syms->fn_submit_dcb);
        return 0;
    }
    syms->fn_dcb_set_flip = fg_setflip_sym(pid);
    {
#include "fg_shader_blob.h"
        _Static_assert(sizeof(FG_SHADER_BLOB) <= sizeof(syms->shader_code),
                       "FG_SHADER_BLOB exceeds fg_rt_syms.shader_code");
        syms->shader_size = (uint32_t)sizeof(FG_SHADER_BLOB);
        memcpy(syms->shader_code, FG_SHADER_BLOB, sizeof(FG_SHADER_BLOB));
        logmsg("OK", "fg_rt: loaded PS5 Oberon gfx1013 MCFG shader (%u B, %ux%u)",
               (unsigned)syms->shader_size, syms->out_w, syms->out_h);
    }
    fg_fill_syms_tables(syms);
    return 1;
}

int fg_build_syms(uint32_t pid, uint64_t base, uint32_t output_res, struct fg_rt_syms *syms) {
    uint32_t vo_h = 0;
    fg_syms_init(syms, base, output_res);
    if (kernel_dynlib_handle((pid_t)pid, "libSceVideoOut.sprx", &vo_h) != 0 || vo_h == 0)
        return 0;
    fg_syms_videoout(pid, vo_h, syms);
    return fg_syms_rest(pid, base, syms);
}

const uint8_t *fg_runtime_blob(size_t *len) {
    *len = sizeof(FG_RUNTIME_BLOB);
    return FG_RUNTIME_BLOB;
}

int install_fg_runtime(uint32_t pid, uint64_t base, int *frozen, int *already, uint32_t output_res) {
    const struct vt_build_profile *prof = vt_profile_get();
    struct fg_rt_syms syms;
    struct fg_rt_ctx zero_ctx;
    uint8_t cur_syms[sizeof(syms)];
    uint8_t blob[sizeof(FG_RUNTIME_BLOB)];
    uint8_t cur_blob[sizeof(FG_RUNTIME_BLOB)];
    uint32_t vo_h = 0;
    size_t magic_off = (size_t)-1;
    uint64_t cave_va = 0;
    uint64_t cur_reg = 0, cur_flip = 0, cur_fst = 0;
    unsigned tries;
    int unfreezed = 0, sym_st;

    g_fg_cave_va = 0ull;
    g_fg_pad_hooked = 0;
    fg_syms_init(&syms, base, output_res);

    for (tries = 0; tries < FORCE120_SYM_TRIES; tries++) {
        vo_h = 0;
        if (kernel_dynlib_handle((pid_t)pid, "libSceVideoOut.sprx", &vo_h) == 0 && vo_h != 0) {
            fg_syms_videoout(pid, vo_h, &syms);
            if (syms.fn_reg_bufs2 && syms.fn_submit_flip && syms.fn_get_flip_st &&
                !proc_read(pid, base + prof->vo_reg_bufs2_got_rva, (uint8_t *)&cur_reg, 8) &&
                !proc_read(pid, base + prof->vo_submit_flip_got_rva, (uint8_t *)&cur_flip, 8) &&
                !proc_read(pid, base + prof->vo_get_flip_status_got_rva, (uint8_t *)&cur_fst, 8) &&
                cur_reg != 0 && cur_flip != 0 && cur_fst != 0) {
                /* Re-attach fast-path: if already hooked, break immediately. */
                if ((cur_reg & 7ull) == 0ull &&
                    cur_flip == cur_reg - FG_ENTRY_REG_BUFS2 + FG_ENTRY_SUBMIT_FLIP)
                    break;
                /* Wait for ld-elf to also load libSceAgcDriver and relocate both AGC GOTs
                 * before re-freezing via SIGSTOP (critical when refresh_hz=60). */
                uint32_t agcd_h = 0;
                uint64_t cur_agc_c = 0, cur_agc_d = 0;
                int has_agcd =
                    (kernel_dynlib_handle((pid_t)pid, "libSceAgcDriver.sprx", &agcd_h) == 0 && agcd_h != 0) ||
                    (kernel_dynlib_handle((pid_t)pid, "libSceAgcDriver.prx", &agcd_h) == 0 && agcd_h != 0);
                if (has_agcd &&
                    !proc_read(pid, base + prof->agc_compute_got_rva, (uint8_t *)&cur_agc_c, 8) &&
                    !proc_read(pid, base + prof->agc_submit_dcb_got_rva, (uint8_t *)&cur_agc_d, 8) &&
                    cur_agc_c != 0 && cur_agc_d != 0)
                    break;
            }
        }
        if (*frozen) {
            kill((pid_t)pid, SIGCONT);
            *frozen = 0;
            unfreezed = 1;
        }
        if (kill((pid_t)pid, 0) != 0)
            return 0;
        usleep(FORCE120_SYM_USEC);
    }

    if (!syms.fn_reg_bufs2 || !syms.fn_submit_flip || !syms.fn_get_flip_st) {
        logmsg("WARN", "fg_rt: libSceVideoOut symbols not ready");
        return 0;
    }
    if (unfreezed && kill((pid_t)pid, SIGSTOP) == 0)
        *frozen = 1;

    if (proc_read(pid, base + prof->vo_reg_bufs2_got_rva, (uint8_t *)&cur_reg, 8) ||
        proc_read(pid, base + prof->vo_submit_flip_got_rva, (uint8_t *)&cur_flip, 8) ||
        proc_read(pid, base + prof->vo_get_flip_status_got_rva, (uint8_t *)&cur_fst, 8)) {
        logmsg("WARN", "fg_rt: failed to read VideoOut GOT slots");
        return 0;
    }
    if (cur_reg != 0ull && (cur_reg & 7ull) == 0ull &&
        cur_flip == cur_reg - FG_ENTRY_REG_BUFS2 + FG_ENTRY_SUBMIT_FLIP) {
        g_fg_cave_va = cur_reg - FG_ENTRY_REG_BUFS2;
        logmsg("OK", "fg_rt: already hooked at 0x%llx",
               (unsigned long long)g_fg_cave_va);
        *already = 1;
        return 1;
    }

    /* Validate all mandatory VideoOut GOT slots BEFORE touching RELRO/ctx/cave. */
    if (cur_reg != syms.fn_reg_bufs2 ||
        cur_flip != syms.fn_submit_flip ||
        cur_fst != syms.fn_get_flip_st) {
        logmsg("WARN", "fg_rt: VideoOut GOT mismatch before install "
               "(reg=0x%llx exp=0x%llx, flip=0x%llx exp=0x%llx, fst=0x%llx exp=0x%llx)",
               (unsigned long long)cur_reg, (unsigned long long)syms.fn_reg_bufs2,
               (unsigned long long)cur_flip, (unsigned long long)syms.fn_submit_flip,
               (unsigned long long)cur_fst, (unsigned long long)syms.fn_get_flip_st);
        return 0;
    }

    if (!fg_syms_rest(pid, base, &syms))
        return 0;
    logmsg("INFO", "fg_rt: syms alloc=0x%llx map=0x%llx dsz=0x%llx time=0x%llx agc=0x%llx blob=%u B",
           (unsigned long long)syms.fn_alloc_dmem, (unsigned long long)syms.fn_map_dmem,
           (unsigned long long)syms.fn_dmem_size, (unsigned long long)syms.fn_proc_time_us,
           (unsigned long long)syms.fn_agc_compute, (unsigned)sizeof(FG_RUNTIME_BLOB));

    if (proc_read(pid, base + prof->fg_rt_syms_rva, cur_syms, (uint32_t)sizeof(cur_syms))) {
        logmsg("WARN", "fg_rt: could not read RELRO padding at 0x%x", prof->fg_rt_syms_rva);
        return 0;
    }
    sym_st = region_clean_or_matches(cur_syms, (const uint8_t *)&syms, sizeof(syms));
    if (sym_st < 0) {
        logmsg("WARN", "fg_rt: RELRO padding at 0x%x is not clean", prof->fg_rt_syms_rva);
        return 0;
    }

    memcpy(blob, FG_RUNTIME_BLOB, sizeof(blob));
    if (patch_fg_blob_base(blob, sizeof(blob), base + prof->fg_rt_syms_rva, &magic_off) != 1) {
        logmsg("WARN", "fg_rt: failed to relocate blob (expected 1 magic) for syms VA 0x%llx",
               (unsigned long long)(base + prof->fg_rt_syms_rva));
        return 0;
    }

    if (!find_clean_exec_cave(pid, base, blob, sizeof(blob), magic_off, &cave_va)) {
        logmsg("WARN", "fg_rt: no clean PF_X cave found for %u B blob",
               (unsigned)sizeof(blob));
        return 0;
    }

    logmsg("OK", "fg_rt: using PF_X cave 0x%llx (%u B)",
           (unsigned long long)cave_va, (unsigned)sizeof(blob));

    if (sym_st == 0) {
        if (proc_write(pid, base + prof->fg_rt_syms_rva, (const uint8_t *)&syms, (uint32_t)sizeof(syms)) ||
            proc_read(pid, base + prof->fg_rt_syms_rva, cur_syms, (uint32_t)sizeof(cur_syms)) ||
            memcmp(cur_syms, &syms, sizeof(syms))) {
            logmsg("WARN", "fg_rt: RELRO syms write failed");
            return 0;
        }
    }
    memset(&zero_ctx, 0, sizeof(zero_ctx));
    if (proc_write(pid, base + prof->fg_rt_ctx_rva, (const uint8_t *)&zero_ctx, (uint32_t)sizeof(zero_ctx))) {
        logmsg("WARN", "fg_rt: ctx zero write failed at 0x%x", prof->fg_rt_ctx_rva);
        return 0;
    }

    /* Skip redundant proc_write onto live cave when it already matches our blob. */
    if (proc_read(pid, cave_va, cur_blob, (uint32_t)sizeof(cur_blob)) ||
        region_clean_or_matches(cur_blob, blob, sizeof(blob)) != 1) {
        if (proc_write(pid, cave_va, blob, (uint32_t)sizeof(blob)) ||
            proc_read(pid, cave_va, cur_blob, (uint32_t)sizeof(cur_blob)) ||
            memcmp(cur_blob, blob, sizeof(blob))) {
            logmsg("WARN", "fg_rt: blob write failed at 0x%llx", (unsigned long long)cave_va);
            return 0;
        }
    }

    if (!fg_commit_vo_gots(pid, base, cave_va, &syms))
        return 0;

    if (syms.fn_submit_dcb) {
        uint64_t cur_dcb = 0;
        uint64_t hook_dcb = cave_va + FG_ENTRY_SUBMIT_DCB;
        if (!proc_read(pid, base + prof->agc_submit_dcb_got_rva, (uint8_t *)&cur_dcb, 8) &&
            cur_dcb == syms.fn_submit_dcb) {
            if (hook_got_slot(pid, base + prof->agc_submit_dcb_got_rva, syms.fn_submit_dcb, hook_dcb))
                logmsg("OK", "fg_rt: hooked SubmitDcb -> 0x%llx (read-only probe)",
                       (unsigned long long)hook_dcb);
            else
                logmsg("WARN", "fg_rt: SubmitDcb GOT hook failed (rolled back)");
        }
    }

    if (syms.fn_dcb_set_flip) {
        uint64_t hook_sf = cave_va + FG_ENTRY_DCB_SET_FLIP;
        uint64_t page[512];
        uint32_t rva;
        int hooked = 0;
        for (rva = prof->got_start_rva; rva < prof->got_end_rva && !hooked; rva += sizeof(page)) {
            uint32_t chunk = (prof->got_end_rva - rva < sizeof(page))
                             ? (prof->got_end_rva - rva) : (uint32_t)sizeof(page);
            if (proc_read(pid, base + rva, (uint8_t *)page, chunk))
                continue;
            uint32_t i, n = chunk / 8u;
            for (i = 0; i < n; i++) {
                if (page[i] == hook_sf) {
                    hooked = 1;
                    break;
                }
                if (page[i] == syms.fn_dcb_set_flip) {
                    uint32_t slot = rva + i * 8u;
                    if (hook_got_slot(pid, base + slot, syms.fn_dcb_set_flip, hook_sf)) {
                        logmsg("OK", "fg_rt: hooked sceAgcDcbSetFlip GOT 0x%x -> 0x%llx",
                               slot, (unsigned long long)hook_sf);
                        hooked = 1;
                        break;
                    }
                    logmsg("WARN", "fg_rt: sceAgcDcbSetFlip GOT 0x%x hook failed (rolled back)", slot);
                }
            }
        }
        if (!hooked)
            logmsg("INFO", "fg_rt: sceAgcDcbSetFlip sym=0x%llx (not in eboot GOT)",
                   (unsigned long long)syms.fn_dcb_set_flip);
    }

    g_fg_cave_va = cave_va;
    if (syms.fn_pad_read_state)
        fg_hook_pad_got_slots(pid, base, cave_va, syms.fn_pad_read_state, 0ull);
    return 1;
}

static int try_hook_pad_atw(uint32_t pid, uint64_t base) {
    uint32_t pad_h = 0;
    uint64_t fn_rs = 0, fn_rd = 0;

    if (!g_fg_cave_va)
        return 0;
    if (g_fg_pad_hooked)
        return 1;
    if (kernel_dynlib_handle((pid_t)pid, "libScePad.sprx", &pad_h) == 0 && pad_h != 0) {
        fn_rs = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, pad_h, "scePadReadState");
        fn_rd = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, pad_h, "scePadRead");
    }
    return fg_hook_pad_got_slots(pid, base, g_fg_cave_va, fn_rs, fn_rd);
}

int try_hook_pad_shortcut(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *prof = vt_profile_get();
    static uint32_t s_last_pid = 0;
    static unsigned s_tries = 0;
    uint32_t pad_h = 0;
    uint64_t fn_rs = 0;
    uint64_t page[512];
    uint32_t rva;
    uint8_t stub[48], cur_cave[48];
    int cave_st;

    if (pid != s_last_pid) {
        s_last_pid = pid;
        s_tries = 0;
    }
    if (g_fg_cave_va)
        return 1; /* FG runtime already hooks scePadReadState and writes VT_PAD_BTN_RVA */
    if (++s_tries > 10u) {
        if (s_tries == 11u)
            logmsg("INFO", "shortcuts: scePadReadState GOT slot not found after 10 tries, stopping scan");
        return 1;
    }
    if (kernel_dynlib_handle((pid_t)pid, "libScePad.sprx", &pad_h) != 0 || pad_h == 0)
        return 0;
    fn_rs = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, pad_h, "scePadReadState");
    if (!fn_rs)
        return 0;

    build_pad_btn_stub(stub, fn_rs, base + prof->vt_pad_btn_rva);
    if (proc_read(pid, base + prof->pad_cave_rva, cur_cave, sizeof(cur_cave)))
        return 0;
    cave_st = region_clean_or_matches(cur_cave, stub, sizeof(stub));
    if (cave_st < 0)
        return 0;
    if (cave_st == 0) {
        if (proc_write(pid, base + prof->pad_cave_rva, stub, sizeof(stub)) ||
            proc_read(pid, base + prof->pad_cave_rva, cur_cave, sizeof(cur_cave)) ||
            memcmp(cur_cave, stub, sizeof(stub)) != 0)
            return 0;
    }

    uint64_t hook_va = base + prof->pad_cave_rva;
    for (rva = prof->got_start_rva; rva < prof->got_end_rva; rva += sizeof(page)) {
        uint32_t chunk = (prof->got_end_rva - rva < sizeof(page))
                         ? (prof->got_end_rva - rva) : (uint32_t)sizeof(page);
        if (proc_read(pid, base + rva, (uint8_t *)page, chunk))
            continue;
        for (uint32_t i = 0; i < chunk / 8u; i++) {
            if (page[i] == hook_va)
                return 1;
            if (page[i] == fn_rs) {
                uint64_t slot = base + rva + (uint64_t)i * 8u;
                if (hook_got_slot(pid, slot, fn_rs, hook_va)) {
                    logmsg("OK", "shortcuts: hooked scePadReadState GOT 0x%x -> 0x%llx",
                           rva + i * 8u, (unsigned long long)hook_va);
                    return 1;
                }
            }
        }
    }
    return 0;
}

void hook_fg_rt_upscalers(uint32_t pid, uint64_t base) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint64_t cave_va = g_fg_cave_va;
    uint64_t hook_taa = 0, hook_pssr = 0;
    uint64_t cur_taa = 0, cur_pssr = 0;
    unsigned t;

    if (cave_va) {
        hook_taa  = cave_va + FG_ENTRY_TAA2U_EXEC;
        hook_pssr = cave_va + FG_ENTRY_PSSR_EXEC;
    } else {
        /* FG is OFF: install a 64-byte pass-through counter stub so Pause/Map 120 FPS
         * can reliably detect 3D upscaler pause/resume in VRR LFC and native modes. */
        uint8_t stub[64], cur_cave[64];
        uint64_t cnt_va = base + prof->fg_rt_ctx_rva + offsetof(struct fg_rt_ctx, exec_count);
        int cave_st;
        build_exec_cnt_stub(stub,      cnt_va, base + prof->taa2u_exec_rva);
        build_exec_cnt_stub(stub + 32, cnt_va, base + prof->pssr_exec_rva);
        if (proc_read(pid, base + prof->pause120_cave_rva, cur_cave, sizeof(cur_cave)))
            return;
        cave_st = region_clean_or_matches(cur_cave, stub, sizeof(stub));
        if (cave_st < 0)
            return;
        if (cave_st == 0) {
            if (proc_write(pid, base + prof->pause120_cave_rva, stub, sizeof(stub)) ||
                proc_read(pid, base + prof->pause120_cave_rva, cur_cave, sizeof(cur_cave)) ||
                memcmp(cur_cave, stub, sizeof(stub)) != 0)
                return;
        }
        hook_taa  = base + prof->pause120_cave_rva;
        hook_pssr = base + prof->pause120_cave_rva + 32u;
    }

    for (t = 0; t < FG_RT_REL_TRIES; t++) {
        if (kill((pid_t)pid, 0) != 0)
            return;
        if (!proc_read(pid, base + prof->taa2u_exec_vtable_rva, (uint8_t *)&cur_taa, 8) &&
            !proc_read(pid, base + prof->pssr_exec_vtable_rva, (uint8_t *)&cur_pssr, 8) &&
            cur_taa != 0 && cur_pssr != 0)
            break;
        usleep(FG_RT_REL_USEC);
    }

    if (cur_taa == base + prof->taa2u_exec_rva &&
        hook_got_slot(pid, base + prof->taa2u_exec_vtable_rva, base + prof->taa2u_exec_rva, hook_taa))
        logmsg("OK", "%s: hooked TAA2U::Execute -> 0x%llx",
               cave_va ? "fg_rt" : "pause120", (unsigned long long)hook_taa);

    if (cur_pssr == base + prof->pssr_exec_rva &&
        hook_got_slot(pid, base + prof->pssr_exec_vtable_rva, base + prof->pssr_exec_rva, hook_pssr))
        logmsg("OK", "%s: hooked PSSR::Execute -> 0x%llx",
               cave_va ? "fg_rt" : "pause120", (unsigned long long)hook_pssr);

    if (cave_va)
        try_hook_pad_atw(pid, base);
}

static int try_hook_dcb_set_flip(uint32_t pid, uint64_t base, uint64_t fg_buf_va) {
    const struct vt_build_profile *prof = vt_profile_get();
    static const char *const names[] = {
        "sceAgcDcbSetFlip", "sceAgcAcbSetFlip", "sceAgcSetFlip"
    };
    uint32_t agc_h = 0;
    uint64_t fn = 0, hook_sf;
    uint64_t page[512];
    uint32_t rva;
    size_t ni;

    if (!g_fg_cave_va || !fg_buf_va)
        return 0;
    if (kernel_dynlib_handle((pid_t)pid, "libSceAgc.sprx", &agc_h) != 0 || !agc_h)
        return 0;
    for (ni = 0; ni < sizeof(names) / sizeof(names[0]); ni++) {
        fn = (uint64_t)kernel_dynlib_dlsym((pid_t)pid, agc_h, names[ni]);
        if (fn)
            break;
    }
    if (!fn) {
        logmsg("INFO", "fg_rt: libSceAgc.sprx loaded (0x%x), no sceAgc*SetFlip sym", agc_h);
        return 1; /* stop retrying */
    }
    if (proc_write(pid, fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF +
                   offsetof(struct fg_pace_ctl, fn_dcb_set_flip),
                   (const uint8_t *)&fn, 8))
        return 0;

    hook_sf = g_fg_cave_va + FG_ENTRY_DCB_SET_FLIP;
    for (rva = prof->got_start_rva; rva < prof->got_end_rva; rva += sizeof(page)) {
        uint32_t chunk = (prof->got_end_rva - rva < sizeof(page))
                         ? (prof->got_end_rva - rva) : (uint32_t)sizeof(page);
        if (proc_read(pid, base + rva, (uint8_t *)page, chunk))
            continue;
        uint32_t i, n = chunk / 8u;
        for (i = 0; i < n; i++) {
            if (page[i] == hook_sf)
                return 1;
            if (page[i] == fn) {
                uint32_t slot = rva + i * 8u;
                if (hook_got_slot(pid, base + slot, fn, hook_sf)) {
                    logmsg("OK", "fg_rt: hooked %s GOT 0x%x -> 0x%llx (late)",
                           names[ni], slot, (unsigned long long)hook_sf);
                    return 1;
                }
                logmsg("WARN", "fg_rt: %s GOT 0x%x hook failed (rolled back)", names[ni], slot);
                return 0;
            }
        }
    }
    logmsg("INFO", "fg_rt: %s sym=0x%llx (not in eboot GOT)", names[ni], (unsigned long long)fn);
    return 1;
}

void wait_and_dump_fg_runtime(uint32_t pid, uint64_t base, uint32_t weather_fix) {
    const struct vt_build_profile *prof = vt_profile_get();
    struct fg_rt_ctx ctx;
    unsigned t, pad_tries = 0, sf_tries = 0;
    int exited = 0, pad_hooked = g_fg_pad_hooked, sf_hooked = 0;

    memset(&ctx, 0, sizeof(ctx));
    for (t = 0; t < FG_RT_WAIT_TRIES * 2u; t++) {
        if (kill((pid_t)pid, 0) != 0) {
            exited = 1;
            break;
        }
        if (!proc_read(pid, base + prof->fg_rt_ctx_rva, (uint8_t *)&ctx, (uint32_t)sizeof(ctx))) {
            /* 500 ms gate (25 * 20 ms) + 10-try cap on late GOT scans */
            if (!pad_hooked && ctx.exec_count >= 10u && (t % 25u) == 0u) {
                pad_hooked = try_hook_pad_atw(pid, base);
                if (!pad_hooked && ++pad_tries >= 10u) {
                    logmsg("INFO", "fg_rt: scePadReadState GOT not found after 10 tries, stopping scan");
                    pad_hooked = 1;
                }
            }
            if (!sf_hooked && ctx.exec_count >= 10u && ctx.fg_buf_va != 0ull && (t % 25u) == 0u) {
                sf_hooked = try_hook_dcb_set_flip(pid, base, ctx.fg_buf_va);
                if (!sf_hooked && ++sf_tries >= 10u) {
                    logmsg("INFO", "fg_rt: sceAgcDcbSetFlip GOT not found after 10 tries, stopping scan");
                    sf_hooked = 1;
                }
            }
            if (ctx.exec_count >= 920u)
                break;
        }
        /* Keep Web UI responsive during the 60s FG telemetry warmup */
        vt_bridge_poll((int)(FG_RT_WAIT_USEC / 1000u));
    }

    if (exited)
        logmsg("WARN", "fg_rt: game exited during wait (last snapshot below)");

    logmsg("OK", "fg_rt: cave=0x%llx flips=%u execs=%u mode=%u (%s) dt=%u us avg=%u us buf_mask=0x%x",
           (unsigned long long)g_fg_cave_va, ctx.flip_count, ctx.exec_count, ctx.exec_mode,
           ctx.exec_mode == 6u ? "TAA2U" : (ctx.exec_mode == 5u ? "PSSR" : "?"),
           ctx.last_dt_us, ctx.avg_dt_us, ctx.buf_idx_mask);
    logmsg("INFO", "fg_rt: vo_handle=%d swap[0]=0x%llx swap[1]=0x%llx reg_state=0x%x",
           ctx.vo_handle, (unsigned long long)ctx.swap_bufs[0],
           (unsigned long long)ctx.swap_bufs[1], ctx.reg_state);
    logmsg("OK", "fg_rt: buf[2..3] alloc_rc=0x%x map_rc=0x%x reg_rc=0x%x va=0x%llx phys=0x%llx",
           (unsigned)ctx.fg_alloc_rc, (unsigned)ctx.fg_map_rc, (unsigned)ctx.fg_buf_rc,
           (unsigned long long)ctx.fg_buf_va, (unsigned long long)ctx.fg_buf_phys);
    logmsg("INFO", "fg_rt: flip_st_rc=0x%x count=%llu proc_t=%llu flipArg=%lld curBuf=%d qNum=%d",
           (unsigned)ctx.flip_st_rc,
           (unsigned long long)ctx.flip_st_raw[0],
           (unsigned long long)ctx.flip_st_raw[1],
           (long long)ctx.flip_st_raw[3],
           (int)(ctx.flip_st_raw[7] & 0xffffffffu),
           (int)(ctx.flip_st_raw[6] & 0xffffffffu));
    logmsg("OK", "fg_rt: rate=%d flip_rc=0x%x saw_buf2=%u pace thr_rc=0x%x gpu_rc=0x%x fg_flips=%u skips=%u seq=%u/%u",
           ctx.game_flip_rate, (unsigned)ctx.test_flip_rc, ctx.saw_buf2,
           (unsigned)ctx.pace_thr_rc, (unsigned)ctx.gpu_rc1,
           ctx.fg_flip_cnt, ctx.fg_skip_cnt, ctx.gpu_done_seq, ctx.pending_seq);
    if (ctx.fg_buf_va) {
        struct fg_pace_ctl sched;
        memset(&sched, 0, sizeof(sched));
        if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_SCHED_OFF,
                       (uint8_t *)&sched, (uint32_t)sizeof(sched))) {
            logmsg("OK", "fg_rt: hw_sched real_flips=%u paced_us=%u last_real_us=%llu skip_why=(fence=%u gap=%u late=%u pend=%u rc=%u)",
                   sched.real_flips, sched.paced_frame_us,
                   (unsigned long long)sched.last_real_us,
                   sched.skip_fence, sched.skip_gap, sched.skip_late,
                   sched.skip_pend, sched.skip_rc);
            logmsg("OK", "fg_rt: atw pad_calls=%u h=%d stick=(%d,%d) calib=%u sens=(%.1f,%.1f)",
                   sched.pad_calls, sched.pad_handle, sched.pad_rx, sched.pad_ry,
                   sched.atw_calib_n,
                   (double)sched.atw_sens_x_q8 / 256.0,
                   (double)sched.atw_sens_y_q8 / 256.0);
            if (sched.sf_calls) {
                struct fg_rt_ctrl ctrl;
                const char *mstr = "Low-Latency";
                memset(&ctrl, 0, sizeof(ctrl));
                if (!proc_read(pid, base + prof->fg_rt_ctrl_rva, (uint8_t *)&ctrl, (uint32_t)sizeof(ctrl))) {
                    if (ctrl.fg_mode == 1u) mstr = "Smooth 2x";
                    else if (ctrl.fg_mode == 2u) mstr = "Smooth 3x";
                    else if (ctrl.fg_mode == 3u) mstr = "MOTION 2x";
                }
                uint32_t done_idx = (sched.held_head ? (sched.held_head - 1u) : 0u) & 3u;
                logmsg("INFO", "fg_rt: setflip calls=%u dcb=%u q=%u/%u eop=0x%llx:0x%x (%s)",
                       sched.sf_calls, sched.dcb_calls, sched.held_head, sched.held_tail,
                       (unsigned long long)sched.held_q[done_idx].eop_va,
                       sched.held_q[done_idx].eop_val, mstr);
            }
        }
        uint32_t vel_td[8];
        memset(vel_td, 0, sizeof(vel_td));
        if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_VEL_TD_OFF, (uint8_t *)vel_td, (uint32_t)sizeof(vel_td))) {
            uint32_t vw = vel_td[0] ? ((((vel_td[2] & 0xfffu) << 2) | ((vel_td[1] >> 30) & 3u)) + 1u) : 0u;
            uint32_t vh = vel_td[0] ? (((vel_td[2] >> 14) & 0x3fffu) + 1u) : 0u;
            logmsg("OK", "fg_rt: T# vel @+0x01fe0180 (%ux%u) swap=%ux%u (%s): %08x %08x %08x %08x %08x %08x %08x %08x",
                   vw, vh, (unsigned)(ctx.swap_w ? ctx.swap_w : 3840u), (unsigned)(ctx.swap_h ? ctx.swap_h : 2160u),
                   (ctx.reg_state & FG_BUFFER_UNSUPPORTED) ? "unsupported" :
                   !(ctx.reg_state & FG_BUFFER_REGISTERED) ? "pending" :
                   (ctx.reg_state & FG_BUFFER_SDR) ? "SDR" : "HDR",
                   vel_td[0], vel_td[1], vel_td[2], vel_td[3],
                   vel_td[4], vel_td[5], vel_td[6], vel_td[7]);
        }
        uint32_t dep_td[8];
        memset(dep_td, 0, sizeof(dep_td));
        if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_DEP_TD_OFF, (uint8_t *)dep_td, (uint32_t)sizeof(dep_td)) &&
            dep_td[0] != 0u) {
            uint32_t dw = (((dep_td[2] & 0xfffu) << 2) | ((dep_td[1] >> 30) & 3u)) + 1u;
            uint32_t dh = ((dep_td[2] >> 14) & 0x3fffu) + 1u;
            logmsg("OK", "fg_rt: T# depth @+0x01fe01a0 (%ux%u): %08x %08x %08x %08x",
                   dw, dh, dep_td[0], dep_td[1], dep_td[2], dep_td[3]);
        }
        if (ctx.swap_bufs[0] && ctx.swap_bufs[1]) {
            uint64_t mid_off = (ctx.swap_w == 1920u) ? 0x00200000ull :
                               (ctx.swap_w == 2560u) ? 0x00400000ull : 0x00a00000ull;
            uint32_t s0[16], s1[16], b2[16];
            if (!proc_read(pid, ctx.swap_bufs[0] + mid_off, (uint8_t *)s0, sizeof(s0)) &&
                !proc_read(pid, ctx.swap_bufs[1] + mid_off, (uint8_t *)s1, sizeof(s1)) &&
                !proc_read(pid, ctx.fg_buf_va    + mid_off, (uint8_t *)b2, sizeof(b2))) {
                int nz = 0, eq0 = 0, eq1 = 0, s01 = 0, k;
                for (k = 0; k < 16; k++) {
                    if (b2[k] != 0u) nz++;
                    if (b2[k] == s0[k]) eq0++;
                    if (b2[k] == s1[k]) eq1++;
                    if (s0[k] == s1[k]) s01++;
                }
                logmsg("INFO", "fg_rt: mid_px nz=%d/16 eq0=%d eq1=%d s01=%d s0=%08x,%08x s1=%08x,%08x b2=%08x,%08x",
                       nz, eq0, eq1, s01, s0[0], s0[1], s1[0], s1[1], b2[0], b2[1]);
            }
        }
        {
            float dbg[2] = { 0.0f, 0.0f };
            if (!proc_read(pid, ctx.fg_buf_va + FG_SCRATCH_OFF + FG_DESC0_OFF + 0xd0ull,
                           (uint8_t *)dbg, sizeof(dbg))) {
                logmsg("INFO", "fg_rt: dbg_mid(1600,1000) raw_mv=(%.2f,%.2f)",
                       (double)dbg[0], (double)dbg[1]);
            }
        }
    }
    if (weather_fix && prof->fg_weather_state_rva) {
        int32_t w[28];
        memset(w, 0, sizeof(w));
        if (!proc_read(pid, base + prof->fg_weather_state_rva, (uint8_t *)w, (uint32_t)sizeof(w))) {
            float interp = 0.0f, t_interp = 0.0f, t_dur = 0.0f, t_el = 0.0f;
            memcpy(&interp, &w[2], 4);
            memcpy(&t_interp, &w[24], 4);
            memcpy(&t_dur, &w[25], 4);
            memcpy(&t_el, &w[26], 4);
            logmsg("INFO", "weather_fix: prev=%d next=%d interp=%.2f force=%d ovr=%d cyc=%d->%d t=%.2f (%.1f/%.1fs)",
                   w[0], w[1], (double)interp, w[3], w[5], w[22], w[23],
                   (double)t_interp, (double)t_el, (double)t_dur);
        }
    }
}

#else
int find_clean_exec_cave(uint32_t pid, uint64_t base,
                         const uint8_t *patched_blob, size_t blob_sz,
                         size_t magic_off, uint64_t *out_va) {
    const struct vt_build_profile *prof = vt_profile_get();
    uint8_t tail[FG_PASS2_END_RVA - FG_RT_CAVE_MIN_RVA];
    size_t tail_sz = (size_t)(prof->fg_pass2_end_rva - prof->fg_rt_cave_min_rva);
    uint32_t rva = 0;
    if (tail_sz > sizeof(tail))
        tail_sz = sizeof(tail);
    if (blob_sz == 0u || blob_sz > tail_sz)
        return 0;
    if (proc_read(pid, base + prof->fg_rt_cave_min_rva, tail, (uint32_t)tail_sz))
        return 0;
    if (fg_find_eboot_cave_rva(tail, tail_sz, patched_blob, blob_sz, magic_off, &rva)) {
        *out_va = base + rva;
        return 1;
    }
    return 0;
}
int install_fg_runtime(uint32_t pid, uint64_t base, int *frozen, int *already, uint32_t output_res) {
    (void)pid; (void)base; (void)frozen; (void)already; (void)output_res; return 0;
}
void hook_fg_rt_upscalers(uint32_t pid, uint64_t base) { (void)pid; (void)base; }
int  try_hook_pad_shortcut(uint32_t pid, uint64_t base) { (void)pid; (void)base; return 0; }
void wait_and_dump_fg_runtime(uint32_t pid, uint64_t base, uint32_t weather_fix) {
    (void)pid; (void)base; (void)weather_fix;
}
#endif
