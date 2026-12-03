/* On-screen EN / RU / 123 keyboard for XREAL One Pro glasses.
 * Dual control:
 *   - Hardware buttons: + / - moves selection, ALT or center presses key, ALT x2 cancels.
 *   - AirMouse (direct ICM-45686 Linux IIO FIFO reader — completely bypasses pilot/Binder
 *     so pilot stays SIGSTOP'd and never flickers or fights over the OLED display layer!). */

#include "kbd.h"
#include "keys.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ Direct IIO AirMouse */

#define GYRO_SCALE (4000.0 / 8388608.0)
#define PX_PER_DEG 32.0
#define DEADZONE   0.35
#define SMOOTH     0.45
#define BIAS_LIMIT 2.5

struct direct_imu {
    int fd;
    uint8_t buf[4096];
    size_t carry;
    uint64_t last_ts;
    double rate_y, rate_p;
    double bias_y, bias_p;
    double prev_y, prev_p;
    int still, bias_updates;
    double dx, dy;
};

static double dabs(double x) { return x < 0.0 ? -x : x; }
static double dclamp(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }

static void write_sysfs(const char *dir, const char *rel, const char *val) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    int fd = open(path, O_WRONLY);
    if (fd >= 0) {
        (void)!write(fd, val, strlen(val));
        close(fd);
    }
}

static void imu_open(struct direct_imu *m) {
    memset(m, 0, sizeof(*m));
    m->fd = -1;

    char dev_name[64] = "";
    DIR *d = opendir("/sys/bus/iio/devices");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strncmp(e->d_name, "icm45600_", 9)) {
                snprintf(dev_name, sizeof(dev_name), "%s", e->d_name);
                break;
            }
        }
        closedir(d);
    }
    if (!dev_name[0]) return;

    char sys_dir[160], dev_path[128], en_path[200];
    snprintf(sys_dir, sizeof(sys_dir), "/sys/bus/iio/devices/%s", dev_name);
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", dev_name);
    snprintf(en_path, sizeof(en_path), "%s/buffer/enable", sys_dir);

    int already_enabled = 0;
    FILE *ef = fopen(en_path, "r");
    if (ef) {
        char line[16] = "";
        if (fgets(line, sizeof(line), ef) && line[0] == '1') already_enabled = 1;
        fclose(ef);
    }
    if (!already_enabled) {
        write_sysfs(sys_dir, "in_accel_enable", "0");
        write_sysfs(sys_dir, "in_anglvel_enable", "0");
        write_sysfs(sys_dir, "scan_elements/in_accel_en", "1");
        write_sysfs(sys_dir, "buffer/length", "2048");
        write_sysfs(sys_dir, "buffer/enable", "1");
        write_sysfs(sys_dir, "misc_batchmode_timeout", "0");
        write_sysfs(sys_dir, "in_high_res_mode", "1");
        write_sysfs(sys_dir, "in_accel_scale", "4");
        write_sysfs(sys_dir, "in_accel_rate", "800");
        write_sysfs(sys_dir, "in_accel_enable", "1");
        write_sysfs(sys_dir, "in_anglvel_scale", "4");
        write_sysfs(sys_dir, "in_anglvel_rate", "800");
        write_sysfs(sys_dir, "in_anglvel_enable", "1");
    }

    m->fd = open(dev_path, O_RDONLY | O_NONBLOCK);
}

static void imu_close(struct direct_imu *m) {
    if (m->fd >= 0) close(m->fd);
    m->fd = -1;
    m->carry = 0;
}

static void imu_sample(struct direct_imu *m, uint64_t ts_ns, int32_t gx, int32_t gz) {
    if (ts_ns == m->last_ts) return;
    double ry = (double)gx * GYRO_SCALE;
    double rz = (double)gz * GYRO_SCALE;
    double dt = 0.0;
    if (m->last_ts > 0 && ts_ns > m->last_ts) {
        dt = (double)(ts_ns - m->last_ts) * 1e-9;
        if (dt > 0.05) dt = 0.0;
    }
    m->last_ts = ts_ns;

    double dy = dabs(ry - m->prev_y);
    double dp = dabs(rz - m->prev_p);
    m->prev_y = ry;
    m->prev_p = rz;
    if (dabs(ry) < 2.0 && dabs(rz) < 2.0 && dy < 0.4 && dp < 0.4) {
        if (++m->still >= 40) {
            double k = m->bias_updates < 100 ? 0.02 : 0.001;
            m->bias_y = dclamp(m->bias_y + (ry - m->bias_y) * k, -BIAS_LIMIT, BIAS_LIMIT);
            m->bias_p = dclamp(m->bias_p + (rz - m->bias_p) * k, -BIAS_LIMIT, BIAS_LIMIT);
            m->bias_updates++;
        }
    } else {
        m->still = 0;
    }

    double cy = ry - m->bias_y;
    double cz = rz - m->bias_p;
    if (dabs(cy) < DEADZONE) cy = 0.0;
    if (dabs(cz) < DEADZONE) cz = 0.0;
    m->rate_y += (cy - m->rate_y) * SMOOTH;
    m->rate_p += (cz - m->rate_p) * SMOOTH;

    if (dt > 0.0) {
        m->dy += m->rate_y * dt * PX_PER_DEG;
        m->dx += -m->rate_p * dt * PX_PER_DEG;
    }
}

static void imu_drain(struct direct_imu *m) {
    if (m->fd < 0) return;
    for (;;) {
        ssize_t n = read(m->fd, m->buf + m->carry, sizeof(m->buf) - m->carry);
        if (n <= 0) break;
        size_t total = m->carry + (size_t)n;
        size_t off = 0;
        while (off + 2 <= total) {
            uint16_t hdr = (uint16_t)m->buf[off] | ((uint16_t)m->buf[off + 1] << 8);
            size_t pkt_len = hdr == 3 ? 32 : (hdr == 1 || hdr == 2) ? 24 : (hdr == 0x11 || hdr == 0x12) ? 8 : 0;
            if (pkt_len == 0) { off++; continue; }
            if (off + pkt_len > total) break;
            if (hdr == 3) {
                const uint8_t *p = m->buf + off;
                int32_t gx = ((int32_t)(int8_t)p[11] << 16) | ((int32_t)p[12] << 8) | ((p[21] & 0x0F) << 4);
                int32_t gz = ((int32_t)(int8_t)p[15] << 16) | ((int32_t)p[16] << 8) | ((p[23] & 0x0F) << 4);
                uint64_t ts_ns = 0;
                memcpy(&ts_ns, p + 24, 8);
                imu_sample(m, ts_ns, gx, gz);
            }
            off += pkt_len;
        }
        m->carry = total - off;
        if (m->carry > 0 && off > 0) memmove(m->buf, m->buf + off, m->carry);
        if (m->carry >= sizeof(m->buf)) m->carry = 0;
    }
}

/* ------------------------------------------------------------------ settings & layouts */

enum {
    ACT_CHAR = 0,
    ACT_LANG,
    ACT_MOUSE,
    ACT_SPACE,
    ACT_BACKSPACE,
    ACT_CLEAR,
    ACT_SEARCH,
    ACT_CANCEL,
};

#define PORTAL_CONF "/usrdata/opt/var/portal.conf"

static int kbd_airmouse_load(void) {
    FILE *f = fopen(PORTAL_CONF, "r");
    if (!f) return 1; /* default: AirMouse enabled */
    char line[128];
    int on = 1;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "KBD_AIRMOUSE=", 13)) on = line[13] != '0';
    }
    fclose(f);
    return on;
}

static void kbd_airmouse_save(int on) {
    char lines[64][128];
    int n = 0, found = 0;
    FILE *f = fopen(PORTAL_CONF, "r");
    if (f) {
        while (n < 63 && fgets(lines[n], sizeof(lines[0]), f)) {
            if (!strncmp(lines[n], "KBD_AIRMOUSE=", 13)) {
                snprintf(lines[n], sizeof(lines[0]), "KBD_AIRMOUSE=%d\n", on ? 1 : 0);
                found = 1;
            }
            n++;
        }
        fclose(f);
    }
    if (!found && n < 64) {
        snprintf(lines[n++], sizeof(lines[0]), "KBD_AIRMOUSE=%d\n", on ? 1 : 0);
    }
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.new", PORTAL_CONF);
    f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) fputs(lines[i], f);
    if (fclose(f) == 0) (void)rename(tmp, PORTAL_CONF);
}

struct kbd_key {
    int x, y, w, h;
    const char *label;
    const char *insert;
    int action;
};

static const char *const RU_R0[] = {"Й","Ц","У","К","Е","Н","Г","Ш","Щ","З","Х", NULL};
static const char *const RU_R1[] = {"Ф","Ы","В","А","П","Р","О","Л","Д","Ж","Э", NULL};
static const char *const RU_R2[] = {"Я","Ч","С","М","И","Т","Ь","Б","Ю","Ъ","Ё", NULL};

static const char *const EN_R0[] = {"Q","W","E","R","T","Y","U","I","O","P", NULL};
static const char *const EN_R1[] = {"A","S","D","F","G","H","J","K","L", NULL};
static const char *const EN_R2[] = {"Z","X","C","V","B","N","M", NULL};

static const char *const NUM_R0[] = {"1","2","3","4","5","6","7","8","9","0", NULL};
static const char *const NUM_R1[] = {"-",".",":","!","?","'","(",")","/", NULL};
static const char *const NUM_R2[] = {"+","_",",","&","#", NULL};

static int count_row(const char *const *r) {
    int n = 0;
    while (r[n]) n++;
    return n;
}

static int build_keys(int layout, int mouse_on, struct kbd_key *keys, int max_keys) {
    const char *const *rows[3];
    const char *lang_label;
    if (layout == 0) {
        rows[0] = EN_R0; rows[1] = EN_R1; rows[2] = EN_R2;
        lang_label = "RU";
    } else if (layout == 1) {
        rows[0] = RU_R0; rows[1] = RU_R1; rows[2] = RU_R2;
        lang_label = "123";
    } else {
        rows[0] = NUM_R0; rows[1] = NUM_R1; rows[2] = NUM_R2;
        lang_label = "EN";
    }

    int n = 0;
    const int key_w = 132, key_h = 104, gap = 14;
    const int start_y = 330;

    for (int r = 0; r < 3; r++) {
        int cnt = count_row(rows[r]);
        int total_w = cnt * key_w + (cnt - 1) * gap;
        int x0 = (OSD_WIDTH - total_w) / 2;
        int y = start_y + r * (key_h + gap);
        for (int c = 0; c < cnt && n < max_keys; c++) {
            keys[n++] = (struct kbd_key){
                .x = x0 + c * (key_w + gap),
                .y = y,
                .w = key_w,
                .h = key_h,
                .label = rows[r][c],
                .insert = rows[r][c],
                .action = ACT_CHAR,
            };
        }
    }

    /* Bottom action row */
    struct { const char *lbl; int w; int act; } acts[] = {
        { lang_label,                          120, ACT_LANG },
        { mouse_on ? "Mouse:ON" : "Mouse:OFF", 240, ACT_MOUSE },
        { "Space",                             280, ACT_SPACE },
        { "Del",                               180, ACT_BACKSPACE },
        { "Clear",                             180, ACT_CLEAR },
        { "Search",                            240, ACT_SEARCH },
        { "Cancel",                            190, ACT_CANCEL },
    };
    int acnt = (int)(sizeof(acts) / sizeof(acts[0]));
    int total_w = (acnt - 1) * gap;
    for (int i = 0; i < acnt; i++) total_w += acts[i].w;
    int x = (OSD_WIDTH - total_w) / 2;
    int y = start_y + 3 * (key_h + gap) + 12;
    for (int i = 0; i < acnt && n < max_keys; i++) {
        keys[n++] = (struct kbd_key){
            .x = x, .y = y, .w = acts[i].w, .h = key_h,
            .label = acts[i].lbl, .insert = " ", .action = acts[i].act,
        };
        x += acts[i].w + gap;
    }
    return n;
}

/* ------------------------------------------------------------------ drawing */

static int utf8_chars(const char *s) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) n++;
    return n;
}

static void draw_kbd(struct osd *d, const char *text, const struct kbd_key *keys, int count,
                     int sel, int layout, int aim_mode, int cx, int cy) {
    osd_box(d, 0, 0, OSD_WIDTH, OSD_HEIGHT, 12, 15, 22);

    const char *lname = layout == 0 ? "EN" : layout == 1 ? "RU" : "123";
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "Search  [%s]  %s", lname, aim_mode ? "· AirMouse" : "· Buttons");
    osd_text(d, 160, 82, hdr, 3, 48);

    osd_box(d, 160, 154, OSD_WIDTH - 320, 112, 24, 30, 44);
    osd_box(d, 160, 262, OSD_WIDTH - 320, 4, 66, 140, 250);
    char shown[180];
    snprintf(shown, sizeof(shown), "%s_", text);
    osd_text(d, 196, 186, shown, 3, 56);

    for (int i = 0; i < count; i++) {
        const struct kbd_key *k = &keys[i];
        int hi = (i == sel);
        if (hi) {
            osd_box(d, k->x - 4, k->y - 4, k->w + 8, k->h + 8, 90, 175, 255);
            osd_box(d, k->x, k->y, k->w, k->h, 45, 115, 225);
        } else if (k->action == ACT_SEARCH) {
            osd_box(d, k->x, k->y, k->w, k->h, 28, 92, 56);
        } else if (k->action == ACT_CANCEL) {
            osd_box(d, k->x, k->y, k->w, k->h, 90, 34, 38);
        } else if (k->action != ACT_CHAR) {
            osd_box(d, k->x, k->y, k->w, k->h, 36, 44, 62);
        } else {
            osd_box(d, k->x, k->y, k->w, k->h, 26, 33, 48);
        }
        int scale = 3;
        int tw = utf8_chars(k->label) * 8 * scale;
        int th = 16 * scale;
        int tx = k->x + (k->w - tw) / 2;
        int ty = k->y + (k->h - th) / 2;
        if (tx < k->x + 6) tx = k->x + 6;
        osd_text(d, tx, ty, k->label, scale, 16);
    }

    osd_text(d, 160, 950, "Head (AirMouse) or +/-: move   ALT / Center: press   ALT x2: cancel", 2, 90);

    if (aim_mode) {
        osd_box(d, cx - 18, cy - 2, 36, 4, 255, 225, 70);
        osd_box(d, cx - 2, cy - 18, 4, 36, 255, 225, 70);
        osd_box(d, cx - 4, cy - 4, 8, 8, 255, 255, 255);
    }
    osd_present(d);
}

/* ------------------------------------------------------------------ main loop */

static int64_t kbd_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void utf8_backspace(char *buf) {
    size_t len = strlen(buf);
    if (!len) return;
    while (len > 0 && (((unsigned char)buf[len - 1]) & 0xC0) == 0x80) len--;
    if (len > 0) len--;
    buf[len] = '\0';
}

int kbd_run(struct osd *d, int kfd, char *out, size_t out_size) {
    char buf[128] = "";
    if (out && out[0]) {
        size_t n = strlen(out);
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        memcpy(buf, out, n);
        buf[n] = '\0';
    }

    struct kbd_key keys[64];
    int layout = 0; /* start with EN */
    int mouse_on = kbd_airmouse_load();
    int count = build_keys(layout, mouse_on, keys, 64);
    int sel = 0;

    struct direct_imu imu;
    memset(&imu, 0, sizeof(imu));
    imu.fd = -1;
    if (mouse_on) imu_open(&imu);

    double cx = OSD_WIDTH / 2.0, cy = 520.0;
    int last_cx = (int)cx, last_cy = (int)cy;
    int aim_mode = mouse_on && imu.fd >= 0;
    int dirty = 1;
    int64_t last_draw = 0;

    int64_t alt_down_at = 0, alt_deadline = 0, mode_down_at = 0;
    int alt_taps = 0;

    struct input_event ev;
    while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}

    int result = 0;
    for (;;) {
        int64_t now = kbd_now_ms();
        if (dirty && (now - last_draw >= 30 || last_draw == 0)) {
            draw_kbd(d, buf, keys, count, sel, layout, aim_mode, (int)cx, (int)cy);
            last_draw = now;
            last_cx = (int)cx;
            last_cy = (int)cy;
            dirty = 0;
        }

        struct pollfd pfds[2] = {
            {.fd = kfd, .events = POLLIN},
            {.fd = imu.fd, .events = POLLIN},
        };
        (void)poll(pfds, imu.fd >= 0 ? 2 : 1, 20);

        now = kbd_now_ms();
        int trigger = 0; /* 1=press sel, 2=cancel */

        if (imu.fd >= 0) {
            imu_drain(&imu);
            if (dabs(imu.dx) + dabs(imu.dy) > 0.5) {
                cx = dclamp(cx + imu.dx, 80.0, OSD_WIDTH - 80.0);
                cy = dclamp(cy + imu.dy, 120.0, OSD_HEIGHT - 80.0);
                imu.dx = 0.0;
                imu.dy = 0.0;
                aim_mode = 1;
                int ix = (int)cx, iy = (int)cy;
                int prev_sel = sel;
                for (int i = 0; i < count; i++) {
                    if (ix >= keys[i].x && ix <= keys[i].x + keys[i].w &&
                        iy >= keys[i].y && iy <= keys[i].y + keys[i].h) {
                        sel = i;
                        break;
                    }
                }
                if (sel != prev_sel || abs(ix - last_cx) >= 4 || abs(iy - last_cy) >= 4) {
                    dirty = 1;
                }
            }
        }

        while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != EV_KEY) continue;
            if (ev.code == KEY_CODE_ALT) {
                if (ev.value == 1) alt_down_at = now;
                else if (ev.value == 0 && alt_down_at) {
                    if (now - alt_down_at < 600) {
                        alt_taps++;
                        alt_deadline = now + 350;
                    }
                    alt_down_at = 0;
                }
            } else if (ev.code == KEY_CODE_MODE) {
                if (ev.value == 1) mode_down_at = now;
                else if (ev.value == 0 && mode_down_at) {
                    if (now - mode_down_at < 600) trigger = 1;
                    mode_down_at = 0;
                }
            } else if (ev.value == 1 && ev.code == KEY_CODE_UP) {
                aim_mode = 0;
                sel = (sel + 1) % count;
                dirty = 1;
            } else if (ev.value == 1 && ev.code == KEY_CODE_DOWN) {
                aim_mode = 0;
                sel = (sel - 1 + count) % count;
                dirty = 1;
            }
        }

        if (alt_taps && now >= alt_deadline) {
            trigger = alt_taps >= 2 ? 2 : 1;
            alt_taps = 0;
        }

        if (trigger == 2) {
            result = 0;
            break;
        }
        if (trigger == 1 && sel >= 0 && sel < count) {
            const struct kbd_key *k = &keys[sel];
            if (k->action == ACT_CHAR || k->action == ACT_SPACE) {
                size_t cur = strlen(buf), add = strlen(k->insert);
                if (cur + add < sizeof(buf) - 1) {
                    memcpy(buf + cur, k->insert, add + 1);
                }
                dirty = 1;
            } else if (k->action == ACT_BACKSPACE) {
                utf8_backspace(buf);
                dirty = 1;
            } else if (k->action == ACT_CLEAR) {
                buf[0] = '\0';
                dirty = 1;
            } else if (k->action == ACT_LANG) {
                layout = (layout + 1) % 3;
                count = build_keys(layout, mouse_on, keys, 64);
                if (sel >= count) sel = count - 1;
                dirty = 1;
            } else if (k->action == ACT_MOUSE) {
                mouse_on = !mouse_on;
                kbd_airmouse_save(mouse_on);
                if (mouse_on) {
                    if (imu.fd < 0) imu_open(&imu);
                    aim_mode = imu.fd >= 0;
                } else {
                    imu_close(&imu);
                    aim_mode = 0;
                }
                count = build_keys(layout, mouse_on, keys, 64);
                if (sel >= count) sel = count - 1;
                dirty = 1;
            } else if (k->action == ACT_SEARCH) {
                if (buf[0]) {
                    size_t n = strlen(buf);
                    if (n >= out_size) n = out_size - 1;
                    memcpy(out, buf, n);
                    out[n] = '\0';
                    result = 1;
                    break;
                }
            } else if (k->action == ACT_CANCEL) {
                result = 0;
                break;
            }
        }
    }

    imu_close(&imu);
    return result;
}
