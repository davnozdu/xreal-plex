/* On-screen EN / RU / 123 keyboard for XREAL One Pro glasses.
 * Dual control:
 *   - Hardware buttons: + / - moves selection, ALT or center presses key, ALT x2 cancels.
 *   - AirMouse: uses /lib/libimu.so (temporarily resumes pilot if SIGSTOP'd, re-stops on
 *     close), with fallback to direct /dev/icm45600_* IIO if pilot is absent. */

#include "kbd.h"
#include "keys.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ IMU AirMouse */

#define GYRO_SCALE (4000.0 / 8388608.0)
#define PX_PER_DEG 32.0
#define DEADZONE   0.35
#define SMOOTH     0.45
#define BIAS_LIMIT 2.5

static volatile double g_dx = 0.0, g_dy = 0.0;
static uint64_t g_last_ts = 0;
static double g_rate_y = 0.0, g_rate_p = 0.0;
static double g_bias_y = 0.0, g_bias_p = 0.0;
static double g_prev_y = 0.0, g_prev_p = 0.0;
static int g_still = 0, g_bias_updates = 0;

static double dabs(double x) { return x < 0.0 ? -x : x; }
static double dclamp(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }

static void imu_feed_sample(uint64_t ts_ns, int32_t gx, int32_t gz) {
    if (ts_ns == g_last_ts) return;
    double ry = (double)gx * GYRO_SCALE;
    double rz = (double)gz * GYRO_SCALE;
    double dt = 0.0;
    if (g_last_ts > 0 && ts_ns > g_last_ts) {
        dt = (double)(ts_ns - g_last_ts) * 1e-9;
        if (dt > 0.05) dt = 0.0;
    }
    g_last_ts = ts_ns;

    double dy = dabs(ry - g_prev_y);
    double dp = dabs(rz - g_prev_p);
    g_prev_y = ry;
    g_prev_p = rz;
    if (dabs(ry) < 2.0 && dabs(rz) < 2.0 && dy < 0.4 && dp < 0.4) {
        if (++g_still >= 40) {
            double k = g_bias_updates < 100 ? 0.02 : 0.001;
            g_bias_y = dclamp(g_bias_y + (ry - g_bias_y) * k, -BIAS_LIMIT, BIAS_LIMIT);
            g_bias_p = dclamp(g_bias_p + (rz - g_bias_p) * k, -BIAS_LIMIT, BIAS_LIMIT);
            g_bias_updates++;
        }
    } else {
        g_still = 0;
    }

    double cy = ry - g_bias_y;
    double cz = rz - g_bias_p;
    if (dabs(cy) < DEADZONE) cy = 0.0;
    if (dabs(cz) < DEADZONE) cz = 0.0;
    g_rate_y += (cy - g_rate_y) * SMOOTH;
    g_rate_p += (cz - g_rate_p) * SMOOTH;

    if (dt > 0.0) {
        g_dy += g_rate_y * dt * PX_PER_DEG;
        g_dx += -g_rate_p * dt * PX_PER_DEG;
    }
}

static void imu_parse_bsp(const unsigned char *p) {
    if (p[0] != 2) return;
    uint64_t ts = 0;
    uint32_t flags = 0;
    int32_t rgx = 0, rgz = 0;
    memcpy(&ts, p + 0x05, 8);
    memcpy(&flags, p + 0x15, 4);
    memcpy(&rgx, p + 0x19, 4);
    memcpy(&rgz, p + 0x21, 4);
    if ((flags & 0x0b) != 0x0b) return;
    imu_feed_sample(ts, rgx, rgz);
}

static void imu_on_batch(const void *data, int len) {
    const unsigned char *buf = (const unsigned char *)data;
    if (!buf || len < 128) return;
    if (len >= 0x34 + 128) {
        int count = (len - 0x34) / 128;
        if (count > 10) count = 10;
        for (int i = 0; i < count; i++) imu_parse_bsp(buf + 0x34 + i * 128);
    } else {
        imu_parse_bsp(buf);
    }
}

static pid_t find_pilot_state(int *stopped) {
    *stopped = 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[64], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/%.20s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int match = fgets(comm, sizeof(comm), f) && strcmp(comm, "pilot\n") == 0;
        fclose(f);
        if (!match) continue;
        found = (pid_t)strtol(e->d_name, NULL, 10);
        snprintf(path, sizeof(path), "/proc/%.20s/stat", e->d_name);
        f = fopen(path, "r");
        if (f) {
            char statline[256] = "";
            if (fgets(statline, sizeof(statline), f)) {
                char *rp = strrchr(statline, ')');
                if (rp && rp[1] == ' ' && (rp[2] == 'T' || rp[2] == 't' || rp[2] == 'Z'))
                    *stopped = 1;
            }
            fclose(f);
        }
        break;
    }
    closedir(d);
    return found;
}

struct imu_handle {
    void *lib;
    int (*set_cb_eis)(void (*)(const void *, int));
    int (*set_cb)(void (*)(const void *, int));
    int (*stop)(void);
    pid_t resumed_pilot;
    int active;
};

/* IMU и магнитометр в простое выключены (12 % ядра на 800 Гц прерываниях).
 * Включаем на время AirMouse, как это делает плеер в xreal_imu.c. */
static void iio_write(const char *dir, const char *name, const char *val) {
    char path[220];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(val, f);
    fclose(f);
}

static int g_iio_we_enabled = 0;

static void iio_enable(int on) {
    DIR *d = opendir("/sys/bus/iio/devices");
    if (!d) return;
    char imu[80] = "", mag[80] = "";
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!imu[0] && !strncmp(e->d_name, "icm45600_", 9)) snprintf(imu, sizeof imu, "%s", e->d_name);
        else if (!mag[0] && !strncmp(e->d_name, "mmc5603", 7)) snprintf(mag, sizeof mag, "%s", e->d_name);
    }
    closedir(d);

    if (on) {
        if (!imu[0]) return;
        char dir[120], en[160];
        snprintf(dir, sizeof dir, "/sys/bus/iio/devices/%s", imu);
        snprintf(en, sizeof en, "%s/buffer/enable", dir);
        FILE *f = fopen(en, "r");
        int was = 0;
        if (f) { int c = fgetc(f); was = c == '1'; fclose(f); }
        if (!was) {
            iio_write(dir, "in_accel_enable", "0");
            iio_write(dir, "in_anglvel_enable", "0");
            iio_write(dir, "scan_elements/in_accel_en", "1");
            iio_write(dir, "buffer/length", "2048");
            iio_write(dir, "buffer/enable", "1");
            iio_write(dir, "misc_batchmode_timeout", "0");
            iio_write(dir, "in_high_res_mode", "1");
            iio_write(dir, "in_accel_scale", "4");
            iio_write(dir, "in_accel_rate", "800");
            iio_write(dir, "in_accel_enable", "1");
            iio_write(dir, "in_anglvel_scale", "4");
            iio_write(dir, "in_anglvel_rate", "800");
            iio_write(dir, "in_anglvel_enable", "1");
            g_iio_we_enabled = 1;
        }
        if (mag[0]) {
            char mdir[120];
            snprintf(mdir, sizeof mdir, "/sys/bus/iio/devices/%s", mag);
            iio_write(mdir, "buffer/enable", "1");
        }
    } else if (g_iio_we_enabled && imu[0]) {
        char dir[120], mdir[120];
        snprintf(dir, sizeof dir, "/sys/bus/iio/devices/%s", imu);
        iio_write(dir, "in_accel_enable", "0");
        iio_write(dir, "in_anglvel_enable", "0");
        iio_write(dir, "buffer/enable", "0");
        if (mag[0]) {
            snprintf(mdir, sizeof mdir, "/sys/bus/iio/devices/%s", mag);
            iio_write(mdir, "buffer/enable", "0");
        }
        g_iio_we_enabled = 0;
    }
}

static int g_imu_ready = 0;   /* libimu запущен один раз за жизнь процесса */

static void imu_open(struct imu_handle *h) {
    if (g_imu_ready) {
        /* повторный вход: NRImuStop/NRImuStart плохо переживают цикл, поэтому поток
         * не перезапускаем — только возвращаем буферы IIO и снова слушаем сэмплы */
        iio_enable(1);
        g_dx = g_dy = 0.0;
        g_last_ts = 0;
        h->active = 1;
        return;
    }
    memset(h, 0, sizeof(*h));
    g_dx = g_dy = 0.0;
    g_last_ts = 0;
    g_rate_y = g_rate_p = g_bias_y = g_bias_p = g_prev_y = g_prev_p = 0.0;
    g_still = g_bias_updates = 0;

    int pilot_stopped = 0;
    pid_t pilot_pid = find_pilot_state(&pilot_stopped);
    /* libimu.so читает /dev/icm45600_* сам, Pilot для этого не нужен; но после
     * энергосбережения буферы IIO выключены — включаем их здесь и гасим на выходе. */
    iio_enable(1);
    if (pilot_pid > 0 && pilot_stopped) {
        if (kill(pilot_pid, SIGCONT) != 0) return;
        h->resumed_pilot = pilot_pid;
        usleep(80000);
    }

    h->lib = dlopen("/lib/libimu.so", RTLD_LAZY);
    if (!h->lib) {
        if (h->resumed_pilot > 0) kill(h->resumed_pilot, SIGSTOP);
        h->resumed_pilot = 0;
        return;
    }
    h->set_cb_eis = dlsym(h->lib, "NRImuSetCallback_EIS");
    h->set_cb = dlsym(h->lib, "NRImuSetCallback");
    int (*start)(void) = dlsym(h->lib, "NRImuStart");
    h->stop = dlsym(h->lib, "NRImuStop");
    if ((!h->set_cb_eis && !h->set_cb) || !start || !h->stop || start() != 0) {
        dlclose(h->lib);
        if (h->resumed_pilot > 0) kill(h->resumed_pilot, SIGSTOP);
        memset(h, 0, sizeof(*h));
        return;
    }
    if (h->set_cb_eis) h->set_cb_eis(imu_on_batch);
    if (h->set_cb) h->set_cb(imu_on_batch);
    h->active = 1;
    g_imu_ready = 1;
}

static void imu_close(struct imu_handle *h) {
    if (!h->active) return;
    if (g_imu_ready) {
        /* сенсоры в 0, поток libimu остаётся живым для следующего входа */
        h->active = 0;
        iio_enable(0);
        return;
    }
    if (h->set_cb_eis) h->set_cb_eis(NULL);
    if (h->set_cb) h->set_cb(NULL);
    if (h->stop) h->stop();
    if (h->lib) dlclose(h->lib);
    if (h->resumed_pilot > 0) kill(h->resumed_pilot, SIGSTOP);
    iio_enable(0);
    memset(h, 0, sizeof(*h));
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

    struct imu_handle imu;
    memset(&imu, 0, sizeof(imu));
    if (mouse_on) imu_open(&imu);

    double cx = OSD_WIDTH / 2.0, cy = 520.0;
    int last_cx = (int)cx, last_cy = (int)cy;
    int aim_mode = mouse_on && imu.active;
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

        struct pollfd p = {.fd = kfd, .events = POLLIN};
        (void)poll(&p, 1, 20);

        now = kbd_now_ms();
        int trigger = 0; /* 1=press sel, 2=cancel */

        if (imu.active) {
            double dx = g_dx, dy = g_dy;
            g_dx = 0.0;
            g_dy = 0.0;
            if (dabs(dx) + dabs(dy) > 0.5) {
                cx = dclamp(cx + dx, 80.0, OSD_WIDTH - 80.0);
                cy = dclamp(cy + dy, 120.0, OSD_HEIGHT - 80.0);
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
                    if (!imu.active) imu_open(&imu);
                    aim_mode = imu.active;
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
