/* vt_web.h -- Lightweight embedded HTTP server & JSON REST API for ViceTuner. */
#ifndef VT_WEB_H
#define VT_WEB_H

#include "vt_camera.h"
#include "vt_config.h"
#include "vt_timecycle.h"

#include <stddef.h>
#include <stdint.h>

struct vt_state {
    struct vt_config      cfg;
    struct vt_sliders     sliders;
    struct vt_shm         shm;
    struct vt_camera_cfg  cam;
    struct vt_camera_shm  cam_shm;
    uint32_t              lod_lock;
    uint32_t              sky_fix;
    uint32_t              quality_lock;
    /* Live FG telemetry sampled from FG_RT_CTX_RVA */
    uint32_t              fg_flips;
    uint32_t              fg_skips;
    uint32_t              fg_avg_dt_us;
    uint32_t              fg_rate;
    uint32_t              fg_reg_state;
    /* Live LFC telemetry sampled from LFC_RT_CTX_RVA */
    int32_t               lfc_rate;         /* flip rate in effect, -1 = runtime not active */
    uint32_t              lfc_changes;      /* flip rate changes it has made */
    /* Console hardware, thermal & compatibility telemetry */
    int                   cpu_temp_c;
    int                   soc_temp_c;
    int                   is_pro;           /* 0 = Base PS5, 1 = PS5 Pro */
    uint32_t              fw_ver;           /* kernel_get_fw_version()   */
    int                   hz120_active;     /* 0 = 60 Hz, 1 = 120 Hz     */
    int                   vrr_on;           /* -1 = unknown, 0 = OFF, 1 = ON */
    uint16_t              vrr_min_hz;       /* VRR min Hz (e.g. 48) or 0 */
    uint16_t              vrr_max_hz;       /* VRR max Hz (e.g. 120) or 0 */
    int                   fg_cave_conflict; /* 1 = .text cave occupied   */
    int                   xom_mode;         /* 1 = execute-only .text (Data-Only) */
    uint32_t              fps_hold;         /* data-only FPS cap for FrameGen, 0 = none */
    int                   data_fg;          /* enum data_fg_state (data-only FrameGen) */
    uint8_t               xom_applied_lock; /* live g_applied_framelock in XOM    */
    char                  title_id[16];
    int                   game_attached;
    int                   game_pid;
    uint64_t              game_base;
    float                 live_fps;
    float                 auto_lod;
    uint32_t              drs_pct;          /* current live DRS % (0 if inactive) */
    uint32_t              drs_max_pct;      /* boot render scale ceiling %        */
    uint32_t              drs_out_res;      /* boot output_res (0/1440/1080)      */
    void                (*on_live_update)(struct vt_state *st);
    void                (*on_camera_update)(struct vt_state *st);
    void                (*on_lod_lock_update)(struct vt_state *st);
    void                (*on_config_save)(struct vt_state *st);
};

int  vt_web_get_local_ip(char *buf, size_t cap);
int  vt_web_start(uint16_t port);
int  vt_web_poll(int srv_fd, struct vt_state *st, int timeout_ms);
void vt_web_stop(int srv_fd);

#endif /* VT_WEB_H */
