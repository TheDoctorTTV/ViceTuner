/* vt_config.h -- ViceTuner persistent configuration & JSON serialization. */
#ifndef VT_CONFIG_H
#define VT_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define VT_VERSION      "2.4.3b-fg9"
#define VT_DATA_DIR     "/data/vicetuner"
#define VT_CONFIG_PATH  "/data/vicetuner/config.txt"
#define VT_LEGACY_PATH  "/data/gtavi-unlockfps/fps.txt"
#define VT_LOG_PATH     "/data/vicetuner/vicetuner.log"
#define VT_DEFAULT_PORT 6160u

struct vt_config {
    /* Core UnlockFPS / FrameGen boot & live settings */
    uint32_t fps;             /* 30..120 (default 60) */
    uint32_t res_pct;         /* 0 = stock, 25..100 (default 50) */
    uint32_t refresh_hz;      /* 0 = auto, 60, or 120 */
    uint32_t output_res;      /* 0 = stock 4K, 1440, 1080 */
    uint32_t pro_highres;     /* 0/1 */
    uint32_t base_highres;    /* 0/1 */
    uint32_t pro_rt_half;     /* 0/1 */
    uint32_t pro_taa2u;       /* 0/1 */
    uint32_t low_shadows;     /* 0..3 */
    uint32_t low_reflections; /* 0/1 */
    uint32_t low_volumetric;  /* 0/1 */
    uint32_t lod_scale;       /* 0 = stock, 25..150 */
    uint32_t low_bvh;         /* 0/1 */
    uint32_t skip_intro;      /* 0/1: skip Rockstar logo on launch */
    uint32_t motion_blur;     /* 0/1 (default 1) */
    uint32_t close_fix;       /* 0/1 (default 0; opt-in for 01.000-01.002 only) */
    uint32_t weather_fix;     /* 0=off, 1=Dynamic Weather (All 181 Cycles, zero code cave) */
    uint32_t fg;              /* 0 = off, 1 = FrameGen (2, v2.0.0's VRR LFC, is read as lfc=1) */
    uint32_t fg_mode;         /* 0 = Low-Latency 2x, 1 = Smooth 2x, 2 = Smooth 3x, 3 = MOTION 2x */
    uint32_t fg_enhanced_hud; /* opt-in, MOTION only */
    uint32_t fg_classic;      /* 0/1: data-only mode, guess motion as up to fg8 (default 0) */
    uint32_t fg_sharpness;    /* 0..100: Native PS5 GPU RCAS sharpening on generated frames */
    uint32_t fg_depth_fx;     /* 0 = off, 1 = foreground-only RCAS, 2 = depth-aware Photo DoF */
    uint32_t fg_dof_focus;    /* 0..100: reversed-Z focal plane distance for Depth DoF (default 50) */
    uint32_t reflex;          /* 0/1: PS5 Reflex / Anti-Lag GPU EOP queue cap (default 0) */
    uint32_t atw;             /* 0/1: DualSense Depth-Aware ATW on generated frames (default 1) */
    uint32_t lfc;             /* 0/1: VRR LFC by flip rate on 120 Hz VRR; steps aside for FrameGen */
    uint32_t shortcuts;       /* 0/1: DualSense L1+R1+D-Pad live shortcuts (default 1) */

    /* ViceTuner Web UI & live tuner settings */
    uint32_t web_port;        /* 1024..65535 (default 6160) */
    uint32_t preset;          /* 0..15 (default 0 = Stock) */
    uint32_t auto_fps;        /* 0 = off, 40 or 60 = dynamic LOD target */
    uint32_t drs;             /* 0 = off, 30/40/60 = Dynamic Resolution target */

    /* Anti-Downgrade switches (saved so they survive a restart, #67) */
    uint32_t lod_lock;        /* 0/1 */
    uint32_t sky_fix;         /* 0/1: Sky & Side Darkening Fix */
    uint32_t quality_lock;    /* 0/1 */

    /* Persistent post-FX toggles (0/1) & custom ReShade slider overrides */
    uint32_t no_vignette;     /* 0/1 */
    uint32_t no_grain;        /* 0/1 */
    uint32_t no_ca;           /* 0/1: chromatic aberration */
    uint32_t no_lens_dist;    /* 0/1: lens distortion */
    uint32_t sliders_custom;  /* 0 = use preset defaults, 1 = restore sl_* values below */
    float    sl_saturation;
    float    sl_contrast;
    float    sl_exposure;
    float    sl_bloom;
    float    sl_neon_boost;
    float    sl_black_level;
    float    sl_hdr_white;
    float    sl_color_temp;
    float    sl_shadow_dist;
    float    sl_lod_mult;
};

/* Declarative Feature Compatibility Layer bitmask flags */
#define VT_COMPAT_FG_BASE_HIGHRES  (1u << 0) /* fg=1 + base_highres=1 on Base PS5 */
#define VT_COMPAT_DEPTH_FX_NO_SHARP (1u << 1) /* fg_depth_fx=1 (FG RCAS) with fg_sharpness=0 */
#define VT_COMPAT_DRS_EXCEEDS_FPS  (1u << 2) /* drs > fps (auto-clamped to <= fps) */
#define VT_COMPAT_DRS_NO_RES       (1u << 3) /* drs > 0 with res_pct == 0 */
#define VT_COMPAT_LFC_WITH_FG      (1u << 4) /* lfc=1 with fg=1 (LFC steps aside) */
#define VT_COMPAT_LOD_LOCK_WARN    (1u << 5) /* lod_lock=1 advisory (driving rubberbanding) */
#define VT_COMPAT_PRO_100_OOM      (1u << 6) /* pro_highres=1 + res_pct>90 (low main pool headroom) */

uint32_t vt_check_compat(const struct vt_config *cfg, int is_pro,
                         char *warn_buf, size_t warn_cap);

void vt_config_defaults(struct vt_config *cfg);
void vt_config_clamp(struct vt_config *cfg);
int  vt_config_load(struct vt_config *cfg, const char *path);
int  vt_config_save(const struct vt_config *cfg, const char *path);
int  vt_config_set_kv(struct vt_config *cfg, const char *key, const char *val);
int  vt_config_to_json(const struct vt_config *cfg, char *buf, size_t cap);

#endif /* VT_CONFIG_H */
