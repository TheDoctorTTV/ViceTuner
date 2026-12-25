/* ps5_sys.c -- PS5 OS integration: logging, notifications, single-instance lock,
 * process enumeration and target memory I/O. */
#include "ps5_sys.h"
#include "proc_io.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef HOST_TEST
#include <sys/sysctl.h>
#include <sys/user.h>
#include "ptwalk.h"
#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>
#endif

#define PID_PATH     "/system_tmp/gtavi-unlockfps.pid"
#define APP_INFO_LEN 0x100

typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;

#ifndef HOST_TEST
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
int sceKernelGetAppInfo(pid_t pid, void *info);
#endif

static FILE *g_log;
static struct timespec g_t0;
static int g_lock = -1;

void ps5_sys_init_clock(void) {
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
}

unsigned long elapsed_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long)((long long)(t.tv_sec - g_t0.tv_sec) * 1000 +
                           (t.tv_nsec - g_t0.tv_nsec) / 1000000);
}

void ps5_log_open(const char *log_dir, const char *log_path) {
    char prev_path[192];
    mkdir(log_dir, 0777);
    if (log_path && snprintf(prev_path, sizeof(prev_path), "%s.prev", log_path) < (int)sizeof(prev_path))
        rename(log_path, prev_path);
    g_log = fopen(log_path, "w");
}

void ps5_log_flush(void) {
    if (g_log) {
        fflush(g_log);
        fsync(fileno(g_log));
    }
}

void ps5_sys_cleanup(void) {
    if (g_lock >= 0) {
        close(g_lock);
        g_lock = -1;
    }
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
}

void logmsg(const char *lvl, const char *fmt, ...) {
    char msg[256];
    unsigned long ms = elapsed_ms();
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (g_log) {
        fprintf(g_log, "[%4lu.%03lu] %-4s %s\n", ms / 1000, ms % 1000, lvl, msg);
        fflush(g_log);
        if (lvl && (strcmp(lvl, "WARN") == 0 || strcmp(lvl, "ERROR") == 0 ||
                    strcmp(lvl, "NOTE") == 0))
            fsync(fileno(g_log));
    }
#ifndef HOST_TEST
    klog_printf("[vicetuner] %s %s\n", lvl, msg);
#else
    fprintf(stderr, "[vicetuner] %s %s\n", lvl, msg);
#endif
}

static void send_notification(const char *prefix, const char *fmt, va_list ap) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    int plen = snprintf(req.message, sizeof(req.message), "%s", prefix);
    if (plen >= 0 && (size_t)plen < sizeof(req.message))
        vsnprintf(req.message + plen, sizeof(req.message) - (size_t)plen, fmt, ap);
    logmsg("NOTE", "%s", req.message);
#ifndef HOST_TEST
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
}

void notify(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    send_notification("ViceTuner: ", fmt, ap);
    va_end(ap);
}

void notify_raw(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    send_notification("", fmt, ap);
    va_end(ap);
}

static void write_pid_file(void) {
#ifndef HOST_TEST
    char tmp[128];
    FILE *f;
    snprintf(tmp, sizeof(tmp), "%s.tmp", PID_PATH);
    f = fopen(tmp, "w");
    if (!f)
        return;
    if (fprintf(f, "%ld\n", (long)getpid()) > 0 && fflush(f) == 0 && fclose(f) == 0) {
        if (rename(tmp, PID_PATH) != 0)
            remove(tmp);
    } else {
        fclose(f);
        remove(tmp);
    }
#endif
}

static void stop_old_instance(const char *proc_name, int sig) {
#ifndef HOST_TEST
    pid_t me = getpid();
    pid_t file_pid = 0;
    FILE *f = fopen(PID_PATH, "r");
    if (f) {
        long p = 0;
        if (fscanf(f, "%ld", &p) == 1 && p > 0 && (pid_t)p != me)
            file_pid = (pid_t)p;
        fclose(f);
    }
    {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
        size_t size = 0;
        uint8_t *buf, *ptr;
        if (!sysctl(mib, 4, NULL, &size, NULL, 0) && size > 0 && (buf = malloc(size))) {
            if (!sysctl(mib, 4, buf, &size, NULL, 0)) {
                for (ptr = buf; ptr < buf + size;) {
                    struct kinfo_proc *ki = (struct kinfo_proc *)ptr;
                    if (ki->ki_structsize <= 0)
                        break;
                    ptr += ki->ki_structsize;
                    if (ki->ki_pid <= 0 || ki->ki_pid == me)
                        continue;
                    /* Only signal a PID (including one from PID_PATH) after verifying its
                     * process identity matches proc_name, preventing recycled-PID kills. */
                    if (!strcmp(ki->ki_tdname, proc_name) || !strcmp(ki->ki_comm, proc_name)) {
                        kill(ki->ki_pid, sig);
                        if (ki->ki_pid == file_pid)
                            file_pid = 0;
                    }
                }
            }
            free(buf);
        }
    }
#else
    (void)proc_name;
    (void)sig;
#endif
}

int lock_instance(const char *proc_name, uint16_t lock_port, int *replaced) {
    struct sockaddr_in sa;
    int attempt;

    *replaced = 0;
    g_lock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_lock < 0)
        return 0;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(lock_port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!bind(g_lock, (struct sockaddr *)&sa, sizeof(sa))) {
        write_pid_file();
        return 0;
    }

    /* Issue #50: replace an older running daemon so updated config takes effect */
    stop_old_instance(proc_name, SIGTERM);
    for (attempt = 0; attempt < 26; attempt++) {
        if (attempt == 20)
            stop_old_instance(proc_name, SIGKILL);
        usleep(50000);
        if (!bind(g_lock, (struct sockaddr *)&sa, sizeof(sa))) {
            *replaced = 1;
            write_pid_file();
            return 0;
        }
    }

    close(g_lock);
    g_lock = -1;
    return -1;
}

int proc_read(uint32_t pid, uint64_t addr, uint8_t *out, uint32_t len) {
#ifndef HOST_TEST
    return mdbg_copyout((pid_t)pid, (intptr_t)addr, out, len) ? -1 : 0;
#else
    (void)pid; (void)addr; (void)out; (void)len;
    return -1;
#endif
}

/* mdbg_copyout() can report success without copying anything on 14.xx, so read
 * twice over different fill bytes: only memory that was really copied agrees. */
int proc_read_verified(uint32_t pid, uint64_t addr, void *out, uint32_t len) {
    uint8_t a[8], b[8];
    if (len > sizeof(a))
        return -1;
    memset(a, 0xa5, sizeof(a));
    memset(b, 0x5a, sizeof(b));
    if (proc_read(pid, addr, a, len) || proc_read(pid, addr, b, len) ||
        memcmp(a, b, len) != 0)
        return -1;
    memcpy(out, a, len);
    return 0;
}

int proc_region_prot(uint32_t pid, uint64_t addr, uint32_t len, uint32_t *prot) {
#ifndef HOST_TEST
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t sz = 0;
    uint8_t *buf, *ptr;
    int found = 0;

    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0)
        return -1;
    sz += sz / 4u + 4096u;
    buf = (uint8_t *)malloc(sz);
    if (!buf)
        return -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) != 0) {
        free(buf);
        return -1;
    }
    for (ptr = buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= buf + sz;) {
        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > buf + sz)
            break;
        ptr += (size_t)kv->kve_structsize;
        if (addr >= kv->kve_start && addr + len <= kv->kve_end) {
            *prot = (uint32_t)kv->kve_protection;
            found = 1;
            break;
        }
    }
    free(buf);
    return found;
#else
    (void)pid; (void)addr; (void)len; (void)prot;
    return -1;
#endif
}

int proc_map_prot(uint32_t pid, uint64_t addr, uint32_t len) {
#ifndef HOST_TEST
    return kernel_get_vmem_protection((pid_t)pid, (intptr_t)addr, len);
#else
    (void)pid; (void)addr; (void)len;
    return -1;
#endif
}

int proc_set_map_prot(uint32_t pid, uint64_t addr, uint32_t len, int prot) {
#ifndef HOST_TEST
    return kernel_set_vmem_protection((pid_t)pid, (intptr_t)addr, len, prot);
#else
    (void)pid; (void)addr; (void)len; (void)prot;
    return -1;
#endif
}

uint64_t proc_libkernel_sym(uint32_t pid, const char *name) {
#ifndef HOST_TEST
    uint32_t h = 0;
    if (kernel_dynlib_handle((pid_t)pid, "libkernel.sprx", &h) || !h)
        return 0;
    return (uint64_t)kernel_dynlib_dlsym((pid_t)pid, h, name);
#else
    (void)pid; (void)name;
    return 0;
#endif
}

int proc_alive(uint32_t pid) {
#ifndef HOST_TEST
    return kill((pid_t)pid, 0) == 0;
#else
    (void)pid;
    return 0;
#endif
}

int proc_pause(uint32_t pid, int stop) {
#ifndef HOST_TEST
    if (kill((pid_t)pid, stop ? SIGSTOP : SIGCONT))
        return -1;
    if (stop)
        usleep(5000); /* let every thread reach the stop */
    return 0;
#else
    (void)pid; (void)stop;
    return -1;
#endif
}

#ifndef HOST_TEST
static int g_data_writes_only;
#endif

static volatile int g_writes_blocked;

void proc_block_writes(int on) {
    g_writes_blocked = on;
}

void proc_restrict_writes_to_data(int on) {
#ifndef HOST_TEST
    g_data_writes_only = on;
    ptwalk_require_nx(on);
#else
    (void)on;
#endif
}

int proc_write_rodata(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
#ifndef HOST_TEST
    uint32_t prot = 0;
    int rc;
    if (g_writes_blocked)
        return -1;
    if (proc_region_prot(pid, addr, len, &prot) != 1 || !(prot & KVME_PROT_READ) ||
        (prot & KVME_PROT_EXEC)) {
        logmsg("WARN", "write guard: refused read-only write to 0x%llx (prot=0x%x)",
               (unsigned long long)addr, prot);
        return -1;
    }
    ptwalk_require_nx(1);
    rc = ptwalk_write(pid, addr, data, len);
    ptwalk_require_nx(g_data_writes_only);
    if (rc != PTWALK_OK)
        logmsg("WARN", "write guard: read-only write failed (rc %d, prot=0x%x)", rc, prot);
    return rc == PTWALK_OK ? 0 : -1;
#else
    (void)pid; (void)addr; (void)data; (void)len;
    return -1;
#endif
}

int proc_write(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len) {
#ifndef HOST_TEST
    if (g_writes_blocked)
        return -1;
    if (g_data_writes_only) {
        uint32_t prot = 0;
        if (proc_region_prot(pid, addr, len, &prot) != 1 ||
            (prot & (KVME_PROT_READ | KVME_PROT_WRITE)) != (KVME_PROT_READ | KVME_PROT_WRITE) ||
            (prot & KVME_PROT_EXEC)) {
            logmsg("WARN", "write guard: refused 0x%llx (prot=0x%x)",
                   (unsigned long long)addr, prot);
            return -1;
        }
    }
    if ((kernel_get_fw_version() & 0xffff0000u) >= 0x08400000u) {
        int rc = ptwalk_write(pid, addr, data, len);
        if (rc == PTWALK_OK)
            return 0;
        if (rc == PTWALK_REFUSED) {
            logmsg("WARN", "write guard: refused 0x%llx (executable page)",
                   (unsigned long long)addr);
            return -1;
        }
        logmsg("WARN", "DMAP write failed (rc %d), trying mdbg", rc);
    }
    return mdbg_copyin((pid_t)pid, data, (intptr_t)addr, len) ? -1 : 0;
#else
    (void)pid; (void)addr; (void)data; (void)len;
    return -1;
#endif
}

int eboot_base(uint32_t pid, uint64_t *base) {
#ifndef HOST_TEST
    uint32_t handle;
    intptr_t b;
    if (kernel_dynlib_handle((pid_t)pid, "eboot.bin", &handle))
        return -1;
    b = kernel_dynlib_mapbase_addr((pid_t)pid, handle);
    if (b <= 0)
        return -1;
    *base = (uint64_t)b;
    return 0;
#else
    (void)pid; (void)base;
    return -1;
#endif
}

int check_eboot_text_xom(uint32_t pid, uint64_t base, uint32_t *out_prot) {
#ifndef HOST_TEST
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0;
    uint8_t *vm_buf, *ptr;
    uint64_t probe = base + 0x1000ull;
    int is_xom = 0;

    if (out_prot) *out_prot = 0u;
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
        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;
        if (probe >= kv->kve_start && probe < kv->kve_end) {
            uint32_t prot = (uint32_t)kv->kve_protection;
            if (out_prot) *out_prot = prot;
            is_xom = ((prot & (KVME_PROT_READ | KVME_PROT_EXEC)) == KVME_PROT_EXEC);
            logmsg("INFO",
                   "eboot .text VMA [0x%llx..0x%llx] prot=0x%x (%s)",
                   (unsigned long long)kv->kve_start,
                   (unsigned long long)kv->kve_end, prot,
                   is_xom ? "execute-only VMA; probing mdbg" : "readable");
            break;
        }
    }
    free(vm_buf);
    return is_xom;
#else
    (void)pid; (void)base;
    if (out_prot) *out_prot = 0x5u;
    return 0;
#endif
}

int verify_rw_scratch_page(uint32_t pid, uint64_t base, uint32_t rva, uint32_t size) {
#ifndef HOST_TEST
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0;
    uint8_t *vm_buf, *ptr;
    uint64_t want_lo = base + (uint64_t)rva;
    uint64_t want_hi = want_lo + (uint64_t)size;
    int found = 0, ok = 0;

    if (sysctl(mib, 4, NULL, &vm_sz, NULL, 0) != 0 || vm_sz == 0)
        return 1; /* transient sysctl failure: do not block boot */
    vm_sz += vm_sz / 4u + 4096u;
    vm_buf = (uint8_t *)malloc(vm_sz);
    if (!vm_buf)
        return 1;
    if (sysctl(mib, 4, vm_buf, &vm_sz, NULL, 0) != 0) {
        free(vm_buf);
        return 1;
    }
    for (ptr = vm_buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= vm_buf + vm_sz;) {
        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;
        if (want_lo >= kv->kve_start && want_hi <= kv->kve_end) {
            uint32_t prot = (uint32_t)kv->kve_protection;
            found = 1;
            ok = ((prot & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE)) &&
                 !(prot & KVME_PROT_EXEC);
            logmsg(ok ? "INFO" : "WARN",
                   "scratch: 0x%x %s (VMA [0x%llx..0x%llx] prot=0x%x)",
                   rva, ok ? "RW verified" : "NOT writable",
                   (unsigned long long)kv->kve_start,
                   (unsigned long long)kv->kve_end, prot);
            break;
        }
    }
    free(vm_buf);
    if (!found)
        logmsg("WARN", "scratch: 0x%x not inside any mapped VMA", rva);
    return found && ok;
#else
    (void)pid; (void)base; (void)rva; (void)size;
    return 1;
#endif
}

int verify_ro_data_range(uint32_t pid, uint64_t base, uint32_t rva, uint32_t size) {
#ifndef HOST_TEST
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0;
    uint8_t *vm_buf, *ptr;
    uint64_t want_lo = base + (uint64_t)rva;
    uint64_t want_hi = want_lo + (uint64_t)size;
    int ok = 0;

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
        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;
        if (want_lo >= kv->kve_start && want_hi <= kv->kve_end) {
            uint32_t prot = (uint32_t)kv->kve_protection;
            ok = ((prot & KVME_PROT_READ) != 0u) && ((prot & KVME_PROT_EXEC) == 0u);
            break;
        }
    }
    free(vm_buf);
    return ok;
#else
    (void)pid; (void)base; (void)rva; (void)size;
    return 0;
#endif
}

void log_eboot_vmas(uint32_t pid, uint64_t base) {
#ifndef HOST_TEST
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid };
    size_t vm_sz = 0;
    uint8_t *vm_buf, *ptr;
    unsigned logged = 0;

    if (sysctl(mib, 4, NULL, &vm_sz, NULL, 0) != 0 || vm_sz == 0)
        return;
    vm_sz += vm_sz / 4u + 4096u;
    vm_buf = (uint8_t *)malloc(vm_sz);
    if (!vm_buf)
        return;
    if (sysctl(mib, 4, vm_buf, &vm_sz, NULL, 0) != 0) {
        free(vm_buf);
        return;
    }
    for (ptr = vm_buf; ptr + offsetof(struct kinfo_vmentry, kve_path) <= vm_buf + vm_sz;) {
        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)ptr;
        if (kv->kve_structsize <= 0 || ptr + (size_t)kv->kve_structsize > vm_buf + vm_sz)
            break;
        ptr += (size_t)kv->kve_structsize;
        if (kv->kve_start >= base && kv->kve_start < base + 0x10000000ull && logged < 8u) {
            logmsg("INFO", "xom: diag VMA[%u] +0x%llx..+0x%llx (sz=0x%llx) prot=0x%x",
                   logged,
                   (unsigned long long)(kv->kve_start - base),
                   (unsigned long long)(kv->kve_end - base),
                   (unsigned long long)(kv->kve_end - kv->kve_start),
                   (unsigned)kv->kve_protection);
            logged++;
        }
    }
    free(vm_buf);
#else
    (void)pid; (void)base;
#endif
}

#ifndef HOST_TEST
static int find_titleid(const uint8_t *info, size_t len, char out[16]) {
    size_t i, k;
    for (i = 0; i + 9 <= len; i++) {
        for (k = 0; k < 9; k++) {
            uint8_t c = info[i + k];
            if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9'))
                break;
        }
        if (k == 9 && (i + 9 == len || info[i + 9] < '0' || info[i + 9] > '9')) {
            memcpy(out, info + i, 9);
            out[9] = 0;
            return 0;
        }
    }
    snprintf(out, 16, "?");
    return -1;
}
#endif

int list_eboot_procs(struct eboot_proc out[MAX_EBOOTS], unsigned *count) {
#ifndef HOST_TEST
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    uint8_t *buf, *p;
    uint8_t info[APP_INFO_LEN];
    *count = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !(buf = malloc(size)))
        return -1;
    if (sysctl(mib, 4, buf, &size, NULL, 0)) {
        free(buf);
        return -1;
    }
    for (p = buf; p < buf + size && *count < MAX_EBOOTS;) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0)
            break;
        p += ki->ki_structsize;
        if (strncmp(ki->ki_comm, "eboot.bin", 9) || ki->ki_pid <= 0)
            continue;
        memset(info, 0, sizeof(info));
        if (sceKernelGetAppInfo(ki->ki_pid, info))
            continue;
        out[*count].pid = (uint32_t)ki->ki_pid;
        find_titleid(info, sizeof(info), out[*count].titleid);
        (*count)++;
    }
    free(buf);
    return 0;
#else
    (void)out;
    *count = 0;
    return 0;
#endif
}
