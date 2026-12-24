/* Drawing: a tab bar, a 6x2 poster grid and a details page, all in the OSD layer.
 * Only the temple buttons drive it, so everything is a single linear cursor. */

#include "ui.h"
#include "plex.h"
#include "jpegd.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wall"
#pragma clang diagnostic ignored "-Wextra"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wcast-qual"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wcomma"
#include "stb_image.h"
#pragma clang diagnostic pop

#define CACHE_SLOTS 28

int ui_cols = 6, ui_rows = 2, ui_poster_w = 240, ui_poster_h = 360;
const char *ui_brand = "PLEX", *ui_login_title = "Sign in to Plex", *ui_login_site = "plex.tv/link";

void ui_set_torsher(void) {
    ui_brand = "TORRENTS";
}

void ui_set_iptv(void) {
    ui_brand = "IPTV";
}

void ui_set_youtube(void) {
    ui_cols = 4;
    ui_rows = 3;
    ui_poster_w = 400;
    ui_poster_h = 225;
    ui_brand = "YOUTUBE";
    ui_login_title = "Sign in to YouTube";
    ui_login_site = "youtube.com/activate";
}
#define BIG_W 400
#define BIG_H 600

struct poster {
    char thumb[288];
    int w, h, failed;
    unsigned stamp;
    uint16_t *px;
};

static struct poster cache[CACHE_SLOTS];
static unsigned clock_stamp;

/* ------------------------------------------------------------------ cpu boost */

/* While a page of posters is decoded the clock is lifted to the vendor "over" step
 * (1584 MHz, the same step cpufreqd uses for AI HDR) and put back right after, to the
 * ceiling that was there before (cpufreqd's or the vendor's). */
#define CPU_MAX "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq"
#define CPU_BOOST_KHZ 1584000
static long cpu_saved;

static void cpu_boost(int on) {
    if (on) {
        if (cpu_saved) return;
        FILE *f = fopen(CPU_MAX, "r");
        if (!f) return;
        long cur = 0;
        if (fscanf(f, "%ld", &cur) != 1) cur = 0;
        fclose(f);
        if (cur <= 0 || cur >= CPU_BOOST_KHZ || access("/usrdata/opt/cpufreq.off", F_OK) == 0) return;
        f = fopen(CPU_MAX, "w");
        if (!f) return;
        fprintf(f, "%d\n", CPU_BOOST_KHZ);
        fclose(f);
        cpu_saved = cur;
    } else if (cpu_saved) {
        FILE *f = fopen(CPU_MAX, "w");
        if (f) { fprintf(f, "%ld\n", cpu_saved); fclose(f); }
        cpu_saved = 0;
    }
}

/* ------------------------------------------------------------------ pictures */

static unsigned char *read_file(const char *path, int *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 128 * 1024, used = 0;
    unsigned char *buf = malloc(cap);
    while (buf) {
        if (used == cap) {
            unsigned char *next = cap < 8u * 1024 * 1024 ? realloc(buf, cap * 2) : NULL;
            if (!next) { free(buf); buf = NULL; break; }
            buf = next;
            cap *= 2;
        }
        ssize_t n = read(fd, buf + used, cap - used);
        if (n < 0) { free(buf); buf = NULL; break; }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    *len = (int)used;
    return buf;
}

/* The JPEG block of the SoC, driven by a helper process (jpegd.c). Whatever it does not
 * take, or while it is starting, stb_image decodes as before. */
#define JPEGD_BIN "/usrdata/opt/bin/xreal_jpegd"
#define JPEGD_REPLY_MS 400
static enum { JPEGD_IDLE, JPEGD_STARTING, JPEGD_READY, JPEGD_OFF } jd_state;
static pid_t jd_pid;
static int jd_in = -1, jd_out = -1;
static uint16_t *jd_px;

static void jpegd_close(void) {
    if (jd_in >= 0) close(jd_in);
    if (jd_out >= 0) close(jd_out);
    if (jd_px) munmap(jd_px, JPEGD_MAX_OUT);
    jd_in = jd_out = -1;
    jd_px = NULL;
}

/* 1 = a reply is there; the helper may also have left (idle) or never come up */
static int jpegd_reply(int timeout_ms, int32_t *rc) {
    struct pollfd p = {.fd = jd_out, .events = POLLIN};
    int n;
    do n = poll(&p, 1, timeout_ms); while (n < 0 && errno == EINTR);
    if (n == 0) return 0;
    return n > 0 && read(jd_out, rc, sizeof(*rc)) == (ssize_t)sizeof(*rc) ? 1 : -1;
}

static void jpegd_reap(void) {
    if (jd_pid > 0 && waitpid(jd_pid, NULL, WNOHANG) == jd_pid) jd_pid = 0;
}

static void jpegd_start(void) {
    jpegd_reap();
    if (jd_state == JPEGD_READY && jd_pid == 0) { jpegd_close(); jd_state = JPEGD_IDLE; }   /* left when idle */
    if (jd_state != JPEGD_IDLE || jd_pid > 0 || plex_is_iptv()) return;
    if (access(JPEGD_BIN, X_OK) != 0) { jd_state = JPEGD_OFF; return; }
    int rq[2] = {-1, -1}, rp[2] = {-1, -1};
    char name[64];
    snprintf(name, sizeof(name), "/tmp/.jpegd.%d", (int)getpid());
    int px = open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    unlink(name);
    if (px >= 0 && ftruncate(px, JPEGD_MAX_OUT) == 0) {
        jd_px = mmap(NULL, JPEGD_MAX_OUT, PROT_READ | PROT_WRITE, MAP_SHARED, px, 0);
        if (jd_px == MAP_FAILED) jd_px = NULL;
    }
    if (jd_px && pipe(rq) == 0 && pipe(rp) == 0) jd_pid = fork();
    if (jd_px && rp[1] >= 0 && jd_pid == 0) {
        /* nothing else is inherited: not the grabbed buttons, not the display */
        for (int fd = 3; fd < 256; fd++) if (fd != rq[0] && fd != rp[1] && fd != px) close(fd);
        fcntl(px, F_SETFD, 0);
        setsid();
        char a[3][12];
        snprintf(a[0], sizeof(a[0]), "%d", rq[0]);
        snprintf(a[1], sizeof(a[1]), "%d", rp[1]);
        snprintf(a[2], sizeof(a[2]), "%d", px);
        setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
        execl(JPEGD_BIN, "xreal_jpegd", a[0], a[1], a[2], (char *)NULL);
        _exit(127);
    }
    if (rq[0] >= 0) close(rq[0]);
    if (rp[1] >= 0) close(rp[1]);
    if (px >= 0) close(px);
    jd_in = rq[1];
    jd_out = rp[0];
    if (jd_in >= 0) fcntl(jd_in, F_SETFD, FD_CLOEXEC);
    if (jd_out >= 0) fcntl(jd_out, F_SETFD, FD_CLOEXEC);
    jd_state = JPEGD_STARTING;
    if (jd_pid <= 0) { jd_pid = 0; jpegd_close(); jd_state = JPEGD_OFF; }
}

/* before a player starts, and at exit: the decoder channel and its memory must be free */
void ui_jpegd_stop(void) {
    jpegd_close();
    if (jd_state != JPEGD_OFF) jd_state = JPEGD_IDLE;
    for (int i = 0; jd_pid > 0 && i < 150; i++) {
        jpegd_reap();
        if (jd_pid > 0) usleep(10000);
    }
}

static int jpegd_decode(const char *path, uint16_t *out, int dw, int dh) {
    int32_t rc = 0;
    struct jpegd_request rq = {.width = dw, .height = dh};
    if (jd_state == JPEGD_STARTING) {
        int got = jpegd_reply(0, &rc);
        if (got == 0) return -1;
        if (got < 0 || rc != 0) { plex_log("jpegd: not available (%d)", (int)rc); jpegd_close(); jd_state = JPEGD_OFF; return -1; }
        jd_state = JPEGD_READY;
    }
    if (jd_state != JPEGD_READY || dw > 640 || dh > 640 || strlen(path) >= sizeof(rq.path)) return -1;
    snprintf(rq.path, sizeof(rq.path), "%s", path);
    int got = write(jd_in, &rq, sizeof(rq)) == (ssize_t)sizeof(rq) ? jpegd_reply(JPEGD_REPLY_MS, &rc) : -1;
    if (got < 0) {                              /* left after a quiet while: again next time */
        jpegd_close();
        jd_state = JPEGD_IDLE;
        jpegd_start();
        return -1;
    }
    if (got == 0 || rc == -5) {                 /* stuck: never wait for it again */
        plex_log("jpegd: no answer for %s", path);
        jpegd_close();
        jd_state = JPEGD_OFF;
        return -1;
    }
    if (rc != 0) return -1;
    memcpy(out, jd_px, (size_t)dw * (size_t)dh * 2);
    return 0;
}

/* cover-scales the picture into dw x dh RGB565 */
static uint16_t *decode(const char *path, int dw, int dh) {
    if (jd_state == JPEGD_STARTING || jd_state == JPEGD_READY) {
        uint16_t *hw = malloc((size_t)dw * (size_t)dh * 2);
        if (hw && jpegd_decode(path, hw, dw, dh) == 0) return hw;
        free(hw);
    }
    int len = 0;
    unsigned char *buf = read_file(path, &len);
    if (!buf) return NULL;
    int iw = 0, ih = 0, ic = 0;
    if (len <= 0 || !stbi_info_from_memory(buf, len, &iw, &ih, &ic) || iw <= 0 || ih <= 0 ||
        iw > 4096 || ih > 4096 || (int64_t)iw * ih > 8 * 1024 * 1024) {
        free(buf);
        return NULL;
    }
    int w = 0, h = 0, comp = 0;
    unsigned char *rgb = stbi_load_from_memory(buf, len, &w, &h, &comp, 3);
    free(buf);
    if (!rgb || w <= 0 || h <= 0) {
        if (rgb) stbi_image_free(rgb);
        return NULL;
    }
    uint16_t *out = malloc((size_t)dw * (size_t)dh * 2);
    if (out) {
        if (plex_is_iptv()) for (int i = 0; i < dw * dh; i++) out[i] = 0x2104;
        int sw = w, sh = h;
        if (plex_is_iptv()) {
            if ((long)w * dh > (long)h * dw) sh = (int)((long)w * dh / dw);
            else sw = (int)((long)h * dw / dh);
        } else {
            if ((long)w * dh > (long)h * dw) sw = (int)((long)h * dw / dh);
            else sh = (int)((long)w * dh / dw);
        }
        if (sw < 1) sw = 1;
        if (sh < 1) sh = 1;
        int ox = (w - sw) / 2, oy = (h - sh) / 2;
        int dx = plex_is_iptv() ? (dw - (int)((long)sw * dw / w)) / 2 : 0;
        int dy = plex_is_iptv() ? (dh - (int)((long)sh * dh / h)) / 2 : 0;
        int rw = plex_is_iptv() ? dw - 2 * dx : dw;
        int rh = plex_is_iptv() ? dh - 2 * dy : dh;
        for (int y = 0; y < rh; y++) {
            int sy = oy + (int)((long)y * sh / rh);
            const unsigned char *row = rgb + (size_t)sy * (size_t)w * 3;
            for (int x = 0; x < rw; x++) {
                const unsigned char *p = row + (size_t)(ox + (int)((long)x * sw / rw)) * 3;
                out[(size_t)(y + dy) * dw + x + dx] = (uint16_t)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
            }
        }
    }
    stbi_image_free(rgb);
    return out;
}

static struct poster *find_poster(const char *thumb, int w, int h) {
    if (!thumb[0]) return NULL;
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (cache[i].thumb[0] && cache[i].w == w && cache[i].h == h && !strcmp(cache[i].thumb, thumb)) {
            cache[i].stamp = ++clock_stamp;
            return &cache[i];
        }
    return NULL;
}

/* 1 = a new picture arrived */
static int load_poster(const char *thumb, int w, int h) {
    if (!thumb[0] || find_poster(thumb, w, h)) return 0;
    int slot = 0;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (!cache[i].thumb[0]) { slot = i; break; }
        if (cache[i].stamp < cache[slot].stamp) slot = i;
    }
    struct poster *p = &cache[slot];
    free(p->px);
    memset(p, 0, sizeof(*p));
    snprintf(p->thumb, sizeof(p->thumb), "%s", thumb);
    p->w = w;
    p->h = h;
    p->stamp = ++clock_stamp;
    char file[200];
    if (plex_image(thumb, w, h, file, sizeof(file)) == 0) p->px = decode(file, w, h);
    p->failed = p->px == NULL;
    return 1;
}

void ui_reset_cache(void) {
    for (int i = 0; i < CACHE_SLOTS; i++) free(cache[i].px);
    memset(cache, 0, sizeof(cache));
}

/* ---------------------------------------------------------------------- text */

static int utf8_len(const char *s) {
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xc0) != 0x80) n++;
    return n;
}

/* byte offset of the n-th character */
static int utf8_offset(const char *s, int chars) {
    int i = 0;
    while (s[i] && chars > 0) {
        i++;
        while (s[i] && ((unsigned char)s[i] & 0xc0) == 0x80) i++;
        chars--;
    }
    return i;
}

static void text_fit(struct osd *d, int x, int y, const char *text, int scale, int max_chars) {
    if (utf8_len(text) <= max_chars) {
        osd_text(d, x, y, text, scale, max_chars);
        return;
    }
    char tmp[256];
    int cut = utf8_offset(text, max_chars - 2);
    if (cut > (int)sizeof(tmp) - 4) cut = (int)sizeof(tmp) - 4;
    memcpy(tmp, text, (size_t)cut);
    memcpy(tmp + cut, "..", 3);
    osd_text(d, x, y, tmp, scale, max_chars);
}

/* word wrap; returns the y after the last line */
static int text_wrap(struct osd *d, int x, int y, const char *text, int scale, int cols, int max_lines) {
    int line_h = 16 * scale + 6 * scale;
    const char *p = text;
    for (int line = 0; *p && line < max_lines; line++) {
        while (*p == ' ') p++;
        int len = utf8_len(p);
        int take = len <= cols ? len : cols;
        int bytes = utf8_offset(p, take);
        if (take < len) {
            int space = -1;
            for (int i = bytes; i > 0; i--) if (p[i] == ' ') { space = i; break; }
            if (space > bytes / 2) bytes = space;
        }
        char tmp[512];
        if (bytes > (int)sizeof(tmp) - 4) bytes = (int)sizeof(tmp) - 4;
        memcpy(tmp, p, (size_t)bytes);
        tmp[bytes] = '\0';
        if (line == max_lines - 1 && p[bytes]) {
            int cut = utf8_offset(tmp, cols - 3);
            memcpy(tmp + cut, "...", 4);
        }
        osd_text(d, x, y, tmp, scale, cols + 1);
        y += line_h;
        p += bytes;
    }
    return y;
}

/* -------------------------------------------------------------------- browser */

struct ui_level *ui_top(struct ui_state *s) { return &s->levels[s->depth]; }

static void placeholder(struct osd *d, int x, int y, int w, int h, const char *title, int seed) {
    osd_box(d, x, y, w, h, 40 + (seed * 53) % 70, 40 + (seed * 97) % 70, 50 + (seed * 31) % 80);
    char first[8] = "";
    int n = utf8_offset(title, 1);
    if (n > 0 && n < (int)sizeof(first)) { memcpy(first, title, (size_t)n); first[n] = '\0'; }
    osd_text(d, x + w / 2 - 16, y + h / 2 - 32, first, 4, 2);
}

static void draw_card(struct osd *d, const struct plex_item *it, int x, int y, int selected, int seed) {
    int w = UI_POSTER_W, h = UI_POSTER_H;
    if (selected) osd_box(d, x - 6, y - 6, w + 12, h + 12 + 58, 235, 160, 0);
    struct poster *p = find_poster(it->thumb, w, h);
    if (p && p->px) osd_blit_565(d, x, y, w, h, p->px, w, h);
    else placeholder(d, x, y, w, h, it->title, seed);

    if (it->duration_ms > 0 && it->offset_ms > 0) {
        int bar = (int)((int64_t)w * it->offset_ms / it->duration_ms);
        osd_box(d, x, y + h - 8, w, 8, 30, 30, 30);
        osd_box(d, x, y + h - 8, bar, 8, 235, 160, 0);
    } else if (it->viewed || (it->leaves && it->viewed_leaves >= it->leaves)) {
        osd_box(d, x + w - 34, y + 6, 28, 28, 235, 160, 0);
        osd_text(d, x + w - 24, y + 12, "v", 1, 1);
    } else if (it->leaves && it->viewed_leaves < it->leaves && it->kind != PK_EPISODE) {
        char n[12];
        snprintf(n, sizeof(n), "%d", it->leaves - it->viewed_leaves);
        int bw = 8 * (int)strlen(n) + 16;
        osd_box(d, x + w - bw - 6, y + 6, bw, 30, 235, 160, 0);
        osd_text(d, x + w - bw + 2, y + 13, n, 1, 6);
    }
    osd_box(d, x, y + h, w, 58, selected ? 60 : 24, selected ? 60 : 26, selected ? 66 : 32);
    text_fit(d, x + 8, y + h + 6, it->title, 1, (w - 16) / 8);
    text_fit(d, x + 8, y + h + 30, it->sub, 1, (w - 16) / 8);
}

void ui_draw_browser(struct osd *d, struct ui_state *s) {
    osd_box(d, 0, 0, d->width, d->height, 10, 10, 14);
    /* tabs */
    osd_box(d, 0, 0, d->width, 84, 22, 24, 30);
    osd_text(d, 40, 18, ui_brand, 3, 8);
    int x = 60 + (int)strlen(ui_brand) * 24 + 40;
    for (int i = 0; i < s->tab_count; i++) {
        int w = utf8_len(s->tabs[i].title) * 16 + 40;
        int active = i == s->tab;
        if (active) {
            int hot = s->focus == FOCUS_TABS;
            osd_box(d, x, 16, w, 52, hot ? 235 : 70, hot ? 160 : 72, hot ? 0 : 80);
        }
        osd_text(d, x + 20, 26, s->tabs[i].title, 2, 40);
        x += w + 12;
    }

    struct ui_level *lv = ui_top(s);
    int y0 = 110;
    if (s->depth > 0) {
        char crumb[256] = "";
        for (int i = 1; i <= s->depth; i++) {
            size_t n = strlen(crumb);
            snprintf(crumb + n, sizeof(crumb) - n, "%s%s", i > 1 ? " > " : "", s->levels[i].title);
        }
        text_fit(d, 120, 96, crumb, 1, 200);
        y0 = 132;
    }

    if (s->message) {
        osd_text(d, 120, 400, s->message, 2, 100);
    } else if (!strcmp(s->tabs[s->tab].path, "@settings")) {
        osd_text(d, 120, 180, "НАСТРОЙКИ PLEX", 3, 100);
        osd_text(d, 120, 260, plex_option("SKIP_INTRO")
                 ? "Автопропуск заставок: ВКЛЮЧЕН"
                 : "Автопропуск заставок: ВЫКЛЮЧЕН", 2, 100);
        osd_text(d, 120, 330, "Нажмите OK, чтобы переключить", 1, 70);
    } else if (lv->list.count == 0) {
        const char *empty = plex_is_xtorr() && s->depth > 0 ? "Подходящих раздач пока нет." : "Nothing here";
        osd_text(d, 120, 400, empty, 2, 55);
    } else {
        int page = lv->cursor / UI_PER_PAGE;
        int gap_x = (d->width - 240 - UI_COLS * UI_POSTER_W) / (UI_COLS - 1);
        for (int i = 0; i < UI_PER_PAGE; i++) {
            int idx = page * UI_PER_PAGE + i;
            if (idx >= lv->list.count) break;
            int cx = 120 + (i % UI_COLS) * (UI_POSTER_W + gap_x);
            int cy = y0 + (i / UI_COLS) * (UI_POSTER_H + 58 + (UI_ROWS > 2 ? 8 : 28));
            draw_card(d, &lv->list.items[idx], cx, cy, s->focus == FOCUS_GRID && idx == lv->cursor, idx);
        }
    }

    /* footer: what is selected, position, keys */
    osd_box(d, 0, d->height - 62, d->width, 62, 22, 24, 30);
    char line[300];
    if (s->focus == FOCUS_GRID && lv->list.count > 0) {
        const struct plex_item *it = &lv->list.items[lv->cursor];
        snprintf(line, sizeof(line), "%s  %s", it->title, it->sub);
        text_fit(d, 40, d->height - 56, line, 1, 200);
        int total = lv->list.total > 0 ? lv->list.total : lv->list.count;
        snprintf(line, sizeof(line), "%d / %d", lv->cursor + 1, total);
        osd_text(d, d->width - 40 - (int)strlen(line) * 8, d->height - 56, line, 1, 16);
        osd_text(d, 40, d->height - 30, "+/- move   ALT open   2x ALT back   hold X 2 s: start   hold ALT 2 s: exit", 1, 80);
    } else {
        osd_text(d, 40, d->height - 40, "+/- switch tab   ALT enter   2x ALT close   hold X 2 s: start   hold ALT 2 s: exit", 1, 80);
    }
}

/* decodes a poster already in the disk cache into the memory cache */
static int adopt_poster(const char *thumb, const char *file, int w, int h) {
    if (!thumb[0] || find_poster(thumb, w, h)) return 0;
    int slot = 0;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (!cache[i].thumb[0]) { slot = i; break; }
        if (cache[i].stamp < cache[slot].stamp) slot = i;
    }
    struct poster *p = &cache[slot];
    free(p->px);
    memset(p, 0, sizeof(*p));
    snprintf(p->thumb, sizeof(p->thumb), "%s", thumb);
    p->w = w;
    p->h = h;
    p->stamp = ++clock_stamp;
    if (file[0]) p->px = decode(file, w, h);
    p->failed = p->px == NULL;
    return 1;
}

/* Posters come from a child process: it fetches the page (then the next one) into the
 * disk cache while the buttons stay live; the UI decodes whatever has arrived. */
static pid_t fetch_pid;
static char fetch_tag[200];

static void fetch_reap(void) {
    if (fetch_pid > 0 && waitpid(fetch_pid, NULL, WNOHANG) == fetch_pid) fetch_pid = 0;
}

void ui_posters_stop(void) {
    if (fetch_pid > 0) {
        kill(fetch_pid, SIGKILL);
        waitpid(fetch_pid, NULL, 0);
        fetch_pid = 0;
    }
    fetch_tag[0] = '\0';
}

static void fetch_start(struct ui_level *lv, int page) {
    char tag[200];
    snprintf(tag, sizeof(tag), "%s#%d", lv->list.path, page);
    fetch_reap();
    if (!strcmp(tag, fetch_tag) && fetch_pid > 0) return;      /* already on it */
    if (!strcmp(tag, fetch_tag)) return;                         /* done for this page */
    ui_posters_stop();
    snprintf(fetch_tag, sizeof(fetch_tag), "%s", tag);
    const char *thumbs[UI_PER_PAGE * 2];
    int n = 0;
    for (int p = page; p <= page + 1; p++)
        for (int i = 0; i < UI_PER_PAGE; i++) {
            int idx = p * UI_PER_PAGE + i;
            if (idx < lv->list.count && lv->list.items[idx].thumb[0]) thumbs[n++] = lv->list.items[idx].thumb;
        }
    if (!n) return;
    pid_t pid = fork();
    if (pid == 0) {
        jpegd_close();       /* the helper must see its pipe close when the UI goes */
        char files[UI_PER_PAGE][200];
        int first = n < UI_PER_PAGE ? n : UI_PER_PAGE;
        plex_images(thumbs, first, UI_POSTER_W, UI_POSTER_H, files);          /* this page */
        if (n > first) plex_images(thumbs + first, n - first, UI_POSTER_W, UI_POSTER_H, files);   /* next */
        _exit(0);
    }
    if (pid > 0) fetch_pid = pid;
}

int ui_load_posters(struct ui_state *s, int (*stop)(void)) {
    (void)stop;
    struct ui_level *lv = ui_top(s);
    if (s->message || lv->list.count == 0) return 0;
    int page = lv->cursor / UI_PER_PAGE, got = 0, missing = 0, boosted = 0;
    fetch_reap();
    for (int i = 0; i < UI_PER_PAGE; i++) {
        int idx = page * UI_PER_PAGE + i;
        if (idx >= lv->list.count) break;
        const char *t = lv->list.items[idx].thumb;
        if (!t[0] || find_poster(t, UI_POSTER_W, UI_POSTER_H)) continue;
        jpegd_start();
        char file[200];
        plex_image_path(t, UI_POSTER_W, UI_POSTER_H, file, sizeof(file));
        if (access(file, R_OK) == 0) {
            if (!boosted) { cpu_boost(1); boosted = 1; }
            got |= adopt_poster(t, file, UI_POSTER_W, UI_POSTER_H);
        } else if (fetch_pid <= 0 && fetch_tag[0] && !strncmp(fetch_tag, lv->list.path, strlen(lv->list.path))) {
            /* the fetcher finished and this one did not come: placeholder for good */
            char tag[200];
            snprintf(tag, sizeof(tag), "%s#%d", lv->list.path, page);
            if (!strcmp(tag, fetch_tag)) adopt_poster(t, "", UI_POSTER_W, UI_POSTER_H);
            else missing++;
        } else {
            missing++;
        }
    }
    if (boosted) cpu_boost(0);
    if (missing) fetch_start(lv, page);
    return got;
}

#define PAGE_LOAD 60

int ui_push(struct ui_state *s, const struct plex_item *it) {
    if (s->depth + 1 >= UI_MAX_DEPTH || !it->key[0]) return -1;
    struct ui_level *lv = &s->levels[s->depth + 1];
    plex_list_reset(&lv->list, it->key);
    lv->cursor = 0;
    snprintf(lv->title, sizeof(lv->title), "%s", it->title);
    if (plex_list_more(&lv->list, PAGE_LOAD) < 0) return -1;
    if (lv->list.count == 1 && lv->list.items[0].kind == PK_SEASON) {
        char key[96];
        snprintf(key, sizeof(key), "%s", lv->list.items[0].key);
        plex_list_reset(&lv->list, key);
        if (plex_list_more(&lv->list, PAGE_LOAD) < 0) return -1;
    }
    s->depth++;
    return 0;
}

void ui_pop(struct ui_state *s) {
    if (s->depth > 0) s->depth--;
}

int ui_switch_tab(struct ui_state *s, int tab) {
    if (tab < 0 || tab >= s->tab_count) return -1;
    /* keep the page we leave; a tab already loaded comes back without a request */
    plex_list_free(&s->tab_lists[s->tab]);
    s->tab_lists[s->tab] = s->levels[0].list;
    s->tab_cursor[s->tab] = s->levels[0].cursor;
    memset(&s->levels[0].list, 0, sizeof(s->levels[0].list));
    s->tab = tab;
    s->depth = 0;
    if (s->tab_lists[tab].items) {
        s->levels[0].list = s->tab_lists[tab];
        s->levels[0].cursor = s->tab_cursor[tab];
        memset(&s->tab_lists[tab], 0, sizeof(s->tab_lists[tab]));
        return 0;
    }
    return ui_open_tab(s, tab);
}

void ui_forget_tab(struct ui_state *s, int tab) {
    if (tab >= 0 && tab < UI_MAX_TABS) plex_list_free(&s->tab_lists[tab]);
}

int ui_open_tab(struct ui_state *s, int tab) {
    if (tab < 0 || tab >= s->tab_count) return -1;
    s->tab = tab;
    s->depth = 0;
    struct ui_level *lv = &s->levels[0];
    plex_list_reset(&lv->list, s->tabs[tab].path);
    lv->cursor = 0;
    snprintf(lv->title, sizeof(lv->title), "%s", s->tabs[tab].title);
    return plex_list_more(&lv->list, PAGE_LOAD) < 0 ? -1 : 0;
}

void ui_ensure_loaded(struct ui_state *s) {
    struct ui_level *lv = ui_top(s);
    int page_end = (lv->cursor / UI_PER_PAGE + 2) * UI_PER_PAGE;
    if (page_end > lv->list.count && (lv->list.total < 0 || lv->list.count < lv->list.total))
        plex_list_more(&lv->list, PAGE_LOAD);
}

/* -------------------------------------------------------------------- details */

static void clock_text(char *out, size_t size, int64_t ms) {
    int s = (int)(ms / 1000);
    if (s >= 3600) snprintf(out, size, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, size, "%d:%02d", s / 60, s % 60);
}

void ui_details_setup(struct ui_details *u) {
    u->buttons = 0;
    const struct plex_item *it = &u->info.item;
    int xtorr = plex_is_xtorr();
    int iptv = plex_is_iptv();
    int playable = !(iptv && it->rating_key[0] == 'p');
    if (!playable) {
        /* передача из программы: только описание, играть нечего */
    } else if (it->offset_ms > 0 && it->duration_ms > 0 && (!xtorr || it->offset_ms < it->duration_ms)) {
        char t[16];
        clock_text(t, sizeof(t), it->offset_ms);
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), xtorr ? "Продолжить %s" : "RESUME %s", t);
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "%s", xtorr ? "С начала" : "FROM START");
    } else {
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "%s", xtorr ? "Играть" : "PLAY");
    }
    if (u->info.audio_count > 1)
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "AUDIO: %.40s", u->info.audio[u->info.audio_sel < 0 ? 0 : u->info.audio_sel].label);
    if (u->info.sub_count > 0)
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "SUBS: %.40s", u->info.sub_sel >= 0 ? u->info.subs[u->info.sub_sel].label : "Off");
    if (iptv && it->rating_key[0] == 'c') {
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "%s",
                 u->info.favorite ? "★ Убрать из избранного" : "☆ В избранное");
        snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "ПРОГРАММА");
    }
    if (it->kind == PK_EPISODE && it->parent_key[0]) snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "EPISODES");
    snprintf(u->labels[u->buttons++], sizeof(u->labels[0]), "%s", xtorr ? "Назад" : "BACK");
    if (u->button >= u->buttons) u->button = 0;
}

int ui_load_details_poster(struct ui_details *u) {
    if (u->info.item.thumb[0] && !find_poster(u->info.item.thumb, BIG_W, BIG_H)) jpegd_start();
    cpu_boost(1);
    int got = load_poster(u->info.item.thumb, BIG_W, BIG_H);
    cpu_boost(0);
    return got;
}

void ui_draw_details(struct osd *d, struct ui_details *u) {
    osd_box(d, 0, 0, d->width, d->height, 10, 10, 14);
    int px = 120, py = 120;
    struct poster *p = find_poster(u->info.item.thumb, BIG_W, BIG_H);
    if (p && p->px) osd_blit_565(d, px, py, BIG_W, BIG_H, p->px, BIG_W, BIG_H);
    else placeholder(d, px, py, BIG_W, BIG_H, u->info.heading, 7);

    int x = px + BIG_W + 70, cols = (d->width - x - 100) / 16;
    int y = text_wrap(d, x, py, u->info.heading, 2, cols, 2);
    y += 10;
    y = text_wrap(d, x, y, u->info.info, 1, (d->width - x - 100) / 8, 2);
    const struct plex_item *it = &u->info.item;
    if (it->offset_ms > 0 && it->duration_ms > 0) {
        int w = 600, bar = (int)((int64_t)w * it->offset_ms / it->duration_ms);
        osd_box(d, x, y + 8, w, 10, 50, 50, 50);
        osd_box(d, x, y + 8, bar, 10, 235, 160, 0);
        y += 34;
    }
    y += 16;
    y = text_wrap(d, x, y, u->info.summary, 1, 100, 14);
    if (u->info.attribution[0])
        text_fit(d, x, y + 12, u->info.attribution, 1, 100);

    int rows = 1, rx = x;
    for (int i = 0; i < u->buttons; i++) {
        int w = utf8_len(u->labels[i]) * 16 + 48;
        if (rx + w > d->width - 60 && rx > x) { rows++; rx = x; }
        rx += w + 24;
    }
    int bx = x, by = py + BIG_H - 64 - (rows - 1) * 84;
    for (int i = 0; i < u->buttons; i++) {
        int w = utf8_len(u->labels[i]) * 16 + 48;
        if (bx + w > d->width - 60 && bx > x) { bx = x; by += 84; }
        int sel = i == u->button;
        osd_box(d, bx, by, w, 64, sel ? 235 : 44, sel ? 160 : 46, sel ? 0 : 56);
        osd_text(d, bx + 24, by + 16, u->labels[i], 2, 30);
        bx += w + 24;
    }
    osd_box(d, 0, d->height - 62, d->width, 62, 22, 24, 30);
    osd_text(d, 40, d->height - 40, "+/- choose   ALT select   2x ALT back   hold X 2 s: start   hold ALT 2 s: exit", 1, 80);
}

void ui_draw_login(struct osd *d, const char *code, const char *qr_file, const char *status) {
    static char qr_loaded[200];
    static uint16_t *qr;
    const int qs = 420;
    if (qr_file && strcmp(qr_file, qr_loaded)) {
        free(qr);
        qr = decode(qr_file, qs, qs);
        snprintf(qr_loaded, sizeof(qr_loaded), "%s", qr_file);
    } else if (!qr_file && qr) {
        free(qr);
        qr = NULL;
        qr_loaded[0] = '\0';
    }
    osd_box(d, 0, 0, d->width, d->height, 10, 10, 14);
    osd_box(d, 0, 0, d->width, 84, 22, 24, 30);
    osd_text(d, 40, 18, ui_brand, 3, 8);
    osd_text(d, 160, 170, ui_login_title, 3, 40);
    osd_text(d, 160, 260, "1. On your phone or computer open", 2, 60);
    osd_box(d, 160, 310, (int)strlen(ui_login_site) * 24 + 48, 76, 235, 160, 0);
    osd_text(d, 184, 322, ui_login_site, 3, 30);
    osd_text(d, 160, 420, "2. Sign in and enter this code:", 2, 60);
    osd_box(d, 160, 476, 1000, 200, 30, 32, 40);
    if (code && code[0]) osd_text(d, 200, 512, code, strlen(code) > 6 ? 6 : 8, 16);
    else osd_text(d, 200, 560, "...", 4, 8);
    osd_text(d, 160, 710, "The glasses continue on their own once the code is accepted.", 2, 80);
    if (status && status[0]) osd_text(d, 160, 760, status, 2, 90);
    if (qr) {
        osd_box(d, 1300 - 10, 230 - 10, qs + 20, qs + 20, 255, 255, 255);
        osd_blit_565(d, 1300, 230, qs, qs, qr, qs, qs);
        osd_text(d, 1300, 230 + qs + 24, "or scan with the phone", 2, 30);
    }
    osd_box(d, 0, d->height - 62, d->width, 62, 22, 24, 30);
    osd_text(d, 40, d->height - 40, "ALT new code   2x ALT or hold ALT 2 s: close", 1, 60);
}

void ui_draw_message(struct osd *d, const char *title, const char *lines) {
    osd_box(d, 0, 0, d->width, d->height, 10, 10, 14);
    osd_box(d, 0, 0, d->width, 84, 22, 24, 30);
    osd_text(d, 40, 18, ui_brand, 3, 8);
    osd_text(d, 160, 300, title, 3, 40);
    int y = 380;
    const char *p = lines;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        int n = nl ? (int)(nl - p) : (int)strlen(p);
        char tmp[200];
        if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
        memcpy(tmp, p, (size_t)n);
        tmp[n] = '\0';
        osd_text(d, 160, y, tmp, 2, 100);
        y += 44;
        p = nl ? nl + 1 : NULL;
    }
    osd_box(d, 0, d->height - 62, d->width, 62, 22, 24, 30);
    osd_text(d, 40, d->height - 40, "ALT retry   2x ALT or hold ALT 2 s: close", 1, 60);
}

void ui_draw_playing(struct osd *d, const char *title) {
    osd_box(d, 0, 0, d->width, d->height, 0, 0, 0);
    osd_text(d, 160, 460, plex_is_xtorr() ? "Ждите, идёт подключение" : "Starting...", 2, 40);
    text_fit(d, 160, 520, title, 2, 100);
    if (plex_is_xtorr())
        osd_text(d, 160, 600, "2 нажатия ALT или X: отмена   ·   удержать ALT 2 с: выход", 2, 90);
}
