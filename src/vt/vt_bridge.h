/* vt_bridge.h -- Integrates ViceTuner Web UI, Timecycle ReShade, Camera FOV/21:9,
 * Anti-Downgrade, Live Weather & Media Tile with the core UnlockFPS/FrameGen engine. */
#ifndef VT_BRIDGE_H
#define VT_BRIDGE_H

#include "vt_config.h"
#include "vt_web.h"

#include <stdint.h>

typedef int  (*vt_mem_read_fn)(uint32_t pid, uint64_t addr, uint8_t *out, uint32_t len);
typedef int  (*vt_mem_write_fn)(uint32_t pid, uint64_t addr, const uint8_t *data, uint32_t len);
typedef void (*vt_log_fn)(const char *lvl, const char *fmt, ...);
typedef void (*vt_cfg_apply_fn)(const struct vt_config *cfg, int live_only);
typedef void (*vt_temp_read_fn)(int *cpu_c, int *soc_c);
typedef void (*vt_vrr_read_fn)(int *vrr_on, uint16_t *min_hz, uint16_t *max_hz);
typedef void (*vt_notify_fn)(const char *fmt, ...);
typedef int  (*vt_hook_pad_fn)(uint32_t pid, uint64_t base);

struct vt_bridge_io {
    vt_mem_read_fn  read_mem;
    vt_mem_write_fn write_mem;
    vt_log_fn       log_fn;
    vt_cfg_apply_fn on_cfg_change;
    vt_temp_read_fn read_temps;
    vt_vrr_read_fn  read_vrr;
    vt_notify_fn    notify_fn;
    vt_hook_pad_fn  hook_pad_fn;
};

enum vt_hook_rc {
    VT_HOOK_OK            =  0,
    VT_HOOK_ALREADY       =  1,
    VT_HOOK_MISMATCH      = -1,
    VT_HOOK_CAVE_BUSY     = -2,
    VT_HOOK_WRITE_FAIL    = -3,
    VT_HOOK_ROLLBACK_FAIL = -4
};

enum vt_hook_rc vt_install_cave_hook(vt_mem_read_fn read_mem, vt_mem_write_fn write_mem,
                                     uint32_t pid,
                                     uint64_t cave_addr, const uint8_t *cave_bytes, uint32_t cave_len,
                                     uint64_t site_addr, const uint8_t *orig_bytes,
                                     const uint8_t *patch_bytes, uint32_t site_len);

enum vt_hook_rc vt_restore_hook_site(vt_mem_read_fn read_mem, vt_mem_write_fn write_mem,
                                     uint32_t pid, uint64_t site_addr,
                                     const uint8_t *orig_bytes, const uint8_t *patch_bytes,
                                     uint32_t site_len);

/* Runtime Diagnostics Mode: formats JSON report (hook states, compat flags, dry-run check). */
int vt_bridge_diagnostics_json(char *buf, size_t cap, int dry_run);

int  vt_bridge_init(const struct vt_bridge_io *io, struct vt_config *out_cfg,
                    char *out_url, size_t url_cap);
void vt_bridge_set_sysinfo(int is_pro, uint32_t fw_ver);
void vt_bridge_set_compat(int hz120_active, int fg_cave_conflict, const char *title_id);
void vt_bridge_set_drs_bounds(uint32_t boot_res_pct, uint32_t output_res);
void vt_bridge_attach(uint32_t pid, uint64_t base);
void vt_bridge_attach_ex(uint32_t pid, uint64_t base, int xom_mode);
void vt_bridge_set_xom_fps_scan(uint32_t lo_rva, uint32_t hi_rva);
int  vt_bridge_xom_active(void);
/* Data-only Frame Generation (data_fg.h): cap the data-only FPS target (0 = no cap), show its
 * state on the dashboard, and switch the setting off after a set-up that never finished. */
struct data_fg_stats;
void vt_bridge_set_fps_hold(uint32_t fps);
void vt_bridge_set_data_fg(int state, const struct data_fg_stats *s);
void vt_bridge_turn_off_fg(void);
void vt_bridge_detach(void);
void vt_bridge_poll(int timeout_ms);
void vt_bridge_shutdown(void);
void vt_bridge_reload_config(void);
const struct vt_config *vt_bridge_config(void);

#endif /* VT_BRIDGE_H */
