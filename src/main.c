/* xreal_plex: a Plex client for the XREAL One Pro, driven by the temple buttons.
 *
 *   +  next        -  previous        ALT (or the centre key)  open / select
 *   2x ALT  back (from the tab bar: close)
 *
 * The launcher starts it as an app (packages/plex/app.conf) and gets the display
 * back when it exits. Playback runs xreal_miniplay on a Plex HLS stream (H.264 <= 1080p,
 * AAC stereo), reports the position to Plex every 10 s and on exit (resume points,
 * "watched" marks), then returns to the same page. */

#include "keys.h"
#include "osd.h"
#include "plex.h"
#include "ui.h"

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PLAYER_BIN "/usrdata/opt/packages/player/xreal_miniplay"
#define PLAYER_LOG "/usrdata/opt/var/log/plex-player.log"
#define DOUBLE_TAP_MS 400
#define IDLE_EXIT_MS (10 * 60 * 1000)

/* the player's status record on --status-fd (xreal-one-pro-player xreal_stream_io.h) */
struct player_status {
    int64_t position_ms, duration_ms;
    int32_t phase, volume, width, height;
    int32_t seekable, reserved;
};
enum { PHASE_STARTING = 0, PHASE_PLAYING, PHASE_PAUSED, PHASE_ENDED, PHASE_STOPPED, PHASE_ERROR };

enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK, EV_IDLE };

static struct osd display;
static int kfd = -1;
static int alt_taps;
static int64_t alt_deadline, last_key;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int key_waiting(void) {
    struct pollfd p = {.fd = kfd, .events = POLLIN};
    return alt_taps > 0 || poll(&p, 1, 0) > 0;
}

/* next button event; waits at most timeout_ms (EV_NONE on timeout) */
static int next_event(int timeout_ms) {
    int64_t until = now_ms() + timeout_ms;
    for (;;) {
        int64_t now = now_ms();
        if (alt_taps && now >= alt_deadline) {
            int taps = alt_taps;
            alt_taps = 0;
            return taps >= 2 ? EV_BACK : EV_OK;
        }
        if (now - last_key > IDLE_EXIT_MS) return EV_IDLE;
        int wait = (int)(until - now);
        if (alt_taps) {
            int left = (int)(alt_deadline - now);
            if (left < wait) wait = left;
        }
        if (wait < 0) wait = 0;
        struct pollfd p = {.fd = kfd, .events = POLLIN};
        if (poll(&p, 1, wait) > 0) {
            struct input_event ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY || ev.value != 1) continue;
                last_key = now_ms();
                if (ev.code == KEY_CODE_UP) return EV_NEXT;
                if (ev.code == KEY_CODE_DOWN) return EV_PREV;
                if (ev.code == KEY_CODE_MODE) return EV_OK;
                if (ev.code == KEY_CODE_ALT) {
                    alt_taps++;
                    alt_deadline = now_ms() + DOUBLE_TAP_MS;
                }
            }
            continue;
        }
        if (now_ms() >= until && !alt_taps) return EV_NONE;
    }
}

static int screen_open(void) {
    if (osd_open(&display, 1) != 0) return -1;
    keys_grab(kfd);
    return 0;
}

static void screen_close(void) {
    keys_ungrab(kfd);
    osd_close(&display);
}

/* ------------------------------------------------------------------ playback */

static void play(struct ui_details *u, int64_t start_ms) {
    const struct plex_item *it = &u->info.item;
    char session[33], url[3072];
    plex_new_session(session);
    plex_stream_url(url, sizeof(url), it->rating_key, session);
    plex_log("play %s from %lld ms, session %s", it->rating_key, (long long)start_ms, session);

    ui_draw_playing(&display, u->info.heading);
    osd_present(&display);
    screen_close();

    int fds[2];
    if (pipe(fds) != 0) fds[0] = fds[1] = -1;
    if (fds[1] >= 0) fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
    pid_t pid = fork();
    if (pid == 0) {
        int log = open(PLAYER_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log >= 0) { dup2(log, 1); dup2(log, 2); }
        if (fds[0] >= 0) close(fds[0]);
        setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
        char start[24], status[16];
        snprintf(start, sizeof(start), "%lld", (long long)start_ms);
        snprintf(status, sizeof(status), "%d", fds[1]);
        if (fds[1] >= 0)
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, "--status-fd", status, url, (char *)NULL);
        execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, url, (char *)NULL);
        _exit(127);
    }
    if (fds[1] >= 0) close(fds[1]);

    struct player_status st = {.position_ms = start_ms, .duration_ms = it->duration_ms};
    int64_t last_report = 0;
    int last_phase = -1, status = 0;
    if (pid > 0) {
        for (;;) {
            if (fds[0] >= 0) {
                struct pollfd p = {.fd = fds[0], .events = POLLIN};
                if (poll(&p, 1, 1000) > 0) {
                    struct player_status s;
                    ssize_t n = read(fds[0], &s, sizeof(s));
                    if (n == (ssize_t)sizeof(s) && s.phase >= 0) {
                        if (s.position_ms > 0) st.position_ms = s.position_ms;
                        if (s.duration_ms > 0) st.duration_ms = s.duration_ms;
                        st.phase = s.phase;
                    } else if (n == 0) {
                        close(fds[0]);
                        fds[0] = -1;
                    }
                }
            } else {
                usleep(500000);
            }
            if (waitpid(pid, &status, WNOHANG) == pid) break;
            int64_t now = now_ms();
            int phase = st.phase == PHASE_PAUSED ? PHASE_PAUSED : PHASE_PLAYING;
            if (st.position_ms > 0 && (now - last_report > 10000 || phase != last_phase)) {
                plex_timeline(it->rating_key, phase == PHASE_PAUSED ? "paused" : "playing",
                              st.position_ms, st.duration_ms, session);
                last_report = now;
                last_phase = phase;
            }
        }
    }
    if (fds[0] >= 0) close(fds[0]);
    plex_log("player done: exit %d, position %lld / %lld", WIFEXITED(status) ? WEXITSTATUS(status) : -1,
             (long long)st.position_ms, (long long)st.duration_ms);
    if (st.position_ms > 0) plex_timeline(it->rating_key, "stopped", st.position_ms, st.duration_ms, session);
    plex_stop(session);
    screen_open();
}

/* ------------------------------------------------------------------- screens */

/* 0 = back, 1 = something was played (lists may have changed) */
static int details_screen(const struct plex_item *it) {
    static struct ui_details u;
    memset(&u, 0, sizeof(u));
    ui_draw_playing(&display, it->title);
    osd_present(&display);
    if (plex_details(it->rating_key, &u.info) != 0) return 0;
    ui_details_setup(&u);
    int played = 0, dirty = 1;
    for (;;) {
        if (dirty) {
            ui_draw_details(&display, &u);
            osd_present(&display);
            if (!key_waiting() && ui_load_details_poster(&u)) {
                ui_draw_details(&display, &u);
                osd_present(&display);
            }
            dirty = 0;
        }
        int ev = next_event(1000);
        if (ev == EV_NONE) continue;
        if (ev == EV_BACK || ev == EV_IDLE) return played;
        if (ev == EV_NEXT) u.button = (u.button + 1) % u.buttons;
        else if (ev == EV_PREV) u.button = (u.button + u.buttons - 1) % u.buttons;
        else if (ev == EV_OK) {
            const char *label = u.labels[u.button];
            if (!strcmp(label, "BACK")) return played;
            int64_t start = !strncmp(label, "RESUME", 6) ? u.info.item.offset_ms : 0;
            play(&u, start);
            played = 1;
            /* fresh resume point and buttons */
            char rk[16];
            snprintf(rk, sizeof(rk), "%s", u.info.item.rating_key);
            plex_details(rk, &u.info);
            u.button = 0;
            ui_details_setup(&u);
        }
        dirty = 1;
    }
}

static void reload_top(struct ui_state *s) {
    struct ui_level *lv = ui_top(s);
    int cursor = lv->cursor;
    char path[160];
    snprintf(path, sizeof(path), "%s", lv->list.path);
    plex_list_reset(&lv->list, path);
    while (plex_list_more(&lv->list, 60) > 0 && lv->list.count <= cursor) {}
    lv->cursor = cursor < lv->list.count ? cursor : (lv->list.count ? lv->list.count - 1 : 0);
}

static int message_screen(const char *title, const char *lines) {
    for (;;) {
        ui_draw_message(&display, title, lines);
        osd_present(&display);
        int ev = next_event(60000);
        if (ev == EV_OK) return 1;
        if (ev == EV_BACK || ev == EV_IDLE) return 0;
    }
}

/* code for plex.tv/link on the screen until it is accepted; 1 = signed in */
static int login_screen(void) {
    for (;;) {
        char code[16] = "", qr[200] = "";
        long id = 0;
        ui_draw_login(&display, "", NULL, "Asking plex.tv for a code...");
        osd_present(&display);
        if (plex_pin_create(code, sizeof(code), &id) != 0) {
            if (!message_screen("No connection to plex.tv",
                                "The glasses need internet through the phone (USB).\n"
                                "ALT tries again."))
                return 0;
            continue;
        }
        int have_qr = plex_pin_qr(code, qr, sizeof(qr)) == 0;
        ui_draw_login(&display, code, have_qr ? qr : NULL, "");
        osd_present(&display);
        int64_t expires = now_ms() + 14 * 60 * 1000, next_check = now_ms() + 2000;
        for (;;) {
            int ev = next_event(500);
            if (ev == EV_BACK || ev == EV_IDLE) return 0;
            if (ev == EV_OK || now_ms() > expires) break;   /* new code */
            if (now_ms() < next_check) continue;
            next_check = now_ms() + 2000;
            int state = plex_pin_check(id);
            if (state < 0) break;
            if (state == 1) {
                ui_draw_login(&display, code, have_qr ? qr : NULL, "Signed in. Looking for your server...");
                osd_present(&display);
                if (plex_discover() == 0) return 1;
                if (!message_screen("Signed in, but no Plex server found",
                                    "This Plex account has no server of its own.\nALT tries again."))
                    return 0;
                return 1;
            }
        }
    }
}

static void browser(void) {
    static struct ui_state s;
    for (;;) {
        int have = plex_init() == 0;
        if (!have && plex_has_token() && plex_discover() == 0) have = 1;   /* token without addresses */
        if (!have) {
            if (!login_screen()) return;
            continue;
        }
        ui_draw_message(&display, "Connecting...", "");
        osd_present(&display);
        if (plex_connect() == 0 && (s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS)) > 0) break;
        /* the server may have new addresses: ask plex.tv again before giving up */
        if (plex_discover() == 0 && plex_connect() == 0 && (s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS)) > 0) break;
        if (!message_screen("Plex server not reachable",
                            "The glasses reach the server through the phone's internet.\n"
                            "At home the phone should be on the home Wi-Fi;\n"
                            "outside, Plex remote access must be on.\n"
                            "ALT tries again."))
            return;
    }

    /* start on Continue when it has something, otherwise on the first library */
    s.focus = FOCUS_GRID;
    if (ui_open_tab(&s, 0) != 0 || s.levels[0].list.count == 0) {
        if (s.tab_count > 1) ui_open_tab(&s, 1);
        s.focus = FOCUS_TABS;
    }

    int dirty = 1;
    for (;;) {
        if (dirty) {
            ui_draw_browser(&display, &s);
            osd_present(&display);
            /* posters arrive one by one; a key press interrupts */
            while (!key_waiting() && ui_load_posters(&s, key_waiting)) {
                ui_draw_browser(&display, &s);
                osd_present(&display);
            }
            dirty = 0;
        }
        int ev = next_event(1000);
        if (ev == EV_NONE) continue;
        if (ev == EV_IDLE) return;
        dirty = 1;
        struct ui_level *lv = ui_top(&s);

        if (s.focus == FOCUS_TABS) {
            if (ev == EV_BACK) return;
            if (ev == EV_NEXT || ev == EV_PREV) {
                int tab = (s.tab + (ev == EV_NEXT ? 1 : s.tab_count - 1)) % s.tab_count;
                s.message = "Loading...";
                s.tab = tab;
                ui_draw_browser(&display, &s);
                osd_present(&display);
                s.message = ui_open_tab(&s, tab) == 0 ? NULL : "Cannot load this library";
            } else if (ev == EV_OK && lv->list.count > 0) {
                s.focus = FOCUS_GRID;
            }
            continue;
        }

        if (ev == EV_BACK) {
            if (s.depth > 0) ui_pop(&s);
            else s.focus = FOCUS_TABS;
        } else if (ev == EV_NEXT) {
            if (lv->cursor + 1 < lv->list.count) lv->cursor++;
            ui_ensure_loaded(&s);
        } else if (ev == EV_PREV) {
            if (lv->cursor > 0) lv->cursor--;
            else if (s.depth == 0) s.focus = FOCUS_TABS;
        } else if (ev == EV_OK && lv->list.count > 0) {
            struct plex_item it = lv->list.items[lv->cursor];
            if (it.kind == PK_MOVIE || it.kind == PK_EPISODE || it.kind == PK_OTHER) {
                if (details_screen(&it)) {
                    reload_top(&s);
                    if (s.tab == 0 && s.depth == 0 && s.levels[0].list.count == 0) s.focus = FOCUS_TABS;
                }
            } else {
                s.message = "Loading...";
                ui_draw_browser(&display, &s);
                osd_present(&display);
                s.message = NULL;
                if (ui_push(&s, &it) != 0) {
                    s.message = "Cannot open";
                    ui_draw_browser(&display, &s);
                    osd_present(&display);
                    s.message = NULL;
                    sleep(1);
                }
            }
        }
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    kfd = keys_open();
    if (kfd < 0) {
        puts("xreal_plex: cannot open the buttons");
        return 1;
    }
    if (screen_open() != 0) {
        puts("xreal_plex: cannot open the display");
        return 1;
    }
    last_key = now_ms();
    plex_log("start");
    browser();
    plex_log("exit");
    screen_close();
    close(kfd);
    ui_reset_cache();
    return 0;
}
