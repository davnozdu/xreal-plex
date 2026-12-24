/* xreal_plex: a Plex client for the XREAL One Pro, driven by the temple buttons.
 *
 *   +  next        -  previous        ALT (or the centre key)  open / select
 *   2x ALT  back (from the tab bar: close)
 *
 * The launcher starts it as an app (packages/plex/app.conf) and gets the display
 * back when it exits. Playback runs xreal_miniplay on a Plex HLS stream (H.264 <= 1080p,
 * AAC stereo), reports the position to Plex every 60 s and on pause/seek/exit (resume points,
 * "watched" marks), then returns to the same page. */

#include "kbd.h"
#include "keys.h"
#include "osd.h"
#include "plex.h"
#include "ui.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PLAYER_BIN "/usrdata/opt/packages/player/xreal_miniplay"
#define PLAYER_LOG PLEX_CACHE "/player.log"
#define POSITION_SYNC_MS 60000
#define DOUBLE_TAP_MS 400
#define IDLE_EXIT_MS (10 * 60 * 1000)

/* the player's status record on --status-fd (xreal-one-pro-player xreal_stream_io.h) */
struct player_status {
    int64_t position_ms, duration_ms;
    int32_t phase, volume, width, height;
    int32_t seekable, reserved;
};
enum { PHASE_STARTING = 0, PHASE_PLAYING, PHASE_PAUSED, PHASE_ENDED, PHASE_STOPPED, PHASE_ERROR };

enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK, EV_IDLE, EV_HOME };

static struct osd display;
static int kfd = -1;
static int rcfd = -1;

#define RC_LOCAL_PORT 8770
#define RC_MAGIC      0x58524331u /* "XRC1" */

struct rc_packet {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

static int rc_udp_open(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RC_LOCAL_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
static int alt_taps, quit_all, go_home;
static int torrent_connecting, connect_x_taps;
static int64_t connect_x_deadline;
static int64_t alt_deadline, last_key, alt_down_at, mode_down_at;
#define HOLD_EXIT_MS 2000   /* ALT held this long closes the app from any page */
#define TAP_MAX_MS 700

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* presses read ahead by key_waiting(); releases and SYN are dropped there */
static int pending[16], pending_count;

static void handle_key_event(uint16_t code, int32_t value) {
    if (code == KEY_CODE_ALT) {
        /* a tap counts on release, so a long hold is never also a tap */
        if (value == 1) {
            alt_down_at = now_ms();
        } else if (value == 0 && alt_down_at) {
            if (now_ms() - alt_down_at < TAP_MAX_MS) {
                alt_taps++;
                alt_deadline = now_ms() + DOUBLE_TAP_MS;
            }
            alt_down_at = 0;
        }
        last_key = now_ms();
        return;
    }
    if (code == KEY_CODE_MODE) {
        /* centre key (X): a tap is OK on release, a 2 s hold goes to the portal's start */
        if (value == 1) {
            mode_down_at = now_ms();
        } else if (value == 0 && mode_down_at) {
            int64_t now = now_ms();
            if (now - mode_down_at < TAP_MAX_MS) {
                if (torrent_connecting) {
                    connect_x_taps = now <= connect_x_deadline ? connect_x_taps + 1 : 1;
                    connect_x_deadline = now + DOUBLE_TAP_MS;
                } else if (pending_count < 16) {
                    pending[pending_count++] = EV_OK;
                }
            }
            mode_down_at = 0;
        }
        last_key = now_ms();
        return;
    }
    if (value != 1) return;
    last_key = now_ms();
    int e = code == KEY_CODE_UP ? EV_NEXT : code == KEY_CODE_DOWN ? EV_PREV : code == KEY_CODE_MODE ? EV_OK : EV_NONE;
    if (e != EV_NONE && pending_count < 16) pending[pending_count++] = e;
}

static void pump_keys(void) {
    struct input_event ev;
    while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY) continue;
        handle_key_event(ev.code, ev.value);
    }
    if (rcfd >= 0) {
        struct rc_packet pkt;
        while (recv(rcfd, &pkt, sizeof(pkt), 0) == (ssize_t)sizeof(pkt)) {
            if (ntohl(pkt.magic) != RC_MAGIC) continue;
            handle_key_event(ntohs(pkt.code), (int32_t)ntohs(pkt.value));
        }
    }
}

/* a real press is waiting (not a release) */
static int key_waiting(void) {
    pump_keys();
    return pending_count > 0 || alt_taps > 0;
}

/* next button event; waits at most timeout_ms (EV_NONE on timeout) */
static int next_event(int timeout_ms) {
    int64_t until = now_ms() + timeout_ms;
    for (;;) {
        pump_keys();
        if (alt_down_at && now_ms() - alt_down_at >= HOLD_EXIT_MS) {
            plex_log("ALT held: exit");
            quit_all = 1;
            alt_down_at = 0;
            alt_taps = 0;
        }
        if (quit_all) return EV_IDLE;   /* every page treats it as "leave" */
        if (mode_down_at && now_ms() - mode_down_at >= HOLD_EXIT_MS) {
            plex_log("X held: portal start");
            mode_down_at = 0;
            go_home = 1;
        }
        if (go_home) return EV_HOME;
        if (pending_count > 0) {
            int e = pending[0];
            memmove(pending, pending + 1, (size_t)--pending_count * sizeof(pending[0]));
            return e;
        }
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
        if (alt_down_at) {
            int left = (int)(alt_down_at + HOLD_EXIT_MS - now);
            if (left < wait) wait = left;
        }
        if (mode_down_at) {
            int left = (int)(mode_down_at + HOLD_EXIT_MS - now);
            if (left < wait) wait = left;
        }
        if (wait < 0) wait = 0;
        struct pollfd pfds[2];
        pfds[0] = (struct pollfd){.fd = kfd, .events = POLLIN};
        int nfds = 1;
        if (rcfd >= 0) pfds[nfds++] = (struct pollfd){.fd = rcfd, .events = POLLIN};
        int ready = poll(pfds, (nfds_t)nfds, wait);
        if (ready > 0 && ((pfds[0].revents & POLLIN) || (nfds > 1 && (pfds[1].revents & POLLIN)))) continue;
        if (ready > 0) usleep(50000);   /* POLLERR/HUP on event0: never spin on it */
        if (now_ms() >= until) return EV_NONE;
    }
}

static int screen_open(void) {
    /* buttons first, then the layers; after a film the player may still be letting go */
    for (int i = 0; i < 20; i++) {
        if (keys_grab(kfd) == 0) break;
        if (i == 19) { plex_log("buttons stay busy"); return -1; }
        usleep(100000);
    }
    for (int i = 0; i < 10; i++) {
        if (osd_open(&display, 1) == 0) {
            if (rcfd < 0) rcfd = rc_udp_open();
            kbd_rc_fd = rcfd;   /* the keyboard reads the remote through our socket */
            return 0;
        }
        usleep(200000);
    }
    plex_log("display does not open");
    keys_ungrab(kfd);
    return -1;
}

static void screen_close(void) {
    if (rcfd >= 0) { close(rcfd); rcfd = -1; }
    kbd_rc_fd = -1;
    keys_ungrab(kfd);
    osd_close(&display);
}

/* ------------------------------------------------------------------ playback */

#define SESSION_FILE PLEX_CACHE "/session"
static const char *pid_file = "/tmp/xreal_plex.pid";
#define PID_FILE pid_file

/* only one video at a time: any other xreal_miniplay is asked to stop, then killed */
static int find_players(pid_t *out, int max) {
    int n = 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 0 || pid == getpid()) continue;
        char path[64], comm[64] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof(comm), f) && !strncmp(comm, "xreal_miniplay", 14)) out[n++] = pid;
        fclose(f);
    }
    closedir(d);
    return n;
}

static void stop_other_players(void) {
    pid_t pids[8];
    int n = find_players(pids, 8);
    if (!n) return;
    plex_log("stopping %d other player(s)", n);
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    for (int t = 0; t < 30 && find_players(pids, 8); t++) usleep(100000);
    n = find_players(pids, 8);
    for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
}

/* Pilot (the vendor UI) is not needed while the portal runs: it is stopped for the whole
 * session, so it neither pops up on the buttons nor takes CPU, and continued on exit or
 * on any fatal signal. */
static pid_t pilot_pid;

static pid_t find_pilot(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while (!found && (e = readdir(d))) {
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 0) continue;
        char path[64], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof(comm), f) && !strcmp(comm, "pilot\n")) found = pid;
        fclose(f);
    }
    closedir(d);
    return found;
}

static void pilot_continue(void) {
    /* Playback can unload Pilot while the portal is suspended; never signal a
     * different process if the saved PID has since been reused. */
    if (pilot_pid > 0 && find_pilot() == pilot_pid) kill(pilot_pid, SIGCONT);
    pilot_pid = 0;
}

static void on_fatal(int sig) {
    if (pilot_pid > 0 && find_pilot() == pilot_pid) kill(pilot_pid, SIGCONT);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void pilot_pause(void) {
    pilot_pid = find_pilot();
    if (pilot_pid <= 0) return;
    signal(SIGTERM, on_fatal);
    signal(SIGINT, on_fatal);
    signal(SIGSEGV, on_fatal);
    signal(SIGABRT, on_fatal);
    signal(SIGBUS, on_fatal);
    kill(pilot_pid, SIGSTOP);
    plex_log("pilot %d stopped", (int)pilot_pid);
}

/* one xreal_plex: a second start leaves at once */
static int single_instance(void) {
    FILE *f = fopen(PID_FILE, "r");
    if (f) {
        int other = 0;
        if (fscanf(f, "%d", &other) == 1 && other > 0 && other != getpid() && kill(other, 0) == 0) {
            char path[64], comm[64] = "";
            snprintf(path, sizeof(path), "/proc/%d/comm", other);
            FILE *c = fopen(path, "r");
            int same = c && fgets(comm, sizeof(comm), c) && !strncmp(comm, "xreal_plex", 10);
            if (c) fclose(c);
            fclose(f);
            if (same) return 0;
        } else {
            fclose(f);
        }
    }
    f = fopen(PID_FILE, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    return 1;
}

/* YouTube and Plex are this same program in two modes: starting one closes the other (and its
 * player) completely, so two portals never hold the screen, the buttons, MMZ and Pilot's state. */
static void close_other_mode(void) {
    static const char *const pids[] = {
        "/tmp/xreal_plex.pid", "/tmp/xreal_youtube.pid", "/tmp/xreal_torsher.pid",
        "/tmp/xreal_xtorr.pid", "/tmp/xreal_iptv.pid"
    };
    for (size_t i = 0; i < sizeof(pids) / sizeof(pids[0]); i++) {
        if (!strcmp(pid_file, pids[i])) continue;
        FILE *f = fopen(pids[i], "r");
        if (!f) continue;
        int other = 0;
        int ok = fscanf(f, "%d", &other) == 1;
        fclose(f);
        if (!ok || other <= 0 || other == getpid() || kill(other, 0) != 0) continue;
        char path[64], comm[64] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", other);
        FILE *c = fopen(path, "r");
        int same = c && fgets(comm, sizeof(comm), c) && !strncmp(comm, "xreal_plex", 10);
        if (c) fclose(c);
        if (!same) continue;
        plex_log("closing the other portal (pid %d)", other);
        kill(other, SIGTERM);
        for (int j = 0; j < 40 && kill(other, 0) == 0; j++) usleep(100000);
        if (kill(other, 0) == 0) { kill(other, SIGKILL); usleep(300000); }
        stop_other_players();   /* a film it had started */
    }
}

struct player_command {
    int64_t value;
    int32_t operation, reserved;
};
enum { CMD_SEEK = 3, CMD_STOP = 5 };

static void send_cmd_tag(int fd, int op, int64_t value, int32_t tag) {
    struct player_command cmd = {.value = value, .operation = op, .reserved = tag};
    if (fd >= 0) (void)!write(fd, &cmd, sizeof(cmd));
}

static void send_cmd(int fd, int op, int64_t value) {
    send_cmd_tag(fd, op, value, 0);
}

static int cancel_torrent_wait(void) {
    int ev = next_event(0);
    return ev == EV_IDLE || ev == EV_HOME || ev == EV_BACK || alt_taps >= 2 || connect_x_taps >= 2;
}

/* 1 = reached the credits / the end (go on with the next episode), 0 = stopped by the user */
static int play(struct ui_details *u, int64_t start_ms) {
    const struct plex_item *it = &u->info.item;
    const struct plex_details *info = &u->info;
    char session[33], url[4096], audio_url[512] = "";
    plex_new_session(session);
    /* a DP picture coming in keeps pool 6 busy (pilot-off.sh leaves it then): 720p fits */
    {
        int fps = 0;
        FILE *df = fopen("/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps", "r");
        if (df) { if (fscanf(df, "%d", &fps) != 1) fps = 0; fclose(df); }
        plex_set_low_memory(fps > 0);
        if (fps > 0) plex_log("DP input at %d fps: 720p", fps);
    }
    stop_other_players();
    ui_posters_stop();
    ui_jpegd_stop();
    int yt = plex_is_youtube();
    int xtorr = plex_is_xtorr();
    int iptv = plex_is_iptv();
    if (xtorr || iptv) {
        ui_draw_playing(&display, u->info.heading);
        osd_present(&display);
        torrent_connecting = 1;
        connect_x_taps = 0;
        connect_x_deadline = 0;
        int result = plex_xtorr_stream(it->rating_key, url, sizeof(url), cancel_torrent_wait);
        torrent_connecting = 0;
        if (result == -2) {
            alt_taps = pending_count = 0;
            alt_down_at = mode_down_at = 0;
            plex_stop(session);
            plex_log("xtorr: connecting cancelled for %s", it->rating_key);
            return 0;
        }
        if (result != 0) {
            plex_log("xtorr/iptv: no stream for %s", it->rating_key);
            ui_draw_message(&display, "Канал недоступен", "ALT возвращает к списку.");
            osd_present(&display);
            sleep(2);
            return 0;
        }
        goto start_player;
    }
    if (yt) {
        if (plex_yt_play_url(it->rating_key, url, sizeof(url), audio_url, sizeof(audio_url), &u->info) != 0) {
            plex_log("youtube: no stream for %s", it->rating_key);
            return 0;
        }
        goto start_player;
    }
    /* a session left over (killed player, crash) is closed on the server first */
    char last[40] = "";
    FILE *lf = fopen(SESSION_FILE, "r");
    if (lf) { if (fgets(last, sizeof(last), lf)) last[strcspn(last, "\n")] = '\0'; fclose(lf); }
    if (last[0]) plex_stop(last);
    lf = fopen(SESSION_FILE, "w");
    if (lf) { fputs(session, lf); fclose(lf); }
    plex_prepare_stream(it->rating_key, session);
    plex_stream_url(url, sizeof(url), it->rating_key, session);
start_player:
    plex_log("play %s from %lld ms, session %s (intro %lld-%lld, credits %lld)", it->rating_key, (long long)start_ms,
             session, (long long)info->intro_start, (long long)info->intro_end, (long long)info->credits_start);

    ui_draw_playing(&display, u->info.heading);
    osd_present(&display);
    screen_close();

    (void)mkdir(PLEX_CACHE, 0755);
    int st_fds[2] = {-1, -1}, ctl_fds[2] = {-1, -1};
    if (pipe(st_fds) != 0) st_fds[0] = st_fds[1] = -1;
    if (pipe(ctl_fds) != 0) ctl_fds[0] = ctl_fds[1] = -1;
    if (st_fds[0] >= 0) fcntl(st_fds[0], F_SETFL, fcntl(st_fds[0], F_GETFL, 0) | O_NONBLOCK);
    if (st_fds[1] >= 0) fcntl(st_fds[1], F_SETFL, fcntl(st_fds[1], F_GETFL, 0) | O_NONBLOCK);
    if (ctl_fds[0] >= 0) fcntl(ctl_fds[0], F_SETFL, fcntl(ctl_fds[0], F_GETFL, 0) | O_NONBLOCK);
    pid_t pid = fork();
    if (pid == 0) {
        /* the last runs stay readable: start over only past 1 MB */
        int log = open(PLAYER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log >= 0 && lseek(log, 0, SEEK_END) > (1 << 20)) (void)!ftruncate(log, 0);
        if (log >= 0) dprintf(log, "\n===== %s %s\n", it->rating_key, url);
        if (log >= 0) { dup2(log, 1); dup2(log, 2); }
        if (st_fds[0] >= 0) close(st_fds[0]);
        if (ctl_fds[1] >= 0) close(ctl_fds[1]);
        /* 1080p does not fit in the MMZ left while Pilot keeps its large VB pools: release
         * them first, as the launcher does for phone streams (pilot-off.sh, once per boot) */
        pid_t helper = fork();
        if (helper == 0) {
            execl("/bin/sh", "sh", "/usrdata/opt/bin/pilot-off.sh", (char *)NULL);
            _exit(127);
        }
        if (helper > 0) (void)waitpid(helper, NULL, 0);
        setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
        /* Pick up the private Cortex-A53 FFmpeg 6.1.2 build (for fast HEVC/VP9/Opus). */
        {
            FILE *pf = fopen("/usrdata/opt/ffmpeg60/preload", "r");
            if (pf) {
                char preload[512] = "";
                if (fgets(preload, sizeof(preload), pf)) {
                    preload[strcspn(preload, "\r\n")] = '\0';
                    if (preload[0]) setenv("LD_PRELOAD", preload, 1);
                }
                fclose(pf);
            }
        }
        char start[24], status[16], control[16];
        snprintf(start, sizeof(start), "%lld", (long long)start_ms);
        snprintf(status, sizeof(status), "%d", st_fds[1]);
        snprintf(control, sizeof(control), "%d", ctl_fds[0]);
        if (xtorr || iptv) {
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--report-audio", "--start-ms", start,
                  "--status-fd", status, "--control-fd", control, url, (char *)NULL);
            _exit(127);
        }
        if (!plex_option("SKIP_INTRO") && info->intro_start >= 0 && info->intro_end > info->intro_start) {
            char intro_start[24], intro_end[24];
            snprintf(intro_start, sizeof(intro_start), "%lld", (long long)info->intro_start);
            snprintf(intro_end, sizeof(intro_end), "%lld", (long long)info->intro_end);
            if (st_fds[1] >= 0 && ctl_fds[0] >= 0 && audio_url[0])
                execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, "--status-fd", status,
                      "--control-fd", control, "--intro-start-ms", intro_start, "--intro-end-ms", intro_end,
                      "--audio-url", audio_url, url, (char *)NULL);
            if (st_fds[1] >= 0 && ctl_fds[0] >= 0)
                execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, "--status-fd", status,
                      "--control-fd", control, "--intro-start-ms", intro_start, "--intro-end-ms", intro_end,
                      url, (char *)NULL);
        }
        if (st_fds[1] >= 0 && ctl_fds[0] >= 0 && audio_url[0])   /* separate audio (YouTube via yt-dlp) */
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, "--status-fd", status,
                  "--control-fd", control, "--audio-url", audio_url, url, (char *)NULL);
        if (st_fds[1] >= 0 && ctl_fds[0] >= 0)
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, "--status-fd", status,
                  "--control-fd", control, url, (char *)NULL);
        execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--start-ms", start, url, (char *)NULL);
        _exit(127);
    }
    if (st_fds[1] >= 0) close(st_fds[1]);
    if (ctl_fds[0] >= 0) close(ctl_fds[0]);
    int fd = st_fds[0], ctl = ctl_fds[1];

    struct player_status st = {.position_ms = start_ms, .duration_ms = it->duration_ms};
    int64_t last_report = 0, last_status_position = start_ms, sponsor_seek_until = 0;
    int last_phase = -1, status = 0, intro_done = start_ms >= info->intro_end, finished = 0;
    if (pid > 0) {
        for (;;) {
            if (fd >= 0) {
                struct pollfd p = {.fd = fd, .events = POLLIN};
                if (poll(&p, 1, 500) > 0) {
                    struct player_status s;
                    ssize_t n;
                    while ((n = read(fd, &s, sizeof(s))) == (ssize_t)sizeof(s)) {
                        if (s.phase < 0) continue;   /* audio track info */
                        if (s.position_ms >= 0) st.position_ms = s.position_ms;
                        if (s.duration_ms > 0) st.duration_ms = s.duration_ms;
                        st.phase = s.phase;
                        st.reserved = s.reserved;
                    }
                    if (n == 0) { close(fd); fd = -1; }
                }
            } else {
                usleep(500000);
            }
            if (waitpid(pid, &status, WNOHANG) == pid) { pid = -1; break; }
            int64_t pos = st.position_ms;
            int64_t position_delta = pos - last_status_position;
            int position_jump = position_delta > 5000 || position_delta < -5000;
            last_status_position = pos;
            if (yt && st.phase == PHASE_PLAYING && now_ms() >= sponsor_seek_until) {
                int64_t target = pos;
                /* Merge touching/overlapping ranges to avoid repeated seeks. */
                for (int pass = 0; pass < info->skip_count; pass++) {
                    int64_t previous = target;
                    for (int i = 0; i < info->skip_count; i++)
                        if (target >= info->skips[i].start && target < info->skips[i].end)
                            target = info->skips[i].end;
                    if (target == previous) break;
                }
                if (target > pos) {
                    plex_log("SponsorBlock skip %lld -> %lld", (long long)pos, (long long)target);
                    send_cmd_tag(ctl, CMD_SEEK, target, 1);
                    sponsor_seek_until = now_ms() + 3000;
                }
            }
            /* skip the intro once, as soon as playback is inside it */
            if (!intro_done && plex_option("SKIP_INTRO") && info->intro_start >= 0 && st.phase == PHASE_PLAYING &&
                pos >= info->intro_start && pos < info->intro_end - 2000) {
                plex_log("skip intro %lld -> %lld", (long long)pos, (long long)info->intro_end);
                send_cmd_tag(ctl, CMD_SEEK, info->intro_end, 2);
                intro_done = 1;
            }
            /* end credits of an episode: on to the next one */
            if (!finished && it->kind == PK_EPISODE && plex_option("AUTOPLAY") && info->credits_start > 0 &&
                st.phase == PHASE_PLAYING && pos >= info->credits_start) {
                plex_log("credits at %lld: next episode", (long long)pos);
                finished = 1;
                plex_timeline(it->rating_key, "stopped", st.duration_ms, st.duration_ms, session);
                send_cmd(ctl, CMD_STOP, 0);
            }
            if (st.phase == PHASE_ENDED) finished = 1;
            int64_t now = now_ms();
            int phase = st.phase == PHASE_PAUSED ? PHASE_PAUSED : PHASE_PLAYING;
            if (pos > 0 && (now - last_report >= POSITION_SYNC_MS || phase != last_phase || position_jump)) {
                plex_timeline(it->rating_key, phase == PHASE_PAUSED ? "paused" : "playing", pos, st.duration_ms, session);
                last_report = now;
                last_phase = phase;
            }
        }
    }
    if (fd >= 0) close(fd);
    if (ctl >= 0) close(ctl);
    if (st.duration_ms > 0 && (st.position_ms >= st.duration_ms * 9 / 10 || st.position_ms > st.duration_ms - 30000))
        finished = 1;
    plex_log("player done: exit %d, position %lld / %lld%s", WIFEXITED(status) ? WEXITSTATUS(status) : -1,
             (long long)st.position_ms, (long long)st.duration_ms, finished ? ", finished" : "");
    if (!yt && !xtorr && finished) {
        plex_scrobble(it->rating_key);
        plex_timeline(it->rating_key, "stopped", st.duration_ms > 0 ? st.duration_ms : st.position_ms,
                      st.duration_ms, session);
    } else if (st.position_ms > 0) {
        plex_timeline(it->rating_key, "stopped", st.position_ms, st.duration_ms, session);
    }
    if (!yt) {
        plex_stop(session);
        if (!xtorr) unlink(SESSION_FILE);
    }
    if (screen_open() != 0) { quit_all = 1; return finished; }   /* no screen: leave cleanly */
    /* Playback time is not menu inactivity. Start a fresh timeout on return. */
    last_key = now_ms();
    alt_down_at = mode_down_at = 0;   /* the player had the buttons: a release now has no press */
    alt_taps = 0;
    pending_count = 0;
    if (xtorr && (st.reserved & 1)) {
        ui_draw_message(&display, "Разрешение выше 1080p", "Выберите другую раздачу.");
        osd_present(&display);
        sleep(2);
    }
    return finished;
}

/* ------------------------------------------------------------------- screens */

/* 0 = back, 1 = played, 2 = episodes, 3 = torrent sources */
static struct ui_details details;

static int details_screen(const struct plex_item *it) {
    struct ui_details *u = &details;
    memset(u, 0, sizeof(*u));
    if (plex_is_xtorr() || plex_is_iptv()) ui_draw_message(&display, "Загрузка карточки", it->title);
    else ui_draw_playing(&display, it->title);
    osd_present(&display);
    if (plex_is_youtube()) plex_yt_details(it, &u->info);
    else if (plex_details(it->rating_key, &u->info) != 0) return 0;
    ui_details_setup(u);
    int played = 0, dirty = 1;
    for (;;) {
        if (dirty) {
            ui_draw_details(&display, u);
            osd_present(&display);
            if (!key_waiting() && ui_load_details_poster(u)) {
                ui_draw_details(&display, u);
                osd_present(&display);
            }
            dirty = 0;
        }
        int ev = next_event(1000);
        if (ev == EV_NONE) continue;
        if (ev == EV_BACK || ev == EV_IDLE) return played;
        if (ev == EV_HOME) return played ? 1 : 0;
        if (ev == EV_NEXT) u->button = (u->button + 1) % u->buttons;
        else if (ev == EV_PREV) u->button = (u->button + u->buttons - 1) % u->buttons;
        else if (ev == EV_OK) {
            const char *label = u->labels[u->button];
            if (!strcmp(label, "BACK") || !strcmp(label, "Назад")) return played;
            if (plex_is_iptv() && (!strncmp(label, "☆", 3) || !strncmp(label, "★", 3))) {
                plex_iptv_fav(it->rating_key, strncmp(label, "☆", 3) == 0);
                int keep = u->button;
                if (plex_details(it->rating_key, &u->info) == 0) {
                    ui_details_setup(u);
                    u->button = keep < u->buttons ? keep : 0;
                }
                dirty = 1;
                continue;
            }
            if (plex_is_iptv() && !strcmp(label, "ПРОГРАММА")) return 4;
            if (plex_is_xtorr() && it->kind == PK_SHOW) return 3;
            if (!strcmp(label, "EPISODES")) return 2;
            if (!strncmp(label, "AUDIO:", 6)) {
                plex_select_audio(&u->info, (u->info.audio_sel + 1) % u->info.audio_count);
                int keep = u->button;
                ui_details_setup(u);
                u->button = keep;
                dirty = 1;
                continue;
            }
            if (!strncmp(label, "SUBS:", 5)) {
                int next = u->info.sub_sel + 1;            /* Off -> 1st -> ... -> last -> Off */
                plex_select_subtitle(&u->info, next >= u->info.sub_count ? -1 : next);
                int keep = u->button;
                ui_details_setup(u);
                u->button = keep;
                dirty = 1;
                continue;
            }
            int64_t start = (!strncmp(label, "RESUME", 6) ||
                             !strncmp(label, "Продолжить ", strlen("Продолжить "))) ? u->info.item.offset_ms : 0;
            for (;;) {
                int finished = play(u, start);
                played = 1;
                if (quit_all) return played;
                char next[16] = "";
                if (finished && u->info.item.kind == PK_EPISODE && plex_option("AUTOPLAY") &&
                    plex_next_episode(&u->info.item, next, sizeof(next)) == 0) {
                    struct plex_details nd;
                    if (plex_details(next, &nd) != 0) {
                        go_home = 1;
                        break;
                    }
                    u->info = nd;
                    start = nd.item.offset_ms > 0 && nd.item.offset_ms < nd.item.duration_ms - 60000 ? nd.item.offset_ms : 0;
                    continue;
                }
                if (finished && u->info.item.kind == PK_EPISODE &&
                    !plex_is_youtube() && !plex_is_xtorr() && !plex_is_iptv())
                    go_home = 1;
                break;
            }
            /* the player was closed: back to the page the film was chosen on */
            return played;
        }
        dirty = 1;
    }
}

static void reload_top(struct ui_state *s) {
    struct ui_level *lv = ui_top(s);
    int cursor = lv->cursor;
    char path[sizeof lv->list.path];
    snprintf(path, sizeof(path), "%s", lv->list.path);
    plex_list_reset(&lv->list, path);
    while (plex_list_more(&lv->list, 60) > 0 && lv->list.count <= cursor) {}
    lv->cursor = cursor < lv->list.count ? cursor : (lv->list.count ? lv->list.count - 1 : 0);
}

/* Refresh Plex Continue Watching or the active YouTube/IPTV page after playback. */
static void refresh_after_playback(struct ui_state *s) {
    int mode_page = plex_is_youtube() || plex_is_iptv();
    int tab = s->tab;
    /* Plex playback changes both Continue Watching and, when selected, the
     * recently-added/library page. Drop an off-screen Continue cache as well. */
    if (!mode_page && tab != 0) ui_forget_tab(s, 0);
    ui_forget_tab(s, tab);
    struct ui_level *home = &s->levels[0];
    char path[sizeof home->list.path];
    snprintf(path, sizeof(path), "%s", home->list.path);
    if (!path[0] || path[0] == '@') return;
    struct plex_list fresh = {0};
    plex_list_reset(&fresh, path);
    if (plex_list_more(&fresh, 60) < 0) {
        plex_list_free(&fresh);
        return;
    }
    plex_list_free(&home->list);
    home->list = fresh;
    home->cursor = 0;
}

static int message_screen(const char *title, const char *lines) {
    for (;;) {
        ui_draw_message(&display, title, lines);
        osd_present(&display);
        int ev = next_event(60000);
        if (ev == EV_OK) return 1;
        if (ev == EV_BACK || ev == EV_IDLE || ev == EV_HOME) { go_home = 0; return 0; }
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
            if (ev == EV_HOME) { go_home = 0; continue; }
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

/* YouTube: the service asks Google for a code; youtube.com/activate on the phone */
static int yt_login_screen(void) {
    for (;;) {
        char code[32] = "";
        ui_draw_login(&display, "", NULL, "Asking YouTube for a code...");
        osd_present(&display);
        if (plex_yt_signin_start(code, sizeof(code)) != 0) {
            if (!message_screen("No code from YouTube", "ALT tries again.")) return 0;
            continue;
        }
        ui_draw_login(&display, code, NULL, "");
        osd_present(&display);
        int64_t expires = now_ms() + 25 * 60 * 1000, next_check = now_ms() + 3000;
        for (;;) {
            int ev = next_event(500);
            if (ev == EV_HOME) { go_home = 0; continue; }
            if (ev == EV_BACK || ev == EV_IDLE) return 0;
            if (ev == EV_OK || now_ms() > expires) break;
            if (now_ms() < next_check) continue;
            next_check = now_ms() + 3000;
            int state = plex_yt_signin_poll();
            if (state < 0) break;
            if (state == 1) return 1;
        }
    }
}

static void browser(void) {
    static struct ui_state s;
    while (plex_is_youtube()) {
        ui_draw_message(&display, "Connecting...", "");
        osd_present(&display);
        int signed_in = plex_init() == 0 ? plex_yt_signed_in() : -1;
        if (signed_in < 0) {
            if (!message_screen("YouTube service not reachable",
                                "The glasses look for xreal-youtube on the Plex NAS, port 27200\n"
                                "(or URL= lines in /usrdata/opt/var/youtube.conf).\nALT tries again."))
                return;
            continue;
        }
        if (!signed_in && !yt_login_screen()) return;
        if ((s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS)) > 0) goto connected;
        if (!message_screen("YouTube: no tabs", "ALT tries again.")) return;
    }
    while (plex_is_xtorr()) {
        ui_draw_message(&display, "Connecting to Torrents...", "");
        osd_present(&display);
        if (plex_init() == 0 && plex_connect() == 0 && (s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS)) > 0)
            goto connected;
        if (!message_screen("Torrent service unavailable", "ALT tries again.")) return;
    }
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

connected:
    /* start on Continue when it has something, otherwise on the first library */
    s.focus = FOCUS_GRID;
    if (ui_open_tab(&s, 0) != 0 || s.levels[0].list.count == 0) {
        if (s.tab_count > 1 && ui_open_tab(&s, 1) < 0 && plex_is_xtorr())
            s.message = "Indexer unavailable. Check your internet connection.";
        s.focus = FOCUS_TABS;
    }

    int dirty = 1;
    int tab_pending = -1;
    int64_t tab_load_at = 0;
    for (;;) {
        if (dirty) {
            ui_draw_browser(&display, &s);
            osd_present(&display);
            dirty = 0;
        }
        /* posters arrive in the background; decode and show what is there */
        int ev = next_event(tab_pending >= 0 ? 50 : 150);
        if (ev == EV_NONE) {
            if (tab_pending >= 0 && tab_pending == s.tab && now_ms() >= tab_load_at) {
                int target = tab_pending;
                tab_pending = -1;
                s.message = ui_open_tab(&s, target) == 0 ? NULL : "Cannot load this library";
                dirty = 1;
                continue;
            }
            if (tab_pending < 0 && ui_load_posters(&s, NULL)) {
                ui_draw_browser(&display, &s);
                osd_present(&display);
            }
            continue;
        }
        if (ev == EV_IDLE) return;
        dirty = 1;
        if (ev == EV_HOME) {
            /* the portal's start: first tab (Continue), first card */
            go_home = 0;
            tab_pending = -1;
            s.depth = 0;
            s.message = NULL;
            if (s.tab != 0) ui_switch_tab(&s, 0);
            s.levels[0].cursor = 0;
            s.focus = s.levels[0].list.count > 0 ? FOCUS_GRID : FOCUS_TABS;
            continue;
        }
        struct ui_level *lv = ui_top(&s);

        if (s.focus == FOCUS_TABS) {
            if (ev == EV_BACK) return;
            if (ev == EV_NEXT || ev == EV_PREV) {
                int tab = (s.tab + (ev == EV_NEXT ? 1 : s.tab_count - 1)) % s.tab_count;
                int old = s.tab;
                /* Save old tab's loaded cards into cache before leaving it */
                if (old != tab && tab_pending != old && strcmp(s.tabs[old].path, "@search")) {
                    if (s.levels[0].list.count > 0) {
                        plex_list_free(&s.tab_lists[old]);
                        s.tab_lists[old] = s.levels[0].list;
                        s.tab_cursor[old] = s.levels[0].cursor;
                        memset(&s.levels[0].list, 0, sizeof(s.levels[0].list));
                    }
                } else if (old != tab) {
                    plex_list_free(&s.levels[0].list);
                }
                ui_posters_stop();
                s.depth = 0;
                s.tab = tab;
                s.levels[0].cursor = 0;
                if (!strcmp(s.tabs[tab].path, "@search") || !strcmp(s.tabs[tab].path, "@settings")) {
                    tab_pending = -1;
                    s.message = "Press ALT or center to open keyboard";
                } else if (s.tab_lists[tab].count > 0) {
                    /* Cached tab: instant 0ms switch! */
                    s.levels[0].list = s.tab_lists[tab];
                    s.levels[0].cursor = s.tab_cursor[tab];
                    memset(&s.tab_lists[tab], 0, sizeof(s.tab_lists[tab]));
                    tab_pending = -1;
                    s.message = NULL;
                } else {
                    /* Lazy load: switch tab immediately, fetch after 350ms pause */
                    s.message = "Loading...";
                    tab_pending = tab;
                    tab_load_at = now_ms() + 350;
                }
            } else if (ev == EV_OK && !strcmp(s.tabs[s.tab].path, "@settings")) {
                if (plex_set_skip_intro(!plex_option("SKIP_INTRO")) == 0) s.message = NULL;
                else s.message = "Не удалось сохранить настройку";
            } else if (ev == EV_OK && !strcmp(s.tabs[s.tab].path, "@search")) {
                static char last_query[128] = "";
                tab_pending = -1;
                ui_posters_stop();
                if (kbd_run(&display, kfd, last_query, sizeof(last_query)) && last_query[0]) {
                    char spath[sizeof s.levels[0].list.path];
                    plex_search_path(last_query, spath, sizeof(spath));
                    s.message = "Searching...";
                    ui_draw_browser(&display, &s);
                    osd_present(&display);
                    s.depth = 0;
                    plex_list_free(&s.levels[0].list);
                    plex_list_reset(&s.levels[0].list, spath);
                    s.levels[0].cursor = 0;
                    int got = plex_list_more(&s.levels[0].list, UI_PER_PAGE);
                    if (got < 0) {
                        s.message = "Search error";
                    } else if (s.levels[0].list.count == 0) {
                        s.message = "Nothing found";
                    } else {
                        s.message = NULL;
                        s.focus = FOCUS_GRID;
                    }
                }
            } else if (ev == EV_OK) {
                if (tab_pending == s.tab) {
                    int target = tab_pending;
                    tab_pending = -1;
                    s.message = ui_open_tab(&s, target) == 0 ? NULL : "Cannot load this library";
                    lv = ui_top(&s);
                }
                if (lv->list.count > 0) s.focus = FOCUS_GRID;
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
            if (plex_is_youtube() && !strncmp(it.key, "/settings/toggle?", 17)) {
                struct plex_list updated = {0};
                plex_list_reset(&updated, it.key);
                if (plex_list_more(&updated, 24) >= 0) {
                    int cursor = lv->cursor;
                    plex_list_free(&lv->list);
                    lv->list = updated;
                    snprintf(lv->list.path, sizeof(lv->list.path), "/settings");
                    lv->cursor = cursor < lv->list.count ? cursor : 0;
                } else plex_list_free(&updated);
                continue;
            }
            int xtorr = plex_is_xtorr();
            if (xtorr && it.kind == PK_SHOW) {
                if (details_screen(&it) != 3 || quit_all) {
                    if (quit_all) return;
                    continue;
                }
            }
            if (xtorr && it.kind == PK_MOVIE && it.rating_key[0] == 'x') {
                memset(&details, 0, sizeof(details));
                if (plex_details(it.rating_key, &details.info) == 0) {
                    const struct plex_item *item = &details.info.item;
                    int64_t resume = item->offset_ms < item->duration_ms ? item->offset_ms : 0;
                    play(&details, resume);
                    if (quit_all) return;
                    ui_forget_tab(&s, 0);
                }
            } else if (it.kind == PK_MOVIE || it.kind == PK_EPISODE || it.kind == PK_OTHER) {
                int r = details_screen(&it);
                if (quit_all) return;
                if (r == 4) {
                    struct plex_item ch = details.info.item;
                    snprintf(ch.key, sizeof(ch.key), "/library/metadata/%s/children", ch.rating_key);
                    snprintf(ch.title, sizeof(ch.title), "Программа");
                    if (ui_push(&s, &ch) != 0) { s.message = "Нет программы"; }
                    continue;
                }
                if (r == 2) {
                    /* the episode's season, cursor on this episode */
                    struct plex_item season = {0};
                    season.kind = PK_SEASON;
                    snprintf(season.key, sizeof(season.key), "/library/metadata/%s/children", details.info.item.parent_key);
                    snprintf(season.title, sizeof(season.title), "%s", details.info.item.title);
                    if (ui_push(&s, &season) == 0) {
                        struct ui_level *top = ui_top(&s);
                        for (int i = 0; i < top->list.count; i++)
                            if (!strcmp(top->list.items[i].rating_key, details.info.item.rating_key)) top->cursor = i;
                    }
                } else if (r == 1) {
                    refresh_after_playback(&s);
                    if (s.depth > 0) reload_top(&s);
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

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && !strcmp(argv[1], "--iptv")) {
        plex_set_iptv();
        ui_set_iptv();
        pid_file = "/tmp/xreal_iptv.pid";
    } else if (argc > 1 && !strcmp(argv[1], "--xtorr")) {
        plex_set_xtorr();
        ui_set_torsher();
        pid_file = "/tmp/xreal_xtorr.pid";
    } else if (argc > 1 && !strcmp(argv[1], "--youtube")) {
        plex_set_youtube(1);
        ui_set_youtube();
        pid_file = "/tmp/xreal_youtube.pid";
    } else if (argc > 1 && !strcmp(argv[1], "--torsher")) {
        plex_set_torsher(1);
        ui_set_torsher();
        pid_file = "/tmp/xreal_torsher.pid";
    }
    if (!single_instance()) {
        puts("xreal_plex: already running");
        return 0;
    }
    close_other_mode();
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
    pilot_pause();
    browser();
    plex_log("exit");
    alarm(3);
    pilot_continue();
    ui_posters_stop();
    ui_jpegd_stop();
    unlink(PID_FILE);
    screen_close();
    close(kfd);
    ui_reset_cache();
    _exit(0);
}
