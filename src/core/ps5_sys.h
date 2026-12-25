/* ps5_sys.h -- PS5 OS integration: logging, notifications, single-instance lock,
 * process enumeration and target memory I/O. */
#ifndef PS5_SYS_H
#define PS5_SYS_H

#include <stdint.h>

#define MAX_EBOOTS 16

struct eboot_proc {
    uint32_t pid;
    char titleid[16];
};

void ps5_sys_init_clock(void);
unsigned long elapsed_ms(void);
void ps5_log_open(const char *log_dir, const char *log_path);
void ps5_log_flush(void);
void ps5_sys_cleanup(void);
void notify(const char *fmt, ...);
void notify_raw(const char *fmt, ...);

int  lock_instance(const char *proc_name, uint16_t lock_port, int *replaced);
int  eboot_base(uint32_t pid, uint64_t *base);

/* For data-only Frame Generation (data_fg.c, data_mem.c). */
/* Reads up to 8 bytes for real: fails when a "successful" read copied nothing (14.xx). */
int  proc_read_verified(uint32_t pid, uint64_t addr, void *out, uint32_t len);
/* Protection of the mapping holding [addr, addr+len): 1 = found (*prot set),
 * 0 = not inside one mapping, -1 = the map could not be read. */
int  proc_region_prot(uint32_t pid, uint64_t addr, uint32_t len, uint32_t *prot);
/* Protection byte of the mapping(s) holding [addr, addr+len), straight from the kernel's
 * map entry: read (-1 on error) and set (0 on success). Covers the whole mapping. */
int  proc_map_prot(uint32_t pid, uint64_t addr, uint32_t len);
int  proc_set_map_prot(uint32_t pid, uint64_t addr, uint32_t len, int prot);
int  proc_alive(uint32_t pid);
/* Address of a libkernel function in the game, 0 = not found. */
uint64_t proc_libkernel_sym(uint32_t pid, const char *name);
/* Stops (1) or resumes (0) the game. Returns 0 on success. */
int  proc_pause(uint32_t pid, int stop);
/* Writes plain read-only data (r--, never executable): refuses anything else. */
int  proc_write_rodata(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len);
/* While on, proc_write() refuses anything that is not plain rw- data. */
void proc_restrict_writes_to_data(int on);
/* on = 1: every later write fails at once instead of reaching the kernel. For when one got
 * stuck there: a second one would hang the whole payload. */
void proc_block_writes(int on);

int  check_eboot_text_xom(uint32_t pid, uint64_t base, uint32_t *out_prot);
int  verify_rw_scratch_page(uint32_t pid, uint64_t base, uint32_t rva, uint32_t size);
int  verify_ro_data_range(uint32_t pid, uint64_t base, uint32_t rva, uint32_t size);
void log_eboot_vmas(uint32_t pid, uint64_t base);
int  list_eboot_procs(struct eboot_proc out[MAX_EBOOTS], unsigned *count);

#endif /* PS5_SYS_H */
