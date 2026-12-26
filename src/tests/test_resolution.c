/* Host self-check for compute_resolution(): cc -DHOST_TEST test_resolution.c && ./a.out */
#define main unlock_main
#include "gtavi-unlockfps.c"
#undef main
#include "vt_config.h"
#include "vt_timecycle.h"
#include "vt_camera.h"
#include "vt_antidowngrade.h"
#include <assert.h>
#include <math.h>

static void run(uint32_t pct, uint32_t highres, uint32_t out) {
    g_cfg.res_pct = pct; g_cfg.pro_highres = highres; g_cfg.output_res = out;
    compute_resolution();
    printf("res_pct=%u highres=%u out=%u -> %ux%u scale %.6f heap %u pages\n",
           pct, highres, out, g_res_w, g_res_h, (double)g_scale, g_heap_pages);
}

int main(void) {
    uint32_t pct;
    run(67, 1, 0);  /* mod-4 aligned: exact 2560x1440 */
    assert(g_res_w == 2560 && g_res_h == 1440 && g_heap_pages > HEAP_PAGES_STOCK && g_heap_pages <= 0x3900);
    run(70, 1, 0);  /* measured clean with 0x4000 pages: 2688x1512, no array move */
    assert(g_res_w == 2688 && g_res_h == 1512 && g_heap_pages <= HEAP_PAGES_ARRAY);
    run(80, 1, 0);  /* measured clean: 3072x1728 with 0x5c00 pages (array moved) */
    assert(g_res_w == 3072 && g_res_h == 1728 && g_heap_pages > HEAP_PAGES_ARRAY && g_heap_pages <= 0x5c00);
    run(90, 1, 0);  /* measured clean: 3456x1944 with 0x7880 pages */
    assert(g_res_w == 3456 && g_res_h == 1944 && g_heap_pages <= 0x7900);
    run(100, 1, 0); /* measured clean: native 3840x2160 with 0x9a40 pages */
    assert(g_res_w == 3840 && g_res_h == 2160 && g_heap_pages <= 0x9a40 && g_heap_pages <= HEAP_PAGES_MAX);
    run(60, 1, 0);  /* below stock: no heap change */
    assert(g_res_w == 2304 && g_res_h == 1296 && g_heap_pages == 0);
    run(67, 0, 0);  /* without pro_highres: mod-4 size, no heap */
    assert(g_res_w == 2560 && g_res_h == 1440 && g_heap_pages == 0);
    run(50, 0, 1440);
    assert(g_res_w == 1280 && g_res_h == 720);
    run(67, 0, 1440); /* Issue #25: 1728x972 (even half-res 864x486, no RGB edge speckles) */
    assert(g_res_w == 1728 && g_res_h == 972);
    run(67, 0, 1080);
    assert(g_res_w == 1280 && g_res_h == 720);
    run(0, 1, 0);
    assert(g_scale == 0.0f && g_heap_pages == 0);

    /* Exhaustive check: every res_pct 25..100 on 4K/1440p/1080p must be divisible by 4. */
    for (pct = MIN_RES_PCT; pct <= MAX_RES_PCT; pct++) {
        uint32_t outs[3] = { 0, 1440, 1080 };
        int i;
        for (i = 0; i < 3; i++) {
            g_cfg.res_pct = pct; g_cfg.pro_highres = 0; g_cfg.output_res = outs[i];
            compute_resolution();
            assert((g_res_w & 3u) == 0 && (g_res_h & 3u) == 0);
        }
    }
    {
        int32_t d = 0;
        uint32_t hz = 999u;
        uint8_t built[sizeof(FORCE120_CAVE)];
        assert(sizeof(FORCE120_CAVE) == 111u);
        assert(NEW_ARRAY_END_RVA <= FORCE120_STATUS_RVA);
        build_force120_cave(built, FORCE120_CAVE_RVA);
        assert(built[7] == 0x4c && built[8] == 0x8d && built[9] == 0x25);
        memcpy(&d, &built[10], 4);
        assert((uint32_t)(FORCE120_CAVE_RVA + 14u + (uint32_t)d) == FORCE120_SYM_RVA);
        memcpy(&d, &built[0x48], 4);
        assert((uint32_t)(FORCE120_CAVE_RVA + 0x50u + (uint32_t)d) == FORCE120_STATUS_RVA);
        memcpy(&d, &built[0x54], 4);
        assert((uint32_t)(FORCE120_CAVE_RVA + 0x59u + (uint32_t)d) == FORCE120_STATUS_RVA);
        memcpy(&d, &built[0x5d], 4);
        assert((uint32_t)(FORCE120_CAVE_RVA + 0x65u + (uint32_t)d) == FORCE120_STATUS_RVA);
        assert(0x18 + (int8_t)FORCE120_CAVE[0x17] == 0x65);
        assert(0x2f + (int8_t)FORCE120_CAVE[0x2e] == 0x52);
        assert(0x46 + (int8_t)FORCE120_CAVE[0x45] == 0x52);
        assert(0x52 + (int8_t)FORCE120_CAVE[0x51] == 0x65);
        assert(0x5b + (int8_t)FORCE120_CAVE[0x5a] == 0x65);
        assert(FORCE120_CAVE[110] == 0xc3);
        {
            uint8_t alt[sizeof(FORCE120_CAVE)];
            build_force120_cave(alt, 0x8f68000u);
            memcpy(&d, &alt[10], 4);
            assert((uint32_t)(0x8f68000u + 14u + (uint32_t)d) == FORCE120_SYM_RVA);
            memcpy(&d, &alt[0x48], 4);
            assert((uint32_t)(0x8f68000u + 0x50u + (uint32_t)d) == FORCE120_STATUS_RVA);
            memcpy(&d, &alt[0x54], 4);
            assert((uint32_t)(0x8f68000u + 0x59u + (uint32_t)d) == FORCE120_STATUS_RVA);
            memcpy(&d, &alt[0x5d], 4);
            assert((uint32_t)(0x8f68000u + 0x65u + (uint32_t)d) == FORCE120_STATUS_RVA);
        }
        assert(parse_refresh_hz("auto", &hz) == 0 && hz == REFRESH_HZ_AUTO);
        assert(parse_refresh_hz(" AUTO # comment\n", &hz) == 0 && hz == REFRESH_HZ_AUTO);
        assert(parse_refresh_hz("60", &hz) == 0 && hz == REFRESH_HZ_60);
        assert(parse_refresh_hz("120", &hz) == 0 && hz == REFRESH_HZ_120);
        assert(parse_refresh_hz("90", &hz) == -1);
        assert(sizeof(struct fg_rt_syms) == 8848u);
        assert(sizeof(struct fg_rt_ctx) == 256u);
        assert(NEW_ARRAY_END_RVA <= FG_RT_CTX_RVA);
        assert(FG_RT_CTX_RVA + sizeof(struct fg_rt_ctx) <= 0xdc87000u);
        /* Verify 120 Hz + 30 FPS SetFlipRate(3) clamp sites (hz1_max..hz3_max) */
        {
            struct patch_bundle pb;
            unsigned k;
            const uint32_t fps_vals[4] = { 30u, 40u, 60u, 120u };
            const uint32_t want_rate[4] = { 1u, 2u, 1u, 0u };
            build_patches(&pb);
            assert(memcmp(HZ1_A_CTX + 14, HZ1_C_CTX, 50) == 0);
            assert(memcmp(HZ2_A_CTX + 14, HZ2_C_CTX, 50) == 0);
            assert(memcmp(HZ3_A_CTX + 15, HZ3_C_CTX, 49) == 0);
            assert(HZ1_C_CTX[31] == 0xba && HZ1_C_CTX[32] == 0x04 && HZ1_C_CTX[38] == 0x04);
            assert(HZ2_C_CTX[31] == 0xba && HZ2_C_CTX[32] == 0x04 && HZ2_C_CTX[38] == 0x04);
            assert(HZ3_C_CTX[31] == 0xba && HZ3_C_CTX[32] == 0x04 && HZ3_C_CTX[38] == 0x04);
            for (k = 6u; k < 9u; k++)
                assert(pb.hz[k].len == 1u && pb.hz[k].patch[0] == 0x02u);
            for (k = 0u; k < 4u; k++) {
                uint32_t q = 120u / fps_vals[k];
                uint32_t edx = (q < 4u) ? q : pb.hz[6].patch[0];
                uint32_t ebx = (fps_vals[k] < 121u) ? edx : 1u;
                uint32_t rate = ebx - 1u;
                assert(rate <= 2u && rate == want_rate[k]);
            }
        }
    }

    /* ViceTuner unit tests: vt_config, vt_timecycle, vt_camera */
    {
        struct vt_config cfg, cfg2;
        char json[1024];
        const char *tmp_cfg = "/tmp/vt_test_config.txt";
        vt_config_defaults(&cfg);
        assert(cfg.skip_intro == 0);
        assert(vt_config_set_kv(&cfg, "skip_intro", "2") == 0 && cfg.skip_intro == 1);
        assert(cfg.fps == 60u && cfg.fg == 0u && cfg.web_port == 6160u);
        assert(vt_config_set_kv(&cfg, "fps", "30") == 0 && cfg.fps == 30u);
        assert(vt_config_set_kv(&cfg, "fps", "999") == 0 && cfg.fps == 120u);
        assert(vt_config_set_kv(&cfg, "refresh_hz", "auto") == 0 && cfg.refresh_hz == 0u);
        assert(vt_config_set_kv(&cfg, "refresh_hz", "120") == 0 && cfg.refresh_hz == 120u);
        assert(vt_config_set_kv(&cfg, "drs", "75") == 0 && cfg.drs == 0u);
        assert(vt_config_set_kv(&cfg, "drs", "40") == 0 && cfg.drs == 40u);
        assert(vt_config_set_kv(&cfg, "preset", "15") == 0 && cfg.preset == 15u);
        assert(vt_config_set_kv(&cfg, "preset", "99") == 0 && cfg.preset == 0u);
        assert(vt_config_set_kv(&cfg, "fg", "2") == 0 && cfg.fg == 0u && cfg.lfc == 1u); /* v2.0.0's VRR LFC */
        assert(vt_config_set_kv(&cfg, "fg", "1") == 0 && cfg.fg == 1u);
        assert(vt_config_set_kv(&cfg, "lfc", "7") == 0 && cfg.lfc == 1u);
        assert(vt_config_set_kv(&cfg, "daemon", "1") == 0);
        assert(cfg.fg_mode == 1 && !cfg.fg_enhanced_hud);
        assert(vt_config_set_kv(&cfg, "fg_mode", "4") == 0 && cfg.fg_mode == 1);
        assert(vt_config_set_kv(&cfg, "fg_mode", "3") == 0);
        assert(vt_config_set_kv(&cfg, "fg_enhanced_hud", "1") == 0);
        assert(vt_config_set_kv(&cfg, "unknown_key", "1") == -1);
        assert(vt_config_save(&cfg, tmp_cfg) == 0);
        vt_config_defaults(&cfg2);
        assert(vt_config_load(&cfg2, tmp_cfg) == 0);
        assert(cfg2.skip_intro == 1);
        assert(cfg2.fg_mode == 3 && cfg2.fg_enhanced_hud == 1);
        assert(cfg2.fps == cfg.fps && cfg2.refresh_hz == cfg.refresh_hz &&
               cfg2.drs == cfg.drs && cfg2.fg == cfg.fg && cfg2.lfc == cfg.lfc);
        remove(tmp_cfg);
        int jlen = vt_config_to_json(&cfg, json, sizeof(json));
        assert(strstr(json, "\"skip_intro\":1") != NULL);
        assert(jlen < 768); /* vt_web status buffer */
        assert(jlen > 20 && jlen < (int)sizeof(json));
        assert(strstr(json, "\"fg_mode\":3,\"fg_enhanced_hud\":1") != NULL);
        assert(strstr(json, "\"drs\":40") != NULL);

        struct vt_sliders sl;
        struct vt_shm shm;
        uint32_t p;
        for (p = 0; p < VT_PRESET_COUNT; p++) {
            assert(vt_preset_name(p) != NULL && vt_preset_name(p)[0] != '\0');
            vt_sliders_from_preset(&sl, p);
            vt_build_shm(&shm, p, &sl, 1.0f);
            assert(shm.count <= VT_TC_MAX_ENTRIES);
        }
        sl.saturation = 99.0f;
        sl.exposure = -99.0f;
        vt_sliders_clamp(&sl);
        assert(sl.saturation <= 2.5f && sl.exposure >= -3.0f);

        struct vt_camera_cfg cam;
        struct vt_camera_shm cshm;
        vt_camera_defaults(&cam);
        assert(cam.fov_scale == 1.0f && cam.aspect_mode == 0u);
        cam.fov_scale = 5.0f;
        cam.aspect_mode = 99u;
        vt_camera_clamp(&cam);
        assert(cam.fov_scale <= 1.50f && cam.aspect_mode == 0u);
        cam.aspect_mode = 1u; /* 21:9 */
        vt_camera_build_shm(&cshm, &cam);
        assert(cshm.fov_scale <= 1.41f && cshm.aspect_scale > 1.30f && cshm.aspect_scale < 1.35f);

        /* Verify all 82 reversible Anti-Downgrade patch sites (01.002 + 01.003.001) */
        const struct vt_patch_site *groups[6] = {
            VT_SKY_FIX_SITES, VT_SKY_FIX_SITES_003,
            VT_LOD_LOCK_SITES, VT_LOD_LOCK_SITES_003,
            VT_QUALITY_LOCK_SITES, VT_QUALITY_LOCK_SITES_003
        };
        const size_t counts[6] = {
            VT_SKY_FIX_COUNT, VT_SKY_FIX_COUNT,
            VT_LOD_LOCK_COUNT, VT_LOD_LOCK_COUNT,
            VT_QUALITY_LOCK_COUNT, VT_QUALITY_LOCK_COUNT
        };
        int g;
        for (g = 0; g < 6; g++) {
            size_t idx;
            for (idx = 0; idx < counts[g]; idx++) {
                const struct vt_patch_site *s = &groups[g][idx];
                assert(s->rva > 0u && s->len >= 7u && s->len <= 10u);
                assert(memcmp(s->orig, s->patched, s->len) != 0);
            }
        }
        /* Verify live DRS multiple-of-32 width alignment guarantees even rh for all pct 45..100 */
        {
            const uint32_t outs[3][2] = { {3840u, 2160u}, {2560u, 1440u}, {1920u, 1080u} };
            int oi;
            for (oi = 0; oi < 3; oi++) {
                uint32_t ow = outs[oi][0], oh = outs[oi][1], pct;
                for (pct = 45u; pct <= 100u; pct++) {
                    uint32_t rw = ((ow * pct + 50u) / 100u + 16u) & ~31u;
                    if (rw < 640u) rw = 640u;
                    if (rw > ow) rw = ow;
                    float sc = ((float)rw + 0.45f) / (float)ow;
                    uint32_t rh = (uint32_t)((float)oh * sc);
                    assert((rw & 3u) == 0u);
                    assert((rh & 1u) == 0u);
                }
            }
        }
        /* Verify fast-path AOB signature matcher finds shifted sites (even when patch bytes differ) */
        {
            uint8_t buf[512];
            struct patch_site ps;
            memset(buf, 0x90, sizeof(buf));
            memset(&ps, 0, sizeof(ps));
            ps.name = "fps_test";
            ps.rva  = 0x4373e51u;
            ps.len  = 7u;
            ps.ctx  = SITE1_CTX;
            memcpy(buf + 137u, SITE1_CTX, 64u);
            /* Mutate patch bytes inside [CTX_OFF .. CTX_OFF+len) to simulate already-patched code */
            memset(buf + 137u + CTX_OFF, 0xCC, ps.len);
            assert(aob_find_in_buf(buf, sizeof(buf), &ps) == (int)(137u + CTX_OFF));
            /* Corrupt one byte outside the patch window -> must not match */
            buf[137u + 5u] ^= 0xffu;
            assert(aob_find_in_buf(buf, sizeof(buf), &ps) == -1);
        }
        /* Verify heap_pages_for() clamps negative MB cleanly (no uint32_t UB wrap) */
        {
            assert(heap_pages_for(960u, 540u) == 0u);
            assert(heap_pages_for(640u, 360u) == 0u);
            run(25u, 1u, 0u);
            assert(g_heap_pages == 0u);
        }
        /* Verify strict vt_config parsing, legacy priority & atomic save/load */
        {
            struct vt_config c;
            vt_config_defaults(&c);
            assert(vt_config_set_kv(&c, "fps", "abc") == -1);
            assert(vt_config_set_kv(&c, "fps", "60abc") == -1);
            assert(vt_config_set_kv(&c, "fps", "-10") == -1);
            assert(vt_config_set_kv(&c, "sl_color_temp", "nan") == -1);
            assert(vt_config_set_kv(&c, "sl_color_temp", "inf") == -1);
            assert(c.fps == 60u); /* untouched after invalid inputs */
            assert(vt_config_set_kv(&c, "fps", "40") == 0 && c.fps == 40u);
            assert(vt_config_set_kv(&c, "atw", "0") == 0 && c.atw == 0u);
            assert(vt_config_set_kv(&c, "no_lens_dist", "1") == 0 && c.no_lens_dist == 1u);
            assert(vt_config_set_kv(&c, "sl_color_temp", "-0.35") == 0 && c.sliders_custom == 1u);

            const char *p = "/tmp/vt_test_cfg.txt";
            assert(vt_config_save(&c, p) == 0);
            struct vt_config c2;
            assert(vt_config_load(&c2, p) == 0);
            assert(c2.fps == 40u && c2.atw == 0u && c2.no_lens_dist == 1u);
            assert(c2.sliders_custom == 1u && fabsf(c2.sl_color_temp - (-0.35f)) < 0.01f);
            unlink(p);

            /* Legacy fg=2 migrates to lfc=1, unless explicit lfc=0 is also present */
            FILE *lf = fopen(p, "w");
            assert(lf != NULL);
            fprintf(lf, "fg=2\n");
            fclose(lf);
            assert(vt_config_load(&c2, p) == 0 && c2.fg == 0u && c2.lfc == 1u);

            lf = fopen(p, "w");
            assert(lf != NULL);
            fprintf(lf, "fg=2\nlfc=0\n");
            fclose(lf);
            assert(vt_config_load(&c2, p) == 0 && c2.fg == 0u && c2.lfc == 0u);
            unlink(p);
        }
        /* Issue #130: skipped[] prunes exited PIDs and evicts oldest instead of log flooding */
        {
            uint32_t skipped[MAX_SKIPPED];
            unsigned skipped_n = 0;
            struct eboot_proc procs[2];
            uint32_t pid;
            for (pid = 100u; pid < 180u; pid++)
                add_skipped_pid(skipped, &skipped_n, pid);
            assert(skipped_n == MAX_SKIPPED);
            assert(!is_skipped_pid(skipped, skipped_n, 100u)); /* oldest evicted */
            assert(is_skipped_pid(skipped, skipped_n, 179u));  /* newest tracked */
            procs[0].pid = 150u;
            procs[1].pid = 179u;
            prune_skipped_pids(skipped, &skipped_n, procs, 2u);
            assert(skipped_n == 2u);
            assert(is_skipped_pid(skipped, skipped_n, 150u));
            assert(is_skipped_pid(skipped, skipped_n, 179u));
            assert(!is_skipped_pid(skipped, skipped_n, 178u));
        }
        /* Issue #131: fg=1 + refresh_hz=60 clamps FPS only in Full mode, never in XOM Data-Only */
        {
            struct vt_config c;
            vt_config_defaults(&c);
            c.fps = 60u;
            c.fg = 1u;
            c.refresh_hz = REFRESH_HZ_60;
            g_xom_mode = 0;
            sync_from_vt_config(&c);
            assert(g_cfg.fps == 30u);
            g_xom_mode = 1;
            sync_from_vt_config(&c);
            assert(g_cfg.fps == 60u);
            g_xom_mode = 0;
        }
    }
    puts("all resolution, 120Hz & ViceTuner checks passed");
    return 0;
}
