/*
 * meetup-display.c - Fullscreen /dev/fb0 status & RAUC OTA display daemon for RK3566 7" MIPI screen.
 *
 * SPDX-License-Identifier: MIT
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "meetup-fonts.h"

#define SCREEN_W 1024
#define SCREEN_H 600

#define DEFAULT_UI_JSON "/etc/meetup-ui.json"
#define DEFAULT_STATE_JSON "/run/meetup-ota-state.json"
#define DEFAULT_CMDLINE "/proc/cmdline"
#define DEFAULT_FB_DEV "/dev/fb0"
#define DEFAULT_THERMAL_PATH "/sys/class/thermal/thermal_zone0/temp"
#define DEFAULT_UPTIME_PATH "/proc/uptime"

#ifndef FB_ACTIVATE_FORCE
#define FB_ACTIVATE_FORCE 128
#endif
#ifndef FB_BLANK_UNBLANK
#define FB_BLANK_UNBLANK 0
#endif

/* Palette (spec §3) */
#define COL_STANDBY_BG    0x1C1B18u
#define COL_STANDBY_CARD  0x262420u
#define COL_STANDBY_BDR   0x3D3A33u
#define COL_TERRACOTTA    0xDD7B53u

#define COL_UPGRADE_BG    0x10232Au
#define COL_UPGRADE_CARD  0x152E37u
#define COL_UPGRADE_ACTIVE 0x1A3D49u
#define COL_UPGRADE_BDR   0x234A58u
#define COL_CYAN          0x45B6CCu
#define COL_CYAN_BRIGHT   0x7CE3F7u

#define COL_FAILED_BG     0x341114u
#define COL_FAILED_CARD   0x240B0Eu
#define COL_FAILED_RED    0xE74C3Cu
#define COL_FAILED_SOFT   0xF5B7B1u

#define COL_VERIFIED_BG   0x146C43u
#define COL_VERIFIED_CARD 0x0F5333u
#define COL_VERIFIED_BDR  0x2CA36Au

#define COL_GREEN         0x2ECC71u
#define COL_RED           0xE74C3Cu
#define COL_WHITE         0xFFFFFFu
#define COL_TEXT_MUTED    0xB8B3A8u
#define COL_TEXT_CYAN     0xA5C6D1u
#define COL_PILL_DARK     0x121311u
#define COL_PILL_BDR      0x343632u

typedef struct {
    char version[32];
    char theme[32];
    char subtitle[128];
    int tz_offset_hours;
} MeetupUiConfig;

typedef struct {
    char state[32];      /* idle | upgrading | failed */
    int percent;         /* 0..100 */
    int step;            /* 1..4 */
    char target_slot[8]; /* A | B */
    char message[160];
    char err1[160];
    char err2[160];
    long long ts;
} MeetupOtaState;

typedef struct {
    char slot[8];
    bool tunnel_online;
    double temp_c;
    long uptime_s;
    char time_str[16];
} MeetupSysInfo;

static volatile sig_atomic_t g_stop = 0;

#ifndef MEETUP_NO_MAIN
static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static long long now_epoch_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec;
}

static uint64_t now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static void sleep_ms(unsigned int ms) {
    struct timespec req;
    req.tv_sec = ms / 1000u;
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR && !g_stop) {
    }
}
#endif /* MEETUP_NO_MAIN */

static bool read_file_text(const char *path, char *buf, size_t cap) {
    if (!path || !buf || cap == 0) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    size_t total = 0;
    while (total + 1 < cap) {
        ssize_t n = read(fd, buf + total, cap - 1 - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    return true;
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *parse_json_string(const char *p, char *out, size_t cap) {
    if (*p != '"') return NULL;
    p++;
    size_t len = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char esc = *p++;
            switch (esc) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'n': c = ' '; break;
            case 'r': c = ' '; break;
            case 't': c = ' '; break;
            default: c = esc; break;
            }
        }
        if (out && len + 1 < cap) {
            out[len++] = c;
        }
    }
    if (out && cap > 0) out[len] = '\0';
    return (*p == '"') ? (p + 1) : NULL;
}

static const char *skip_json_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') return parse_json_string(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        char open_c = *p++;
        char close_c = (open_c == '{') ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = parse_json_string(p, NULL, 0);
                if (!p) return NULL;
                continue;
            }
            if (*p == open_c) depth++;
            else if (*p == close_c) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

/* Flat JSON object parser: avoids substring false matches inside values. */
static bool json_get_flat_string(const char *json, const char *target_key, char *out, size_t cap) {
    if (!json || !target_key || !out || cap == 0) return false;
    const char *p = skip_ws(json);
    if (*p != '{') return false;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == '}' || *p == '\0') break;
        if (*p == ',') { p++; continue; }
        char key[64];
        p = parse_json_string(p, key, sizeof(key));
        if (!p) break;
        p = skip_ws(p);
        if (*p != ':') break;
        p = skip_ws(p + 1);
        if (strcmp(key, target_key) == 0 && *p == '"') {
            parse_json_string(p, out, cap);
            return true;
        }
        p = skip_json_value(p);
        if (!p) break;
    }
    return false;
}

static bool json_get_flat_long(const char *json, const char *target_key, long long *out) {
    if (!json || !target_key || !out) return false;
    const char *p = skip_ws(json);
    if (*p != '{') return false;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == '}' || *p == '\0') break;
        if (*p == ',') { p++; continue; }
        char key[64];
        p = parse_json_string(p, key, sizeof(key));
        if (!p) break;
        p = skip_ws(p);
        if (*p != ':') break;
        p = skip_ws(p + 1);
        if (strcmp(key, target_key) == 0 && (*p == '-' || isdigit((unsigned char)*p))) {
            char *endp = NULL;
            long long val = strtoll(p, &endp, 10);
            if (endp != p) {
                *out = val;
                return true;
            }
        }
        p = skip_json_value(p);
        if (!p) break;
    }
    return false;
}

#ifndef MEETUP_NO_MAIN
static void load_ui_config(const char *path, MeetupUiConfig *cfg) {
    snprintf(cfg->version, sizeof(cfg->version), "v1.0");
    snprintf(cfg->theme, sizeof(cfg->theme), "standby");
    snprintf(cfg->subtitle, sizeof(cfg->subtitle), "RK3566 REMOTE READY");
    cfg->tz_offset_hours = 8;

    char buf[4096];
    if (!read_file_text(path, buf, sizeof(buf))) return;

    json_get_flat_string(buf, "version", cfg->version, sizeof(cfg->version));
    json_get_flat_string(buf, "theme", cfg->theme, sizeof(cfg->theme));
    json_get_flat_string(buf, "subtitle", cfg->subtitle, sizeof(cfg->subtitle));
    long long tz = 8;
    if (json_get_flat_long(buf, "tz_offset_hours", &tz) && tz >= -12 && tz <= 14) {
        cfg->tz_offset_hours = (int)tz;
    }
}
#endif /* MEETUP_NO_MAIN */

static void reset_ota_state(MeetupOtaState *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->state, sizeof(st->state), "idle");
    snprintf(st->target_slot, sizeof(st->target_slot), "B");
    st->step = 1;
}

static void load_ota_state(const char *path, MeetupOtaState *st, long long now_s) {
    reset_ota_state(st);
    char buf[4096];
    if (!read_file_text(path, buf, sizeof(buf))) return;

    json_get_flat_string(buf, "state", st->state, sizeof(st->state));
    long long pct = 0, step = 1, ts = 0;
    if (json_get_flat_long(buf, "percent", &pct)) {
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        st->percent = (int)pct;
    }
    if (json_get_flat_long(buf, "step", &step)) {
        if (step < 1) step = 1;
        if (step > 4) step = 4;
        st->step = (int)step;
    }
    json_get_flat_string(buf, "target_slot", st->target_slot, sizeof(st->target_slot));
    json_get_flat_string(buf, "message", st->message, sizeof(st->message));
    json_get_flat_string(buf, "err1", st->err1, sizeof(st->err1));
    json_get_flat_string(buf, "err2", st->err2, sizeof(st->err2));
    if (json_get_flat_long(buf, "ts", &ts)) st->ts = ts;

    /* Safety fallback so a crashed worker never freezes the screen */
    if (strcmp(st->state, "failed") == 0 && st->ts > 0 && (now_s - st->ts) > 15) {
        reset_ota_state(st);
    } else if (strcmp(st->state, "upgrading") == 0 && st->ts > 0 && (now_s - st->ts) > 1800) {
        reset_ota_state(st);
    }
}

static bool parse_slot_from_cmdline_text(const char *text, char *out, size_t cap) {
    if (!text || !out || cap < 2) return false;
    const char *p = text;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t len = (size_t)(p - tok);
        if (len == 11 && strncmp(tok, "rauc.slot=", 10) == 0) {
            char s = (char)toupper((unsigned char)tok[10]);
            if (s == 'A' || s == 'B') {
                out[0] = s;
                out[1] = '\0';
                return true;
            }
        }
    }
    return false;
}

#ifndef MEETUP_NO_MAIN
static void detect_active_slot(const char *cmdline_path, char *out, size_t cap) {
    char buf[4096];
    if (read_file_text(cmdline_path, buf, sizeof(buf)) &&
        parse_slot_from_cmdline_text(buf, out, cap)) {
        return;
    }
    /* Fallback only when cmdline omits rauc.slot (rauc status can fail mid-install) */
    FILE *fp = popen("rauc status --output-format=shell 2>/dev/null", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "RAUC_SYSTEM_BOOTED_BOOTNAME='", 29) == 0) {
                char s = (char)toupper((unsigned char)line[29]);
                if (s == 'A' || s == 'B') {
                    out[0] = s;
                    out[1] = '\0';
                    pclose(fp);
                    return;
                }
            }
        }
        pclose(fp);
    }
    snprintf(out, cap, "?");
}
#endif /* MEETUP_NO_MAIN */

static bool is_non_loopback_rem_addr(const char *addr_hex, bool is_v6) {
    const char *colon = strchr(addr_hex, ':');
    if (!colon) return false;
    size_t ip_len = (size_t)(colon - addr_hex);
    if (!is_v6 && ip_len == 8) {
        char ip_str[9];
        memcpy(ip_str, addr_hex, 8);
        ip_str[8] = '\0';
        uint32_t ip = (uint32_t)strtoul(ip_str, NULL, 16);
        return ip != 0u && (ip & 0xFFu) != 0x7Fu;
    }
    if (is_v6 && ip_len == 32) {
        /* Reject :: and ::1 (in /proc/net/tcp6 word-LE: 000...01000000) */
        bool all_zero_24 = true;
        for (int i = 0; i < 24; i++) {
            if (addr_hex[i] != '0') { all_zero_24 = false; break; }
        }
        if (all_zero_24) {
            if (strncmp(addr_hex + 24, "00000000", 8) == 0 ||
                strncmp(addr_hex + 24, "01000000", 8) == 0 ||
                strncmp(addr_hex + 24, "00000001", 8) == 0) {
                return false;
            }
            return true;
        }
        /* Reject IPv4-mapped ::ffff:127.x.x.x */
        if (strncasecmp(addr_hex, "0000000000000000FFFF0000", 24) == 0) {
            char ip_str[9];
            memcpy(ip_str, addr_hex + 24, 8);
            ip_str[8] = '\0';
            uint32_t ip4 = (uint32_t)strtoul(ip_str, NULL, 16);
            return ip4 != 0u && (ip4 & 0xFFu) != 0x7Fu;
        }
        return true;
    }
    return false;
}

static bool proc_net_has_established_inode(const char *proc_path, bool is_v6,
                                           const uint64_t *inodes, int n_inodes) {
    if (n_inodes <= 0) return false;
    FILE *fp = fopen(proc_path, "r");
    if (!fp) return false;

    char line[512];
    bool first = true;
    bool found = false;
    while (fgets(line, sizeof(line), fp)) {
        if (first) { first = false; continue; }
        char *save = NULL;
        char *tok = strtok_r(line, " \t\n", &save);
        int col = 0;
        const char *rem = NULL;
        const char *st = NULL;
        const char *inode_str = NULL;
        while (tok) {
            if (col == 2) rem = tok;
            else if (col == 3) st = tok;
            else if (col == 9) { inode_str = tok; break; }
            col++;
            tok = strtok_r(NULL, " \t\n", &save);
        }
        if (rem && st && inode_str && strcmp(st, "01") == 0 &&
            is_non_loopback_rem_addr(rem, is_v6)) {
            uint64_t ino = strtoull(inode_str, NULL, 10);
            for (int i = 0; i < n_inodes; i++) {
                if (inodes[i] == ino) {
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
    }
    fclose(fp);
    return found;
}

#ifndef MEETUP_NO_MAIN
static bool detect_tunnel_online(void) {
    FILE *fp = popen(
        "systemctl show -p ActiveState -p SubState -p MainPID vps1-reverse-ssh.service 2>/dev/null",
        "r");
    if (!fp) return false;

    bool active = false, running = false;
    long pid = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "ActiveState=active") == 0) active = true;
        else if (strcmp(line, "SubState=running") == 0) running = true;
        else if (strncmp(line, "MainPID=", 8) == 0) pid = atol(line + 8);
    }
    pclose(fp);

    if (!active || !running || pid <= 0) return false;

    char fd_dir[64];
    snprintf(fd_dir, sizeof(fd_dir), "/proc/%ld/fd", pid);
    DIR *dir = opendir(fd_dir);
    if (!dir) return false;

    uint64_t inodes[128];
    int n_inodes = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && n_inodes < 128) {
        if (ent->d_name[0] == '.') continue;
        char link_path[320], target[128];
        snprintf(link_path, sizeof(link_path), "%s/%s", fd_dir, ent->d_name);
        ssize_t r = readlink(link_path, target, sizeof(target) - 1);
        if (r > 8) {
            target[r] = '\0';
            if (strncmp(target, "socket:[", 8) == 0) {
                uint64_t ino = strtoull(target + 8, NULL, 10);
                if (ino > 0) inodes[n_inodes++] = ino;
            }
        }
    }
    closedir(dir);

    if (proc_net_has_established_inode("/proc/net/tcp", false, inodes, n_inodes)) return true;
    if (proc_net_has_established_inode("/proc/net/tcp6", true, inodes, n_inodes)) return true;
    return false;
}

static void read_system_metrics(MeetupSysInfo *sys, int tz_offset_hours) {
    char buf[128];
    sys->temp_c = 0.0;
    if (read_file_text(DEFAULT_THERMAL_PATH, buf, sizeof(buf))) {
        long millic = atol(buf);
        sys->temp_c = (double)millic / 1000.0;
    }

    sys->uptime_s = 0;
    if (read_file_text(DEFAULT_UPTIME_PATH, buf, sizeof(buf))) {
        sys->uptime_s = (long)strtod(buf, NULL);
    }

    time_t t = time(NULL) + (time_t)tz_offset_hours * 3600;
    struct tm tm_val;
    gmtime_r(&t, &tm_val);
    snprintf(sys->time_str, sizeof(sys->time_str), "%02d:%02d:%02d",
             tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
}
#endif /* MEETUP_NO_MAIN */

/* ==================== Software Rasterizer (1024x600) ==================== */

static inline uint32_t blend_rgb(uint32_t bg, uint32_t fg, uint8_t alpha) {
    if (alpha == 0) return bg;
    if (alpha == 255) return fg;
    uint32_t inv = 255u - alpha;
    uint32_t r = (((fg >> 16) & 0xFFu) * alpha + ((bg >> 16) & 0xFFu) * inv + 127u) / 255u;
    uint32_t g = (((fg >> 8) & 0xFFu) * alpha + ((bg >> 8) & 0xFFu) * inv + 127u) / 255u;
    uint32_t b = ((fg & 0xFFu) * alpha + (bg & 0xFFu) * inv + 127u) / 255u;
    return (r << 16) | (g << 8) | b;
}

static inline void put_pixel_aa(uint32_t *buf, int x, int y, uint32_t rgb, uint8_t alpha) {
    if ((unsigned)x >= SCREEN_W || (unsigned)y >= SCREEN_H || alpha == 0) return;
    size_t idx = (size_t)y * SCREEN_W + (size_t)x;
    buf[idx] = blend_rgb(buf[idx], rgb, alpha);
}

static void clear_canvas(uint32_t *buf, uint32_t rgb) {
    for (size_t i = 0; i < (size_t)SCREEN_W * SCREEN_H; i++) {
        buf[i] = rgb;
    }
}

static void fill_rect(uint32_t *buf, int x, int y, int w, int h, uint32_t rgb) {
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > SCREEN_W ? SCREEN_W : x + w;
    int y1 = y + h > SCREEN_H ? SCREEN_H : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = buf + (size_t)py * SCREEN_W;
        for (int px = x0; px < x1; px++) {
            row[px] = rgb;
        }
    }
}

static float sd_round_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - hx + r;
    float qy = fabsf(py - cy) - hy + r;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f) inside = 0.0f;
    return sqrtf(ox * ox + oy * oy) + inside - r;
}

static void fill_round_rect_alpha(uint32_t *buf, int x, int y, int w, int h, int r,
                                  uint32_t rgb, uint8_t opacity) {
    if (w <= 0 || h <= 0 || opacity == 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r <= 0 && opacity == 255) {
        fill_rect(buf, x, y, w, h, rgb);
        return;
    }

    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hx = w * 0.5f;
    float hy = h * 0.5f;
    int x0 = x - 1 < 0 ? 0 : x - 1;
    int y0 = y - 1 < 0 ? 0 : y - 1;
    int x1 = x + w + 1 > SCREEN_W ? SCREEN_W : x + w + 1;
    int y1 = y + h + 1 > SCREEN_H ? SCREEN_H : y + h + 1;

    for (int py = y0; py < y1; py++) {
        bool in_mid_y = (py >= y + r && py < y + h - r);
        uint32_t *row = buf + (size_t)py * SCREEN_W;
        for (int px = x0; px < x1; px++) {
            if (in_mid_y && px >= x && px < x + w) {
                row[px] = (opacity == 255) ? rgb : blend_rgb(row[px], rgb, opacity);
                continue;
            }
            if (px >= x + r && px < x + w - r && py >= y && py < y + h) {
                row[px] = (opacity == 255) ? rgb : blend_rgb(row[px], rgb, opacity);
                continue;
            }
            float d = sd_round_box((float)px + 0.5f, (float)py + 0.5f, cx, cy, hx, hy, (float)r);
            if (d < 0.65f) {
                float cov = 0.5f - d;
                if (cov > 1.0f) cov = 1.0f;
                if (cov > 0.0f) {
                    uint8_t a = (uint8_t)(cov * (float)opacity + 0.5f);
                    row[px] = blend_rgb(row[px], rgb, a);
                }
            }
        }
    }
}

static void draw_bordered_round_rect(uint32_t *buf, int x, int y, int w, int h, int r,
                                     int bdr, uint32_t fill_rgb, uint32_t bdr_rgb) {
    fill_round_rect_alpha(buf, x, y, w, h, r, bdr_rgb, 255);
    int ir = r > bdr ? (r - bdr) : 0;
    fill_round_rect_alpha(buf, x + bdr, y + bdr, w - 2 * bdr, h - 2 * bdr, ir, fill_rgb, 255);
}

static void fill_circle_aa(uint32_t *buf, float cx, float cy, float r, uint32_t rgb, uint8_t opacity) {
    int x0 = (int)floorf(cx - r - 1.5f);
    int y0 = (int)floorf(cy - r - 1.5f);
    int x1 = (int)ceilf(cx + r + 1.5f);
    int y1 = (int)ceilf(cy + r + 1.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCREEN_W) x1 = SCREEN_W;
    if (y1 > SCREEN_H) y1 = SCREEN_H;

    for (int py = y0; py < y1; py++) {
        float dy = ((float)py + 0.5f) - cy;
        for (int px = x0; px < x1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            float d = sqrtf(dx * dx + dy * dy) - r;
            if (d < 0.65f) {
                float cov = 0.5f - d;
                if (cov > 1.0f) cov = 1.0f;
                if (cov > 0.0f) {
                    put_pixel_aa(buf, px, py, rgb, (uint8_t)(cov * (float)opacity + 0.5f));
                }
            }
        }
    }
}

static float dist_point_seg(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay;
    float wx = px - ax, wy = py - ay;
    float c1 = vx * wx + vy * wy;
    if (c1 <= 0.0f) return hypotf(px - ax, py - ay);
    float c2 = vx * vx + vy * vy;
    if (c2 <= c1) return hypotf(px - bx, py - by);
    float t = c1 / c2;
    return hypotf(px - (ax + t * vx), py - (ay + t * vy));
}

static void draw_checkmark_aa(uint32_t *buf, float cx, float cy, float scale, uint32_t rgb) {
    float ax = cx - 5.5f * scale, ay = cy + 0.2f * scale;
    float mx = cx - 1.2f * scale, my = cy + 4.8f * scale;
    float bx = cx + 6.2f * scale, by = cy - 4.2f * scale;
    float r = 1.85f * scale;

    int x0 = (int)floorf(ax - r - 2.0f), y0 = (int)floorf(by - r - 2.0f);
    int x1 = (int)ceilf(bx + r + 2.0f), y1 = (int)ceilf(my + r + 2.0f);
    for (int py = y0; py <= y1; py++) {
        for (int px = x0; px <= x1; px++) {
            float fx = (float)px + 0.5f, fy = (float)py + 0.5f;
            float d1 = dist_point_seg(fx, fy, ax, ay, mx, my);
            float d2 = dist_point_seg(fx, fy, mx, my, bx, by);
            float d = (d1 < d2 ? d1 : d2) - r;
            if (d < 0.65f) {
                float cov = 0.5f - d;
                if (cov > 1.0f) cov = 1.0f;
                if (cov > 0.0f) put_pixel_aa(buf, px, py, rgb, (uint8_t)(cov * 255.0f + 0.5f));
            }
        }
    }
}

static uint32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    if (*s == 0) return 0;
    if (s[0] < 0x80) { *p += 1; return s[0]; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *p += 2;
        return ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *p += 3;
        return ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *p += 4;
        return ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
               ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
    }
    *p += 1;
    return '?';
}

static const MeetupGlyph *find_glyph(const MeetupFont *font, uint32_t cp) {
    uint32_t lo = 0, hi = font->glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t cur = font->glyphs[mid].codepoint;
        if (cur == cp) return &font->glyphs[mid];
        if (cur < cp) lo = mid + 1u;
        else hi = mid;
    }
    return NULL;
}

static const MeetupGlyph *find_glyph_or_qmark(const MeetupFont *font, uint32_t cp) {
    const MeetupGlyph *g = find_glyph(font, cp);
    return g ? g : find_glyph(font, '?');
}

static int measure_text(const MeetupFont *font, const char *text) {
    if (!text) return 0;
    int w = 0;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const MeetupGlyph *g = find_glyph_or_qmark(font, cp);
        if (g) w += g->advance;
    }
    return w;
}

static int draw_text(uint32_t *buf, const MeetupFont *font, int x, int baseline_y,
                     uint32_t rgb, const char *text) {
    if (!text) return x;
    int pen_x = x;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const MeetupGlyph *g = find_glyph_or_qmark(font, cp);
        if (!g) continue;
        int gx = pen_x + g->left;
        int gy = baseline_y - g->top;
        const uint8_t *src = font->bitmap_data + g->offset;
        for (int row = 0; row < (int)g->height; row++) {
            int py = gy + row;
            if ((unsigned)py >= SCREEN_H) continue;
            for (int col = 0; col < (int)g->width; col++) {
                uint8_t a = src[row * g->width + col];
                if (a > 0) put_pixel_aa(buf, gx + col, py, rgb, a);
            }
        }
        pen_x += g->advance;
    }
    return pen_x;
}

static void draw_text_centered(uint32_t *buf, const MeetupFont *font, int cx, int baseline_y,
                               uint32_t rgb, const char *text) {
    int w = measure_text(font, text);
    draw_text(buf, font, cx - w / 2, baseline_y, rgb, text);
}

static void draw_text_clipped(uint32_t *buf, const MeetupFont *font, int x, int baseline_y,
                              int max_w, uint32_t rgb, const char *text) {
    if (!text || max_w <= 0) return;
    if (measure_text(font, text) <= max_w) {
        draw_text(buf, font, x, baseline_y, rgb, text);
        return;
    }
    char truncated[256];
    size_t len = strlen(text);
    if (len >= sizeof(truncated) - 4) len = sizeof(truncated) - 4;
    memcpy(truncated, text, len);
    truncated[len] = '\0';

    while (len > 0) {
        /* Step back to UTF-8 codepoint boundary */
        do { len--; } while (len > 0 && ((unsigned char)truncated[len] & 0xC0) == 0x80);
        strcpy(truncated + len, "...");
        if (measure_text(font, truncated) <= max_w) break;
    }
    draw_text(buf, font, x, baseline_y, rgb, truncated);
}

/* ==================== Screen States Rendering ==================== */

static void render_chrome(uint32_t *buf, const MeetupUiConfig *cfg, const MeetupSysInfo *sys,
                          uint32_t divider_col, uint32_t meta_col) {
    /* Left top pill: dark backing guarantees >=8:1 contrast on both charcoal and emerald */
    draw_bordered_round_rect(buf, 40, 20, 344, 48, 24, 1, COL_PILL_DARK, COL_PILL_BDR);
    uint32_t dot_col = sys->tunnel_online ? COL_GREEN : COL_RED;
    fill_circle_aa(buf, 70.0f, 44.0f, 13.0f, dot_col, 48);
    fill_circle_aa(buf, 70.0f, 44.0f, 8.0f, dot_col, 255);
    draw_text(buf, &FONT_SM, 92, 51, dot_col,
              sys->tunnel_online ? "SSH TUNNEL: ONLINE" : "SSH TUNNEL: OFFLINE");

    /* Right top pill */
    char badge[48];
    snprintf(badge, sizeof(badge), "RAUC A/B · %s", cfg->version);
    int bw = measure_text(&FONT_SM, badge) + 40;
    if (bw < 210) bw = 210;
    draw_bordered_round_rect(buf, SCREEN_W - 40 - bw, 20, bw, 48, 24, 1, COL_PILL_DARK, COL_PILL_BDR);
    draw_text_centered(buf, &FONT_SM, SCREEN_W - 40 - bw / 2, 51, COL_WHITE, badge);

    /* Bottom status bar */
    fill_rect(buf, 40, 520, SCREEN_W - 80, 2, divider_col);
    draw_text(buf, &FONT_MD, 40, 566, COL_WHITE, sys->time_str);

    long up_h = sys->uptime_s / 3600;
    long up_m = (sys->uptime_s % 3600) / 60;
    long up_s = sys->uptime_s % 60;
    char right_info[96];
    snprintf(right_info, sizeof(right_info), "CPU %.1f°C  ·  UP %02ld:%02ld:%02ld",
             sys->temp_c, up_h, up_m, up_s);
    int rw = measure_text(&FONT_MD, right_info);
    draw_text(buf, &FONT_MD, SCREEN_W - 40 - rw, 566, meta_col, right_info);
}

static void render_standby_or_verified(uint32_t *buf, const MeetupUiConfig *cfg,
                                       const MeetupSysInfo *sys, bool is_verified) {
    uint32_t bg = is_verified ? COL_VERIFIED_BG : COL_STANDBY_BG;
    uint32_t divider = is_verified ? COL_VERIFIED_BDR : COL_STANDBY_BDR;
    uint32_t meta_col = is_verified ? COL_WHITE : COL_TEXT_MUTED;
    clear_canvas(buf, bg);
    render_chrome(buf, cfg, sys, divider, meta_col);

    if (is_verified) {
        const char *badge_txt = "OTA SWITCH COMPLETE";
        int tw = measure_text(&FONT_SM, badge_txt);
        int pw = 48 + tw + 24;
        int px = (SCREEN_W - pw) / 2;
        draw_bordered_round_rect(buf, px, 134, pw, 46, 23, 2, COL_VERIFIED_CARD, COL_WHITE);
        fill_circle_aa(buf, (float)(px + 28), 157.0f, 11.0f, COL_WHITE, 255);
        draw_checkmark_aa(buf, (float)(px + 28), 157.0f, 0.95f, COL_VERIFIED_BG);
        draw_text(buf, &FONT_SM, px + 48, 164, COL_WHITE, badge_txt);
    } else {
        draw_bordered_round_rect(buf, 372, 134, 280, 46, 23, 2, COL_STANDBY_CARD, COL_TERRACOTTA);
        draw_text_centered(buf, &FONT_SM, SCREEN_W / 2, 164, COL_TERRACOTTA, "ACTIVE FIRMWARE");
    }

    char left_part[32], right_part[48];
    snprintf(left_part, sizeof(left_part), "SLOT %s", sys->slot);
    snprintf(right_part, sizeof(right_part), " · %s", cfg->version);
    int w_left = measure_text(&FONT_XL, left_part);
    int w_right = measure_text(&FONT_XL, right_part);
    int start_x = (SCREEN_W - (w_left + w_right)) / 2;

    uint32_t slot_col = is_verified ? COL_WHITE : COL_TERRACOTTA;
    int x = draw_text(buf, &FONT_XL, start_x, 308, slot_col, left_part);
    draw_text(buf, &FONT_XL, x, 308, COL_WHITE, right_part);

    draw_text_centered(buf, &FONT_LG, SCREEN_W / 2, 412,
                       is_verified ? COL_WHITE : COL_TEXT_MUTED, cfg->subtitle);
}

static void render_upgrading(uint32_t *buf, const MeetupUiConfig *cfg,
                             const MeetupSysInfo *sys, const MeetupOtaState *ota,
                             int disp_percent) {
    clear_canvas(buf, COL_UPGRADE_BG);
    render_chrome(buf, cfg, sys, COL_UPGRADE_BDR, COL_TEXT_CYAN);

    /* Title row */
    draw_text(buf, &FONT_LG, 48, 138, COL_WHITE, "OTA UPGRADING...");
    char target_badge[32];
    snprintf(target_badge, sizeof(target_badge), "TARGET: SLOT %s",
             ota->target_slot[0] ? ota->target_slot : "B");
    draw_bordered_round_rect(buf, 744, 100, 232, 44, 22, 2, COL_UPGRADE_CARD, COL_CYAN);
    draw_text_centered(buf, &FONT_SM, 860, 129, COL_CYAN, target_badge);

    /* Giant centered percentage */
    char num_buf[16];
    snprintf(num_buf, sizeof(num_buf), "%d", disp_percent);
    int w_num = measure_text(&FONT_XL, num_buf);
    int w_pct = measure_text(&FONT_XL, "%");
    int px_start = (SCREEN_W - (w_num + w_pct)) / 2;
    int px_next = draw_text(buf, &FONT_XL, px_start, 248, COL_WHITE, num_buf);
    draw_text(buf, &FONT_XL, px_next, 248, COL_CYAN, "%");

    /* Full-width progress bar */
    const int bar_x = 48, bar_y = 280, bar_w = 928, bar_h = 40;
    draw_bordered_round_rect(buf, bar_x, bar_y, bar_w, bar_h, 20, 2, 0x153440u, 0x2A596Bu);
    if (disp_percent > 0) {
        int inner_w = bar_w - 8;
        int fill_w = (inner_w * disp_percent) / 100;
        if (fill_w < 32 && disp_percent > 0) fill_w = 32;
        if (fill_w > inner_w) fill_w = inner_w;
        fill_round_rect_alpha(buf, bar_x + 4, bar_y + 4, fill_w, bar_h - 8, 16, COL_CYAN, 255);
        if (fill_w > 18) {
            fill_round_rect_alpha(buf, bar_x + 4 + fill_w - 18, bar_y + 6, 16, bar_h - 12,
                                  8, COL_CYAN_BRIGHT, 200);
        }
    }

    /* Live RAUC detail line */
    const char *msg = ota->message[0] ? ota->message : "Installing update bundle...";
    draw_text_clipped(buf, &FONT_SM, 52, 355, 920, COL_TEXT_CYAN, msg);

    /* 4 Step Cards */
    const char *step_labels[4] = {
        "校验固件签名",
        "写入目标分区",
        "切换启动槽位",
        "准备重启上线",
    };
    char step2_sub[24];
    snprintf(step2_sub, sizeof(step2_sub), "SLOT %s",
             ota->target_slot[0] ? ota->target_slot : "B");

    const int card_w = 220, card_h = 114, gap = 16;
    for (int i = 0; i < 4; i++) {
        int cx = 48 + i * (card_w + gap);
        int cy = 382;
        int step_num = i + 1;
        bool done = (disp_percent >= 100) || (step_num < ota->step);
        bool active = (!done && step_num == ota->step);

        uint32_t card_fill = active ? COL_UPGRADE_ACTIVE : COL_UPGRADE_CARD;
        uint32_t card_bdr = active ? COL_CYAN : (done ? COL_GREEN : COL_UPGRADE_BDR);
        draw_bordered_round_rect(buf, cx, cy, card_w, card_h, 14, active ? 2 : 1, card_fill, card_bdr);

        /* Step indicator badge at top-left of card */
        float bx = (float)(cx + 28);
        float by = (float)(cy + 26);
        if (done) {
            fill_circle_aa(buf, bx, by, 14.0f, COL_GREEN, 255);
            draw_checkmark_aa(buf, bx, by, 1.05f, COL_WHITE);
        } else if (active) {
            fill_circle_aa(buf, bx, by, 14.0f, COL_CYAN, 255);
            char nstr[4];
            snprintf(nstr, sizeof(nstr), "%d", step_num);
            draw_text_centered(buf, &FONT_SM, (int)bx, cy + 33, COL_UPGRADE_BG, nstr);
        } else {
            fill_circle_aa(buf, bx, by, 14.0f, COL_UPGRADE_BDR, 255);
            char nstr[4];
            snprintf(nstr, sizeof(nstr), "%d", step_num);
            draw_text_centered(buf, &FONT_SM, (int)bx, cy + 33, COL_TEXT_CYAN, nstr);
        }

        if (i == 1) {
            draw_text(buf, &FONT_SM, cx + 52, cy + 33,
                      active ? COL_CYAN : (done ? COL_GREEN : COL_TEXT_CYAN), step2_sub);
        }

        uint32_t lbl_col = (done || active) ? COL_WHITE : COL_TEXT_CYAN;
        draw_text_centered(buf, &FONT_MD, cx + card_w / 2, cy + 84, lbl_col, step_labels[i]);
    }
}

static void render_failed(uint32_t *buf, const MeetupUiConfig *cfg,
                          const MeetupSysInfo *sys, const MeetupOtaState *ota) {
    clear_canvas(buf, COL_FAILED_BG);
    render_chrome(buf, cfg, sys, 0x6A2228u, COL_FAILED_SOFT);

    draw_text_centered(buf, &FONT_XL, SCREEN_W / 2, 200, COL_FAILED_RED, "OTA FAILED");

    draw_bordered_round_rect(buf, 56, 252, 912, 168, 16, 2, COL_FAILED_CARD, COL_FAILED_RED);
    const char *e1 = ota->err1[0] ? ota->err1 : (ota->message[0] ? ota->message : "rauc install failed");
    const char *e2 = ota->err2[0] ? ota->err2 : "Check bundle signature or target slot state";
    draw_text_clipped(buf, &FONT_SM, 84, 316, 856, COL_WHITE, e1);
    draw_text_clipped(buf, &FONT_SM, 84, 372, 856, COL_FAILED_SOFT, e2);

    draw_text_centered(buf, &FONT_MD, SCREEN_W / 2, 472, COL_FAILED_SOFT,
                       "5 秒后自动返回待机画面...");
}

static void render_frame(uint32_t *buf, const MeetupUiConfig *cfg,
                         const MeetupSysInfo *sys, const MeetupOtaState *ota,
                         int disp_percent) {
    if (strcmp(ota->state, "upgrading") == 0) {
        render_upgrading(buf, cfg, sys, ota, disp_percent);
    } else if (strcmp(ota->state, "failed") == 0) {
        render_failed(buf, cfg, sys, ota);
    } else if (strcmp(cfg->theme, "verified") == 0) {
        render_standby_or_verified(buf, cfg, sys, true);
    } else {
        render_standby_or_verified(buf, cfg, sys, false);
    }
}

/* ==================== Framebuffer I/O & Main Loop ==================== */
#ifndef MEETUP_NO_MAIN

typedef struct {
    int fd;
    uint8_t *mm;
    size_t mm_len;
    int width;
    int height;
    int bpp;
    int line_length;
    int r_off;
    int g_off;
    int b_off;
} FbDevice;

static void fb_close(FbDevice *fb) {
    if (fb->mm && fb->mm != MAP_FAILED) {
        munmap(fb->mm, fb->mm_len);
        fb->mm = NULL;
    }
    if (fb->fd >= 0) {
        close(fb->fd);
        fb->fd = -1;
    }
}

static bool fb_open_and_activate(FbDevice *fb, const char *dev_path) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;

    for (int attempt = 0; attempt < 40 && !g_stop; attempt++) {
        fb->fd = open(dev_path, O_RDWR);
        if (fb->fd >= 0) break;
        sleep_ms(250);
    }
    if (fb->fd < 0) {
        fprintf(stderr, "meetup-display: cannot open %s: %s\n", dev_path, strerror(errno));
        return false;
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        fprintf(stderr, "meetup-display: FBIOGET_VSCREENINFO failed: %s\n", strerror(errno));
        fb_close(fb);
        return false;
    }

    /* Rockchip DRM fbdev requires explicit force-activate + unblank to take over scanout */
    vinfo.activate |= FB_ACTIVATE_FORCE;
    if (ioctl(fb->fd, FBIOPUT_VSCREENINFO, &vinfo) < 0) {
        fprintf(stderr, "meetup-display: warning FBIOPUT_VSCREENINFO failed: %s\n", strerror(errno));
    }
    if (ioctl(fb->fd, FBIOBLANK, FB_BLANK_UNBLANK) < 0) {
        fprintf(stderr, "meetup-display: warning FBIOBLANK failed: %s\n", strerror(errno));
    }

    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(fb->fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        fprintf(stderr, "meetup-display: re-read fb info failed: %s\n", strerror(errno));
        fb_close(fb);
        return false;
    }

    fb->width = (int)vinfo.xres;
    fb->height = (int)vinfo.yres;
    fb->bpp = (int)vinfo.bits_per_pixel;
    fb->line_length = (int)finfo.line_length;
    fb->r_off = (int)vinfo.red.offset;
    fb->g_off = (int)vinfo.green.offset;
    fb->b_off = (int)vinfo.blue.offset;

    size_t req_len = (size_t)fb->height * (size_t)fb->line_length;
    fb->mm_len = finfo.smem_len > req_len ? (size_t)finfo.smem_len : req_len;
    if (fb->width <= 0 || fb->height <= 0 || fb->line_length <= 0 || fb->mm_len == 0) {
        fprintf(stderr, "meetup-display: invalid fb geometry %dx%d stride=%d\n",
                fb->width, fb->height, fb->line_length);
        fb_close(fb);
        return false;
    }

    fb->mm = mmap(NULL, fb->mm_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mm == MAP_FAILED) {
        fprintf(stderr, "meetup-display: mmap failed: %s\n", strerror(errno));
        fb->mm = NULL;
        fb_close(fb);
        return false;
    }
    return true;
}

static void fb_blit(const FbDevice *fb, const uint32_t *canvas, uint8_t *row_scratch) {
    int copy_w = fb->width < SCREEN_W ? fb->width : SCREEN_W;
    int copy_h = fb->height < SCREEN_H ? fb->height : SCREEN_H;

    for (int y = 0; y < copy_h; y++) {
        const uint32_t *src = canvas + (size_t)y * SCREEN_W;
        uint8_t *dst = fb->mm + (size_t)y * (size_t)fb->line_length;
        if (fb->bpp == 32 && fb->r_off == 16 && fb->g_off == 8 && fb->b_off == 0) {
            uint32_t *out32 = (uint32_t *)row_scratch;
            for (int x = 0; x < copy_w; x++) {
                out32[x] = src[x] | 0xFF000000u;
            }
            memcpy(dst, row_scratch, (size_t)copy_w * 4u);
        } else if (fb->bpp == 32) {
            uint32_t *out32 = (uint32_t *)row_scratch;
            for (int x = 0; x < copy_w; x++) {
                uint32_t r = (src[x] >> 16) & 0xFFu;
                uint32_t g = (src[x] >> 8) & 0xFFu;
                uint32_t b = src[x] & 0xFFu;
                out32[x] = (r << fb->r_off) | (g << fb->g_off) | (b << fb->b_off) | 0xFF000000u;
            }
            memcpy(dst, row_scratch, (size_t)copy_w * 4u);
        } else if (fb->bpp == 16) {
            uint16_t *out16 = (uint16_t *)row_scratch;
            for (int x = 0; x < copy_w; x++) {
                uint32_t r = (src[x] >> 19) & 0x1Fu;
                uint32_t g = (src[x] >> 10) & 0x3Fu;
                uint32_t b = (src[x] >> 3) & 0x1Fu;
                out16[x] = (uint16_t)((r << 11) | (g << 5) | b);
            }
            memcpy(dst, row_scratch, (size_t)copy_w * 2u);
        }
    }
}

#endif /* MEETUP_NO_MAIN */

static bool write_ppm(const char *path, const uint32_t *canvas) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    fprintf(fp, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    uint8_t row[SCREEN_W * 3];
    for (int y = 0; y < SCREEN_H; y++) {
        const uint32_t *src = canvas + (size_t)y * SCREEN_W;
        for (int x = 0; x < SCREEN_W; x++) {
            row[x * 3 + 0] = (uint8_t)((src[x] >> 16) & 0xFFu);
            row[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFFu);
            row[x * 3 + 2] = (uint8_t)(src[x] & 0xFFu);
        }
        fwrite(row, 1, sizeof(row), fp);
    }
    fclose(fp);
    return true;
}

#ifndef MEETUP_NO_MAIN
static void json_print_escaped(FILE *fp, const char *s) {
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\') fputc('\\', fp);
        fputc(*p, fp);
    }
}

int main(int argc, char **argv) {
    const char *ui_path = DEFAULT_UI_JSON;
    const char *state_path = DEFAULT_STATE_JSON;
    const char *cmdline_path = DEFAULT_CMDLINE;
    const char *fb_path = DEFAULT_FB_DEV;
    const char *ppm_out = NULL;
    const char *slot_override = NULL;
    const char *tunnel_override = NULL;
    bool print_status = false;
    bool once = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--print-status") == 0) print_status = true;
        else if (strcmp(argv[i], "--once") == 0) once = true;
        else if (strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) ppm_out = argv[++i];
        else if (strcmp(argv[i], "--ui-json") == 0 && i + 1 < argc) ui_path = argv[++i];
        else if (strcmp(argv[i], "--state-json") == 0 && i + 1 < argc) state_path = argv[++i];
        else if (strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) cmdline_path = argv[++i];
        else if (strcmp(argv[i], "--fb") == 0 && i + 1 < argc) fb_path = argv[++i];
        else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) slot_override = argv[++i];
        else if (strcmp(argv[i], "--tunnel") == 0 && i + 1 < argc) tunnel_override = argv[++i];
        else {
            fprintf(stderr, "Usage: %s [--print-status] [--dump-ppm out.ppm] [--once]\n", argv[0]);
            return 2;
        }
    }

    MeetupUiConfig cfg;
    MeetupOtaState ota;
    MeetupSysInfo sys;
    load_ui_config(ui_path, &cfg);
    load_ota_state(state_path, &ota, now_epoch_s());
    if (slot_override) snprintf(sys.slot, sizeof(sys.slot), "%s", slot_override);
    else detect_active_slot(cmdline_path, sys.slot, sizeof(sys.slot));
    if (tunnel_override) sys.tunnel_online = (strcmp(tunnel_override, "online") == 0);
    else sys.tunnel_online = detect_tunnel_online();
    read_system_metrics(&sys, cfg.tz_offset_hours);

    if (print_status) {
        printf("{\"version\":\""); json_print_escaped(stdout, cfg.version);
        printf("\",\"slot\":\""); json_print_escaped(stdout, sys.slot);
        printf("\",\"theme\":\""); json_print_escaped(stdout, cfg.theme);
        printf("\",\"subtitle\":\""); json_print_escaped(stdout, cfg.subtitle);
        printf("\",\"tunnel\":\"%s\",\"temp_c\":%.1f,\"uptime_s\":%ld,\"time\":\"%s\",\"ota_state\":\"",
               sys.tunnel_online ? "online" : "offline", sys.temp_c, sys.uptime_s, sys.time_str);
        json_print_escaped(stdout, ota.state);
        printf("\"}\n");
        return 0;
    }

    uint32_t *canvas = malloc((size_t)SCREEN_W * SCREEN_H * sizeof(uint32_t));
    if (!canvas) {
        fprintf(stderr, "meetup-display: out of memory\n");
        return 1;
    }

    if (ppm_out) {
        render_frame(canvas, &cfg, &sys, &ota, ota.percent);
        bool ok = write_ppm(ppm_out, canvas);
        free(canvas);
        return ok ? 0 : 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    FbDevice fb;
    if (!fb_open_and_activate(&fb, fb_path)) {
        free(canvas);
        return 1;
    }
    uint8_t *row_scratch = malloc((size_t)SCREEN_W * 4u);
    if (!row_scratch) {
        fb_close(&fb);
        free(canvas);
        return 1;
    }

    int disp_percent = ota.percent;
    bool was_upgrading = (strcmp(ota.state, "upgrading") == 0);
    uint64_t last_tunnel_ms = 0;
    uint64_t last_ui_ms = 0;
    char prev_time[16] = "";
    char prev_state[32] = "";
    char prev_msg[160] = "";
    int prev_disp_pct = -1;
    int prev_step = -1;
    bool prev_tunnel = !sys.tunnel_online;
    struct stat prev_state_st;
    memset(&prev_state_st, 0, sizeof(prev_state_st));

    while (!g_stop) {
        uint64_t now_ms = now_mono_ms();
        long long epoch_s = now_epoch_s();

        if (now_ms - last_ui_ms >= 2000u) {
            load_ui_config(ui_path, &cfg);
            last_ui_ms = now_ms;
        }
        if (now_ms - last_tunnel_ms >= 2000u) {
            sys.tunnel_online = tunnel_override
                ? (strcmp(tunnel_override, "online") == 0)
                : detect_tunnel_online();
            last_tunnel_ms = now_ms;
        }
        read_system_metrics(&sys, cfg.tz_offset_hours);

        struct stat cur_st;
        bool state_exists = (stat(state_path, &cur_st) == 0);
        if (!state_exists ||
            cur_st.st_mtim.tv_sec != prev_state_st.st_mtim.tv_sec ||
            cur_st.st_mtim.tv_nsec != prev_state_st.st_mtim.tv_nsec ||
            cur_st.st_ino != prev_state_st.st_ino ||
            cur_st.st_size != prev_state_st.st_size) {
            if (state_exists) prev_state_st = cur_st;
            else memset(&prev_state_st, 0, sizeof(prev_state_st));
            load_ota_state(state_path, &ota, epoch_s);
        } else if (strcmp(ota.state, "failed") == 0 || strcmp(ota.state, "upgrading") == 0) {
            /* Re-evaluate safety timeout even if file mtime did not change */
            load_ota_state(state_path, &ota, epoch_s);
        }

        bool is_upgrading = (strcmp(ota.state, "upgrading") == 0);
        if (is_upgrading) {
            if (!was_upgrading || ota.percent < disp_percent) {
                disp_percent = ota.percent;
            } else if (disp_percent < ota.percent) {
                int diff = ota.percent - disp_percent;
                int step = (diff + 1) / 2;
                if (step < 1) step = 1;
                disp_percent += step;
                if (disp_percent > ota.percent) disp_percent = ota.percent;
            }
        } else {
            disp_percent = ota.percent;
        }
        was_upgrading = is_upgrading;

        bool dirty = (strcmp(prev_time, sys.time_str) != 0) ||
                     (strcmp(prev_state, ota.state) != 0) ||
                     (strcmp(prev_msg, ota.message) != 0) ||
                     (prev_disp_pct != disp_percent) ||
                     (prev_step != ota.step) ||
                     (prev_tunnel != sys.tunnel_online);

        if (dirty) {
            render_frame(canvas, &cfg, &sys, &ota, disp_percent);
            fb_blit(&fb, canvas, row_scratch);
            snprintf(prev_time, sizeof(prev_time), "%s", sys.time_str);
            snprintf(prev_state, sizeof(prev_state), "%s", ota.state);
            snprintf(prev_msg, sizeof(prev_msg), "%s", ota.message);
            prev_disp_pct = disp_percent;
            prev_step = ota.step;
            prev_tunnel = sys.tunnel_online;
        }

        if (once) break;
        sleep_ms(is_upgrading ? 100u : 200u);
    }

    free(row_scratch);
    fb_close(&fb);
    free(canvas);
    return 0;
}
#endif /* MEETUP_NO_MAIN */
