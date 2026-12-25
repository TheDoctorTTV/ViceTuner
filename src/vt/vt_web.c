/* vt_web.c -- Lightweight single-thread select() HTTP server for PS5 & host. */
#include "vt_web.h"
#include "vt_icon_data.h"
#include "vt_ui_blob.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int vt_web_get_local_ip(char *buf, size_t cap) {
    if (!buf || cap < 16) return -1;
    snprintf(buf, cap, "<PS5-IP>");

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(53);
    dst.sin_addr.s_addr = htonl(0x01010101u); /* 1.1.1.1 (no packet sent) */

    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
        struct sockaddr_in local;
        socklen_t len = sizeof(local);
        if (getsockname(fd, (struct sockaddr *)&local, &len) == 0) {
            const char *ip = inet_ntoa(local.sin_addr);
            if (ip && strcmp(ip, "0.0.0.0") != 0 && strcmp(ip, "127.0.0.1") != 0) {
                snprintf(buf, cap, "%s", ip);
                close(fd);
                return 0;
            }
        }
    }
    close(fd);
    return -1;
}

int vt_web_start(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port        = htons(port);

    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void vt_web_stop(int srv_fd) {
    if (srv_fd >= 0) close(srv_fd);
}

static void send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, flags);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_response(int fd, const char *status, const char *ctype,
                          const char *body, size_t body_len) {
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status, ctype, body_len);
    if (hlen > 0) send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(fd, body, body_len);
}

static void send_ui_html(int fd) {
    send_response(fd, "200 OK", "text/html; charset=utf-8",
                  (const char *)VT_UI_HTML, sizeof(VT_UI_HTML));
}

static void parse_form_kv(char *body, void (*cb)(const char *k, const char *v, void *ctx),
                          void *ctx) {
    char *p = body;
    while (p && *p) {
        char *amp = strchr(p, '&');
        if (amp) *amp = '\0';
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            cb(p, eq + 1, ctx);
        }
        p = amp ? (amp + 1) : NULL;
    }
}

static void slider_kv_cb(const char *k, const char *v, void *ctx) {
    struct vt_sliders *sl = (struct vt_sliders *)ctx;
    float fv = (float)atof(v);
    uint32_t uv = (uint32_t)strtoul(v, NULL, 10);

    if      (strcmp(k, "saturation") == 0)    sl->saturation = fv;
    else if (strcmp(k, "contrast") == 0)      sl->contrast = fv;
    else if (strcmp(k, "exposure") == 0)      sl->exposure = fv;
    else if (strcmp(k, "bloom") == 0)         sl->bloom = fv;
    else if (strcmp(k, "neon_boost") == 0)    sl->neon_boost = fv;
    else if (strcmp(k, "black_level") == 0)   sl->black_level = fv;
    else if (strcmp(k, "hdr_white") == 0)     sl->hdr_white = fv;
    else if (strcmp(k, "color_temp") == 0)    sl->color_temp = fv;
    else if (strcmp(k, "shadow_dist") == 0)   sl->shadow_dist = fv;
    else if (strcmp(k, "lod_mult") == 0)      sl->lod_mult = fv;
    else if (strcmp(k, "far_clip_mult") == 0) sl->far_clip_mult = fv;
    else if (strcmp(k, "no_vignette") == 0)   sl->no_vignette = uv;
    else if (strcmp(k, "no_grain") == 0)      sl->no_grain = uv;
    else if (strcmp(k, "no_ca") == 0)         sl->no_ca = uv;
    else if (strcmp(k, "no_lens_dist") == 0)  sl->no_lens_dist = uv;
}

static void camera_kv_cb(const char *k, const char *v, void *ctx) {
    struct vt_camera_cfg *cam = (struct vt_camera_cfg *)ctx;
    if      (strcmp(k, "fov_scale") == 0)   cam->fov_scale = (float)atof(v);
    else if (strcmp(k, "aspect_mode") == 0) cam->aspect_mode = (uint32_t)strtoul(v, NULL, 10);
}

static void config_kv_cb(const char *k, const char *v, void *ctx) {
    struct vt_config *cfg = (struct vt_config *)ctx;
    vt_config_set_kv(cfg, k, v);
}

static void handle_client(int cfd, struct vt_state *st) {
    char req[4096];
    struct timeval tv;
    tv.tv_sec  = 1;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) return;
    size_t total = (size_t)n;
    req[total] = '\0';

    /* Read any remaining POST body bytes when headers & body arrive in separate TCP packets */
    char *hdr_end = strstr(req, "\r\n\r\n");
    if (hdr_end) {
        size_t hdr_len = (size_t)(hdr_end + 4 - req);
        size_t clen = 0;
        const char *cl = strstr(req, "Content-Length:");
        if (!cl) cl = strstr(req, "content-length:");
        if (cl && cl < hdr_end)
            clen = (size_t)strtoul(cl + 15, NULL, 10);
        while (clen > 0 && (total - hdr_len) < clen && total < sizeof(req) - 1) {
            ssize_t r = recv(cfd, req + total, sizeof(req) - 1 - total, 0);
            if (r <= 0) break;
            total += (size_t)r;
            req[total] = '\0';
        }
    }

    /* Extract method and path */
    char method[16] = {0}, path[128] = {0};
    if (sscanf(req, "%15s %127s", method, path) != 2) {
        send_response(cfd, "400 Bad Request", "text/plain", "Bad Request", 11);
        return;
    }

    char *body = hdr_end ? (hdr_end + 4) : (req + total);

    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        send_ui_html(cfd);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/icon.png") == 0) {
        send_response(cfd, "200 OK", "image/png",
                      (const char *)VT_ICON_PNG, sizeof(VT_ICON_PNG));
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/log") == 0) {
        FILE *f = fopen(VT_LOG_PATH, "rb");
        if (!f) {
            send_response(cfd, "200 OK", "text/plain; charset=utf-8", "(no log yet)\n", 13);
            return;
        }
        char raw[12288], clean[12288];
        size_t n = 0, out_i = 0, i;
        if (fseek(f, 0, SEEK_END) == 0) {
            long sz = ftell(f);
            if (sz > (long)(sizeof(raw) - 1u))
                fseek(f, sz - (long)(sizeof(raw) - 1u), SEEK_SET);
            else
                fseek(f, 0, SEEK_SET);
        }
        n = fread(raw, 1, sizeof(raw) - 1u, f);
        fclose(f);
        raw[n] = '\0';
        /* Redact http://<LAN-IP>: -> http://<PS5-IP>: before returning to browser */
        for (i = 0; i < n && out_i + 16u < sizeof(clean); ) {
            if (i + 7u < n && memcmp(raw + i, "http://", 7) == 0) {
                size_t j = i + 7u;
                int dots = 0;
                while (j < n && ((raw[j] >= '0' && raw[j] <= '9') || raw[j] == '.')) {
                    if (raw[j] == '.') dots++;
                    j++;
                }
                if (dots == 3 && j < n && raw[j] == ':') {
                    memcpy(clean + out_i, "http://<PS5-IP>", 15);
                    out_i += 15u;
                    i = j;
                    continue;
                }
            }
            clean[out_i++] = raw[i++];
        }
        send_response(cfd, "200 OK", "text/plain; charset=utf-8", clean, out_i);
        return;
    }

    if (strcmp(method, "GET") == 0 && strncmp(path, "/api/diagnostics", 16) == 0) {
        extern int vt_bridge_diagnostics_json(char *buf, size_t cap, int dry_run);
        char out[1024];
        int dry = (strstr(path, "dry_run=1") != NULL) ? 1 : 0;
        int len = vt_bridge_diagnostics_json(out, sizeof(out), dry);
        if (len < 0) len = 0;
        if ((size_t)len >= sizeof(out)) len = (int)sizeof(out) - 1;
        send_response(cfd, "200 OK", "application/json", out, (size_t)len);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/status") == 0) {
        char sl_json[512], cfg_json[768], cam_json[128], cwarn[256], out[3072];
        vt_sliders_to_json(&st->sliders, sl_json, sizeof(sl_json));
        vt_config_to_json(&st->cfg, cfg_json, sizeof(cfg_json));
        vt_camera_to_json(&st->cam, cam_json, sizeof(cam_json));
        vt_check_compat(&st->cfg, st->is_pro, cwarn, sizeof(cwarn));
        int len = snprintf(out, sizeof(out),
            "{\"version\":\"%s\",\"game_attached\":%d,\"pid\":%d,"
            "\"live_fps\":%.1f,\"frame_count\":%llu,\"auto_lod\":%.2f,\"drs_pct\":%u,"
            "\"preset\":%u,\"preset_name\":\"%s\",\"active_overrides\":%u,"
            "\"lod_lock\":%u,\"sky_fix\":%u,\"quality_lock\":%u,"
            "\"fg_flips\":%u,\"fg_skips\":%u,\"fg_avg_dt_us\":%u,"
            "\"fg_rate\":%u,\"fg_reg_state\":%u,"
            "\"lfc_rate\":%d,\"lfc_changes\":%u,"
            "\"cpu_temp_c\":%d,\"soc_temp_c\":%d,\"is_pro\":%d,"
            "\"fw_str\":\"%x.%02x\",\"hz120\":%d,\"vrr_on\":%d,\"vrr_min_hz\":%u,\"vrr_max_hz\":%u,\"fg_conflict\":%d,\"xom_mode\":%d,\"xom_lock\":%u,\"data_fg\":%d,"
            "\"title_id\":\"%s\",\"compat_warn\":\"%s\","
            "\"camera\":%s,\"sliders\":%s,\"config\":%s}",
            VT_VERSION, st->game_attached ? 1 : 0, st->game_pid,
            (double)st->live_fps, (unsigned long long)st->shm.frame_count,
            (double)st->auto_lod, st->drs_pct, st->cfg.preset, vt_preset_name(st->cfg.preset),
            st->shm.count, st->lod_lock, st->sky_fix, st->quality_lock,
            st->fg_flips, st->fg_skips, st->fg_avg_dt_us,
            st->fg_rate, st->fg_reg_state,
            st->lfc_rate, st->lfc_changes,
            st->cpu_temp_c, st->soc_temp_c, st->is_pro,
            st->fw_ver >> 24, (st->fw_ver >> 16) & 0xffu,
            st->hz120_active, st->vrr_on, (unsigned)st->vrr_min_hz, (unsigned)st->vrr_max_hz, st->fg_cave_conflict,
            st->xom_mode ? 1 : 0, (unsigned)st->xom_applied_lock, st->data_fg,
            st->title_id[0] ? st->title_id : "", cwarn,
            cam_json, sl_json, cfg_json);
        if (len > 0) {
            if (len >= (int)sizeof(out)) len = (int)sizeof(out) - 1;
            send_response(cfd, "200 OK", "application/json", out, (size_t)len);
        }
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/camera") == 0) {
        parse_form_kv(body, camera_kv_cb, &st->cam);
        vt_camera_clamp(&st->cam);
        vt_camera_build_shm(&st->cam_shm, &st->cam);
        if (st->on_camera_update) st->on_camera_update(st);
        send_response(cfd, "200 OK", "application/json", "{\"ok\":true}", 11);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/antidowngrade") == 0) {
        char *p;
        if ((p = strstr(body, "lod_lock=")) != NULL)
            st->lod_lock = (strtoul(p + 9, NULL, 10) != 0) ? 1u : 0u;
        if ((p = strstr(body, "sky_fix=")) != NULL)
            st->sky_fix = (strtoul(p + 8, NULL, 10) != 0) ? 1u : 0u;
        if ((p = strstr(body, "quality_lock=")) != NULL)
            st->quality_lock = (strtoul(p + 13, NULL, 10) != 0) ? 1u : 0u;
        if (st->on_lod_lock_update) st->on_lod_lock_update(st);
        send_response(cfd, "200 OK", "application/json", "{\"ok\":true}", 11);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/preset") == 0) {
        char *p = strstr(body, "preset=");
        if (p) {
            uint32_t pid = (uint32_t)strtoul(p + 7, NULL, 10);
            if (pid < VT_PRESET_COUNT) {
                st->cfg.preset = pid;
                vt_sliders_from_preset(&st->sliders, pid);
                st->cfg.sliders_custom = 0u;
                st->cfg.no_vignette    = st->sliders.no_vignette ? 1u : 0u;
                st->cfg.no_grain       = st->sliders.no_grain ? 1u : 0u;
                st->cfg.no_ca          = st->sliders.no_ca ? 1u : 0u;
                st->cfg.no_lens_dist   = st->sliders.no_lens_dist ? 1u : 0u;
                vt_build_shm(&st->shm, st->cfg.preset, &st->sliders, st->auto_lod);
                if (st->on_live_update) st->on_live_update(st);
            }
        }
        send_response(cfd, "200 OK", "application/json", "{\"ok\":true}", 11);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sliders") == 0) {
        parse_form_kv(body, slider_kv_cb, &st->sliders);
        vt_sliders_clamp(&st->sliders);
        st->cfg.sliders_custom = 1u;
        st->cfg.sl_saturation  = st->sliders.saturation;
        st->cfg.sl_contrast    = st->sliders.contrast;
        st->cfg.sl_exposure    = st->sliders.exposure;
        st->cfg.sl_bloom       = st->sliders.bloom;
        st->cfg.sl_neon_boost  = st->sliders.neon_boost;
        st->cfg.sl_black_level = st->sliders.black_level;
        st->cfg.sl_hdr_white   = st->sliders.hdr_white;
        st->cfg.sl_color_temp  = st->sliders.color_temp;
        st->cfg.sl_shadow_dist = st->sliders.shadow_dist;
        st->cfg.sl_lod_mult    = st->sliders.lod_mult;
        st->cfg.no_vignette    = st->sliders.no_vignette ? 1u : 0u;
        st->cfg.no_grain       = st->sliders.no_grain ? 1u : 0u;
        st->cfg.no_ca          = st->sliders.no_ca ? 1u : 0u;
        st->cfg.no_lens_dist   = st->sliders.no_lens_dist ? 1u : 0u;
        vt_build_shm(&st->shm, st->cfg.preset, &st->sliders, st->auto_lod);
        if (st->on_live_update) st->on_live_update(st);
        send_response(cfd, "200 OK", "application/json", "{\"ok\":true}", 11);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/config") == 0) {
        parse_form_kv(body, config_kv_cb, &st->cfg);
        if (st->on_config_save) st->on_config_save(st);
        send_response(cfd, "200 OK", "application/json", "{\"ok\":true}", 11);
        return;
    }

    send_response(cfd, "404 Not Found", "text/plain", "Not Found", 9);
}

int vt_web_poll(int srv_fd, struct vt_state *st, int timeout_ms) {
    if (srv_fd < 0) return -1;

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(srv_fd, &rfds);

    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    int rc = select(srv_fd + 1, &rfds, NULL, NULL, &tv);
    if (rc < 0)
        return (errno == EINTR) ? 0 : -1;

    if (rc > 0 && FD_ISSET(srv_fd, &rfds)) {
        int cfd = accept(srv_fd, NULL, NULL);
        if (cfd >= 0) {
            struct timeval ctv = { 1, 0 };
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &ctv, sizeof(ctv));
            setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &ctv, sizeof(ctv));
            handle_client(cfd, st);
            close(cfd);
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
            return -1;
        }
    }
    return 0;
}
