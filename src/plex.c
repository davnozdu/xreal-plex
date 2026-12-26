/* Plex client: HTTP/1.0 over plain TCP, a tiny XML scanner and the few API calls
 * the glasses need. Everything is synchronous with short timeouts: the UI calls it
 * between key presses. */

#include "plex.h"

#include "bearssl.h"
#include "trust_anchors.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PLEX_LOG
#define PLEX_LOG PLEX_CACHE "/plex.log"
#endif

#define MAX_URLS 8
#define MAX_BODY (6 * 1024 * 1024)
#ifndef BUILD_EPOCH
#define BUILD_EPOCH 1796140800LL   /* 2026-12-01: certificate checks never use an older date */
#endif

static char token[64];
static char client_id[48] = "xreal-glasses";
static char urls[MAX_URLS][128];
static int url_local[MAX_URLS];   /* YouTube/Torsher: a home-network address (short connect timeout) */
static int url_count;
static int current = -1;
static int bitrate = 8000;
static char resolution[16] = "1920x1080";
static int skip_intro = 1, autoplay = 1;
static int yt_mode;
static int torsher_mode, xtorr_mode, iptv_mode;
#define XTORR_SERVER "http://127.0.0.1:8120"
#define IPTV_SERVER "http://127.0.0.1:8130"
static int low_memory;   /* DP input on: video memory is short, ask for 720p */

void plex_set_low_memory(int on) { low_memory = on; }
#define YT_CONF "/usrdata/opt/var/youtube.conf"
#define TORSHER_CONF "/usrdata/opt/var/torsher.conf"

void plex_set_youtube(int on) { yt_mode = on; }
void plex_set_torsher(int on) { torsher_mode = on; }
int plex_is_youtube(void) { return yt_mode; }
int plex_is_torsher(void) { return torsher_mode; }
void plex_set_xtorr(void) { xtorr_mode = 1; }
int plex_is_xtorr(void) { return xtorr_mode; }
void plex_set_iptv(void) { iptv_mode = 1; }
int plex_is_iptv(void) { return iptv_mode; }


int plex_option(const char *name) {
    if (!strcmp(name, "SKIP_INTRO")) return skip_intro;
    if (!strcmp(name, "AUTOPLAY")) return autoplay;
    return 0;
}

static int64_t now_ms(void);
static void copy(char *dst, size_t size, const char *src);
void plex_new_session(char out[33]);

void plex_log(const char *fmt, ...) {
    (void)mkdir(PLEX_CACHE, 0755);
    FILE *f = fopen(PLEX_LOG, "a");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) == 0 && ftell(f) > 1024 * 1024) {
        fclose(f);
        (void)unlink(PLEX_LOG);
        f = fopen(PLEX_LOG, "a");
        if (!f) return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);   /* same clock as the player's [t ...] marks */
    fprintf(f, "[t %lld] ", (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void copy(char *dst, size_t size, const char *src) {
    if (!size) return;
    size_t n = strlen(src);
    if (n >= size) n = size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ------------------------------------------------------------------ config */

static int yt_init(void);
static int torsher_init(void);

int plex_init(void) {
    token[0] = '\0';
    url_count = 0;
    current = -1;
    if (iptv_mode) {
        copy(urls[0], sizeof urls[0], IPTV_SERVER);
        url_local[0] = 1;
        url_count = 1;
        return 0;
    }
    if (xtorr_mode) {
        copy(urls[0], sizeof(urls[0]), XTORR_SERVER);
        url_local[0] = 1;
        url_count = 1;
        return 0;
    }
    if (yt_mode) return yt_init();
    if (torsher_mode) return torsher_init();
    FILE *f = fopen(PLEX_CONF, "r");
    if (!f) return -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = '\0';
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = '\0';
        const char *v = eq + 1;
        if (!strcmp(line, "TOKEN")) copy(token, sizeof(token), v);
        else if (!strcmp(line, "CLIENT")) copy(client_id, sizeof(client_id), v);
        else if (!strcmp(line, "BITRATE")) { int b = atoi(v); if (b >= 500 && b <= 80000) bitrate = b; }
        else if (!strcmp(line, "RESOLUTION")) copy(resolution, sizeof(resolution), v);
        else if (!strcmp(line, "SKIP_INTRO")) skip_intro = atoi(v) != 0;
        else if (!strcmp(line, "AUTOPLAY")) autoplay = atoi(v) != 0;
        else if (!strcmp(line, "URL") && url_count < MAX_URLS && !strncmp(v, "http://", 7))
            copy(urls[url_count++], sizeof(urls[0]), v);
    }
    fclose(f);
    plex_log("conf: token=%s urls=%d bitrate=%d", token[0] ? "yes" : "no", url_count, bitrate);
    return token[0] && url_count ? 0 : -1;
}

const char *plex_server(void) { return current >= 0 ? urls[current] : ""; }

static void ensure_client_id(void) {
    if (strncmp(client_id, "xreal-glasses-", 14)) {
        char id[33];
        plex_new_session(id);
        snprintf(client_id, sizeof(client_id), "xreal-glasses-%.16s", id);
    }
}

static int save_conf(void) {
    char tmp[200];
    snprintf(tmp, sizeof(tmp), "%s.new", PLEX_CONF);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "# written by xreal_plex (sign-in on the glasses)\nTOKEN=%s\nCLIENT=%s\nBITRATE=%d\nRESOLUTION=%s\n"
               "SKIP_INTRO=%d\nAUTOPLAY=%d\n",
            token, client_id, bitrate, resolution, skip_intro, autoplay);
    for (int i = 0; i < url_count; i++) fprintf(f, "URL=%s\n", urls[i]);
    int ok = fclose(f) == 0;
    return ok && rename(tmp, PLEX_CONF) == 0 ? 0 : -1;
}

int plex_set_skip_intro(int enabled) {
    int previous = skip_intro;
    skip_intro = enabled != 0;
    if (save_conf() == 0) return 0;
    skip_intro = previous;
    return -1;
}

int plex_has_token(void) { return token[0] != 0; }

void plex_sign_out(void) {
    token[0] = '\0';
    url_count = 0;
    current = -1;
    save_conf();
}

/* -------------------------------------------------------------------- http */

struct http_reply {
    int status;
    char *body;
    int len;
};

struct target {
    char host[96];
    char path[96];   /* a base path in the server URL (xreal-youtube's /p/<password>) */
    int port, tls;
};

static int parse_base(const char *base, struct target *t) {
    memset(t, 0, sizeof(*t));
    const char *h;
    if (!strncmp(base, "http://", 7)) { h = base + 7; t->port = 80; }
    else if (!strncmp(base, "https://", 8)) { h = base + 8; t->port = 443; t->tls = 1; }
    else return -1;
    size_t hl = strcspn(h, ":/");
    if (hl == 0 || hl >= sizeof(t->host)) return -1;
    memcpy(t->host, h, hl);
    t->host[hl] = '\0';
    if (h[hl] == ':') t->port = atoi(h + hl + 1);
    const char *slash = strchr(h + hl, '/');
    if (slash) {
        copy(t->path, sizeof(t->path), slash);
        size_t n = strlen(t->path);
        while (n && t->path[n - 1] == '/') t->path[--n] = '\0';
    }
    return 0;
}

/* A plain DNS A query over UDP: used when the system resolver fails (the phone's tethering
 * DNS sometimes answers nothing while the internet itself works). */
static int dns_query(const char *host, const char *server, struct in_addr *out) {
    unsigned char q[300], a[512];
    size_t hl = strlen(host);
    if (hl == 0 || hl > 250) return -1;
    memset(q, 0, 12);
    q[0] = 0x5a; q[1] = 0x17;           /* id */
    q[2] = 0x01;                        /* recursion desired */
    q[5] = 1;                           /* one question */
    size_t n = 12;
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63) return -1;
        q[n++] = (unsigned char)len;
        memcpy(q + n, p, len);
        n += len;
        p += len + (dot ? 1 : 0);
    }
    q[n++] = 0;
    q[n++] = 0; q[n++] = 1;             /* A */
    q[n++] = 0; q[n++] = 1;             /* IN */
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    if (inet_pton(AF_INET, server, &sa.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int got = -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && send(fd, q, n, 0) == (ssize_t)n) {
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        if (poll(&pf, 1, 2000) == 1) {
            ssize_t r = recv(fd, a, sizeof(a), 0);
            if (r > 12 && a[0] == 0x5a && a[1] == 0x17 && (a[3] & 0x0f) == 0) {
                int answers = (a[6] << 8) | a[7];
                size_t i = n;           /* the answer section follows our question */
                while (answers-- > 0 && i + 12 <= (size_t)r) {
                    if (a[i] & 0xc0) i += 2;
                    else { while (i < (size_t)r && a[i]) i += a[i] + 1; i++; }
                    if (i + 10 > (size_t)r) break;
                    int type = (a[i] << 8) | a[i + 1];
                    int rdlen = (a[i + 8] << 8) | a[i + 9];
                    i += 10;
                    if (type == 1 && rdlen == 4 && i + 4 <= (size_t)r) {
                        memcpy(out, a + i, 4);
                        got = 0;
                        break;
                    }
                    i += (size_t)rdlen;
                }
            }
        }
    }
    close(fd);
    return got;
}

static int resolve(const struct target *t, struct sockaddr_in *out) {
    static char last_host[96];
    static struct in_addr last_addr;
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)t->port);
    if (inet_pton(AF_INET, t->host, &out->sin_addr) == 1) return 0;
    if (!strcmp(last_host, t->host)) { out->sin_addr = last_addr; return 0; }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(t->host, NULL, &hints, &res) != 0 || !res) {
        if (dns_query(t->host, "8.8.8.8", &out->sin_addr) != 0 &&
            dns_query(t->host, "1.1.1.1", &out->sin_addr) != 0) {
            plex_log("dns: cannot resolve %s", t->host);
            return -1;
        }
        plex_log("dns: %s resolved through a public DNS", t->host);
    } else {
        out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    copy(last_host, sizeof(last_host), t->host);
    last_addr = out->sin_addr;
    return 0;
}

static int connect_to(const struct target *t, int timeout_ms) {
    struct sockaddr_in addr;
    if (resolve(t, &addr) != 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    if (poll(&p, 1, timeout_ms) != 1) {
        close(fd);
        return -1;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) {
        close(fd);
        return -1;
    }
    return fd;
}

/* one connection: plain fd or TLS on top of it */
struct conn {
    int fd;
    int64_t deadline;
    int tls;
    int (*cancel)(void);
    int interrupted;
    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    br_sslio_context io;
    unsigned char buf[BR_SSL_BUFSIZE_BIDI];
};

static int wait_fd(struct conn *c, short events) {
    struct pollfd p = {.fd = c->fd, .events = events};
    int left;
    while ((left = (int)(c->deadline - now_ms())) > 0) {
        if (c->cancel && c->cancel()) { c->interrupted = 1; return 0; }
        int result = poll(&p, 1, c->cancel && left > 50 ? 50 : left);
        if (result > 0) return 1;
        if (result < 0 && errno != EINTR) return 0;
    }
    return 0;
}

static int raw_read(void *ctx, unsigned char *buf, size_t len) {
    struct conn *c = ctx;
    for (;;) {
        ssize_t n = read(c->fd, buf, len);
        if (n > 0) return (int)n;
        if (n == 0) return -1;
        if (errno != EAGAIN && errno != EINTR) return -1;
        if (!wait_fd(c, POLLIN)) return -1;
    }
}

static int raw_write(void *ctx, const unsigned char *buf, size_t len) {
    struct conn *c = ctx;
    for (;;) {
        ssize_t n = send(c->fd, buf, len, MSG_NOSIGNAL);
        if (n > 0) return (int)n;
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
        if (!wait_fd(c, POLLOUT)) return -1;
    }
}

static int conn_write(struct conn *c, const char *data, size_t len) {
    if (c->tls) return br_sslio_write_all(&c->io, data, len) == 0 && br_sslio_flush(&c->io) == 0 ? 0 : -1;
    while (len) {
        int n = raw_write(c, (const unsigned char *)data, len);
        if (n < 0) return -1;
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

static int conn_read(struct conn *c, char *buf, size_t len) {
    if (c->tls) return br_sslio_read(&c->io, buf, len);   /* -1 also at close_notify / EOF */
    return raw_read(c, (unsigned char *)buf, len);
}

/* The caller provides a NUL after the received bytes. Never publish a
 * partial response as a complete catalog or a cached poster. */
static int response_length(char *headers, char *body, int len) {
    int chunked = 0;
    long expected = -1;
    for (char *h = headers; (h = strstr(h, "\r\n")) != NULL;) {
        h += 2;
        if (!strncasecmp(h, "Content-Length:", 15)) {
            char *tail;
            long n = strtol(h + 15, &tail, 10);
            if (tail == h + 15 || n < 0 || n > INT_MAX) return -1;
            while (*tail == ' ' || *tail == '\t') tail++;
            if (*tail && *tail != '\r') return -1;
            expected = n;
        } else if (!strncasecmp(h, "Transfer-Encoding:", 18)) {
            char *v = h + 18;
            while (*v == ' ' || *v == '\t') v++;
            chunked = !strncasecmp(v, "chunked", 7);
        }
    }
    if (!chunked) return expected < 0 || expected == len ? len : -1;
    char *in = body, *out = body, *end = body + len;
    while (in < end) {
        char *tail, *crlf = strstr(in, "\r\n");
        if (!crlf || crlf == in) return -1;
        long size = strtol(in, &tail, 16);
        if (tail == in || (tail != crlf && *tail != ';') || size < 0) return -1;
        in = crlf + 2;
        if (!size) {
            if (strncmp(in, "\r\n", 2) && !strstr(in, "\r\n\r\n")) return -1;
            *out = 0;
            return (int)(out - body);
        }
        if (size > end - in - 2 || memcmp(in + size, "\r\n", 2)) return -1;
        memmove(out, in, (size_t)size);
        out += size;
        in += size + 2;
    }
    return -1;
}

static int64_t days_seconds(int64_t unix_time, uint32_t *seconds) {
    *seconds = (uint32_t)(unix_time % 86400);
    return unix_time / 86400 + 719528;   /* days since 1 Jan 0 AD, as BearSSL counts */
}

static int http_do(const char *method, const char *base, const char *path, const char *accept,
                   struct http_reply *r, int timeout_ms, int max_body, int (*cancel)(void)) {
    memset(r, 0, sizeof(*r));
    struct target t;
    if (parse_base(base, &t) != 0) return -1;
    struct conn *c = calloc(1, sizeof(*c));
    if (!c) return -1;
    c->deadline = now_ms() + timeout_ms;
    c->tls = t.tls;
    c->cancel = cancel;
    c->fd = connect_to(&t, timeout_ms < 2500 ? timeout_ms : 2500);
    if (c->fd < 0) {
        plex_log("connect %s:%d failed", t.host, t.port);
        free(c);
        return -1;
    }
    if (c->tls) {
        br_ssl_client_init_full(&c->sc, &c->xc, TAs, TAs_NUM);
        int64_t now = (int64_t)time(NULL);
        if (now < BUILD_EPOCH) now = BUILD_EPOCH;   /* the glasses' clock may be unset */
        uint32_t secs;
        uint32_t days = (uint32_t)days_seconds(now, &secs);
        br_x509_minimal_set_time(&c->xc, days, secs);
        br_ssl_engine_set_buffer(&c->sc.eng, c->buf, sizeof(c->buf), 1);
        br_ssl_client_reset(&c->sc, t.host, 0);
        br_sslio_init(&c->io, &c->sc.eng, raw_read, c, raw_write, c);
    }

    char req[4608];
    int n = snprintf(req, sizeof(req),
                     "%s %s%s HTTP/1.1\r\nHost: %s\r\nAccept: %s\r\n"
                     "X-Plex-Token: %s\r\nX-Plex-Client-Identifier: %s\r\nX-Plex-Product: XREAL Glasses\r\n"
                     "X-Plex-Version: 0.2\r\nX-Plex-Platform: Generic\r\nX-Plex-Device: XREAL One Pro\r\n"
                     "X-Plex-Device-Name: XREAL One Pro\r\nAccept-Language: ru\r\nContent-Length: 0\r\n"
                     "Connection: close\r\n\r\n",
                     method, t.path, path, t.host, accept ? accept : "application/xml", token, client_id);
    if (n <= 0 || n >= (int)sizeof(req) || conn_write(c, req, (size_t)n) != 0) {
        if (c->tls) plex_log("tls: %s handshake/send failed, error %d", t.host, br_ssl_engine_last_error(&c->sc.eng));
        close(c->fd);
        int result = c->interrupted ? -2 : -1;
        free(c);
        return result;
    }

    size_t cap = 64 * 1024, used = 0;
    char *buf = malloc(cap);
    while (buf) {
        if (used + 4096 + 1 > cap) {
            if (cap >= (size_t)max_body + 65536) break;
            char *next = realloc(buf, cap * 2);
            if (!next) break;
            buf = next;
            cap *= 2;
        }
        int got = conn_read(c, buf + used, cap - used - 1);
        if (got <= 0) break;
        used += (size_t)got;
    }
    if (c->tls && br_ssl_engine_last_error(&c->sc.eng) != BR_ERR_OK && !used)
        plex_log("tls: %s error %d", t.host, br_ssl_engine_last_error(&c->sc.eng));
    close(c->fd);
    int interrupted = c->interrupted || (cancel && cancel());
    free(c);
    if (interrupted) { free(buf); return -2; }
    if (!buf) return -1;
    buf[used] = '\0';
    char *head_end = used ? strstr(buf, "\r\n\r\n") : NULL;
    if (!head_end || strncmp(buf, "HTTP/1.", 7)) {
        plex_log("http %s%s: bad reply (%d bytes)", base, path, (int)used);
        free(buf);
        return -1;
    }
    r->status = atoi(buf + 9);
    *head_end = '\0';
    char *body = head_end + 4;
    int len = (int)(used - (size_t)(body - buf));
    len = response_length(buf, body, len);
    if (len < 0 || len > max_body) { free(buf); return -1; }
    memmove(buf, body, (size_t)len);
    buf[len] = '\0';
    r->body = buf;
    r->len = len;
    return 0;
}

static int http_get(const char *base, const char *path, struct http_reply *r, int timeout_ms, int max_body) {
    return http_do("GET", base, path, NULL, r, timeout_ms, max_body, NULL);
}

int plex_connect(void) {
    if (current >= 0) return 0;
    for (int i = 0; i < url_count; i++) {
        struct http_reply r;
        int64_t t0 = now_ms();
        /* a home address answers within a few ms or not at all; the internet one gets time */
        int bridge = yt_mode || torsher_mode || xtorr_mode;
        int timeout = !bridge ? 1500 : url_local[i] ? 900 : 5000;
        if (http_get(urls[i], bridge ? "/status" : "/identity", &r, timeout, 65536) == 0) {
            int status = r.status;
            free(r.body);
            plex_log("server %s: HTTP %d in %d ms", urls[i], status, (int)(now_ms() - t0));
            if (status == 200) {
                current = i;
                if (bridge && !xtorr_mode) plex_log("%s: %s", torsher_mode ? "torsher" : "youtube",
                                     url_local[i] ? "at home, local network" : "away, through the internet");
                return 0;
            }
        } else {
            plex_log("server %s: no answer", urls[i]);
        }
    }
    return -1;
}

static int api_get(const char *path, struct http_reply *r, int timeout_ms) {
    if (plex_connect() != 0) return -1;
    int64_t t0 = now_ms();
    if (http_get(urls[current], path, r, timeout_ms, MAX_BODY) != 0) {
        plex_log("GET %s failed", path);
        current = -1;    /* try the other addresses next time */
        return -1;
    }
    plex_log("GET %s -> %d, %d bytes, %d ms", path, r->status, r->len, (int)(now_ms() - t0));
    if (r->status != 200) {
        free(r->body);
        r->body = NULL;
        return -1;
    }
    return 0;
}

/* --------------------------------------------------------------------- url */

static void url_encode(char *out, size_t size, const char *in) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < size; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
}

/* ---------------------------------------------------------------------- xml */

struct tag {
    const char *start, *end;   /* inside the angle brackets */
    char name[24];
    int closing, self_closing;
};

static const char *next_tag(const char *p, struct tag *t) {
    for (;;) {
        p = strchr(p, '<');
        if (!p) return NULL;
        if (p[1] == '?' || p[1] == '!') {
            const char *e = strchr(p, '>');
            if (!e) return NULL;
            p = e + 1;
            continue;
        }
        break;
    }
    const char *e = p + 1;
    int quote = 0;
    while (*e && (quote || *e != '>')) {
        if (*e == '"') quote = !quote;
        e++;
    }
    if (!*e) return NULL;
    t->start = p + 1;
    t->end = e;
    t->closing = t->start[0] == '/';
    t->self_closing = e[-1] == '/';
    const char *n = t->start + (t->closing ? 1 : 0);
    size_t i = 0;
    while (n < e && *n != ' ' && *n != '/' && *n != '\n' && *n != '\t' && i + 1 < sizeof(t->name)) t->name[i++] = *n++;
    t->name[i] = '\0';
    return e + 1;
}

static void put_utf8(char **o, char *end, unsigned cp) {
    char tmp[4];
    int n;
    if (cp < 0x80) { tmp[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { tmp[0] = (char)(0xc0 | (cp >> 6)); tmp[1] = (char)(0x80 | (cp & 0x3f)); n = 2; }
    else if (cp < 0x10000) {
        tmp[0] = (char)(0xe0 | (cp >> 12)); tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        tmp[2] = (char)(0x80 | (cp & 0x3f)); n = 3;
    } else {
        tmp[0] = (char)(0xf0 | (cp >> 18)); tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); tmp[3] = (char)(0x80 | (cp & 0x3f)); n = 4;
    }
    if (*o + n >= end) return;
    memcpy(*o, tmp, (size_t)n);
    *o += n;
}

/* attribute value with entities decoded; "" when missing */
static int attr(const struct tag *t, const char *name, char *out, size_t size) {
    size_t nl = strlen(name);
    out[0] = '\0';
    for (const char *p = t->start; p + nl + 2 < t->end; p++) {
        if ((p[-1] != ' ' && p[-1] != '\n' && p[-1] != '\t') || strncmp(p, name, nl) || p[nl] != '=' || p[nl + 1] != '"')
            continue;
        const char *v = p + nl + 2;
        char *o = out, *end = out + size - 1;
        while (v < t->end && *v != '"' && o < end) {
            if (*v == '&') {
                const char *semi = v;
                while (semi < t->end && *semi != ';' && semi - v < 10) semi++;
                if (*semi == ';') {
                    if (v[1] == '#') {
                        unsigned cp = v[2] == 'x' ? (unsigned)strtol(v + 3, NULL, 16) : (unsigned)strtol(v + 2, NULL, 10);
                        put_utf8(&o, end, cp);
                    } else if (!strncmp(v, "&amp;", 5)) *o++ = '&';
                    else if (!strncmp(v, "&lt;", 4)) *o++ = '<';
                    else if (!strncmp(v, "&gt;", 4)) *o++ = '>';
                    else if (!strncmp(v, "&quot;", 6)) *o++ = '"';
                    else if (!strncmp(v, "&apos;", 6)) *o++ = '\'';
                    v = semi + 1;
                    continue;
                }
            }
            if (*v == '\n' || *v == '\r' || *v == '\t') { *o++ = ' '; v++; continue; }
            *o++ = *v++;
        }
        *o = '\0';
        return 1;
    }
    return 0;
}

static long attr_long(const struct tag *t, const char *name) {
    char v[32];
    attr(t, name, v, sizeof(v));
    return strtol(v, NULL, 10);
}

static long long attr_ll(const struct tag *t, const char *name) {
    char v[32];
    attr(t, name, v, sizeof(v));
    return strtoll(v, NULL, 10);
}

static void format_duration(char *out, size_t size, int64_t ms) {
    int min = (int)((ms + 30000) / 60000);
    if (min >= 60) snprintf(out, size, "%dh %02dm", min / 60, min % 60);
    else snprintf(out, size, "%d min", min);
}

static void join(char *out, size_t size, const char *a, const char *b) {
    if (!b[0]) return;
    size_t n = strlen(out);
    snprintf(out + n, size - n, "%s%s%s", n ? " · " : "", a, b);
}

static void fill_item(const struct tag *t, struct plex_item *it, const char *list_path) {
    char type[16], v[160];
    memset(it, 0, sizeof(*it));
    attr(t, "type", type, sizeof(type));
    attr(t, "ratingKey", it->rating_key, sizeof(it->rating_key));
    attr(t, "parentRatingKey", it->parent_key, sizeof(it->parent_key));
    it->index = (int)attr_long(t, "index");
    it->year = (int)attr_long(t, "year");
    it->duration_ms = attr_ll(t, "duration");
    it->offset_ms = attr_ll(t, "viewOffset");
    it->viewed = attr_long(t, "viewCount") > 0;
    it->leaves = (int)attr_long(t, "leafCount");
    it->viewed_leaves = (int)attr_long(t, "viewedLeafCount");
    attr(t, "audienceRating", v, sizeof(v));
    if (!v[0]) attr(t, "rating", v, sizeof(v));
    it->rating10 = v[0] ? (int)(strtod(v, NULL) * 10 + 0.5) : 0;

    if (!strcmp(type, "movie")) it->kind = PK_MOVIE;
    else if (!strcmp(type, "show")) it->kind = PK_SHOW;
    else if (!strcmp(type, "season")) it->kind = PK_SEASON;
    else if (!strcmp(type, "episode")) it->kind = PK_EPISODE;
    else if (!strcmp(t->name, "Directory")) it->kind = PK_DIR;
    else it->kind = PK_OTHER;

    attr(t, "title", it->title, sizeof(it->title));
    attr(t, "thumb", it->thumb, sizeof(it->thumb));
    char dur[24] = "";
    if (it->duration_ms > 0) format_duration(dur, sizeof(dur), it->duration_ms);

    if (yt_mode) {
        attr(t, "summary", it->summary, sizeof(it->summary));
        char ch[112];
        attr(t, "grandparentTitle", ch, sizeof(ch));
        join(it->sub, sizeof(it->sub), "", ch);
        if (it->duration_ms > 0) join(it->sub, sizeof(it->sub), "", dur);
        if (!ch[0]) join(it->sub, sizeof(it->sub), "", it->summary);
        if (!strcmp(t->name, "Directory")) it->kind = PK_DIR;
        attr(t, "key", v, sizeof(v));
        if (it->kind == PK_DIR) copy(it->key, sizeof(it->key), v);
        return;
    }
    if (it->kind == PK_EPISODE && list_path && strstr(list_path, "/children")) {
        /* inside its season: the episode itself is the card */
        char ep[140];
        snprintf(ep, sizeof(ep), "%ld. %s", attr_long(t, "index"), it->title);
        copy(it->title, sizeof(it->title), ep);
        join(it->sub, sizeof(it->sub), "", dur);
    } else if (it->kind == PK_EPISODE) {
        char show[112], ep[112];
        attr(t, "grandparentTitle", show, sizeof(show));
        snprintf(ep, sizeof(ep), "S%ld E%ld", attr_long(t, "parentIndex"), attr_long(t, "index"));
        join(it->sub, sizeof(it->sub), "", ep);
        join(it->sub, sizeof(it->sub), "", it->title);
        if (show[0]) copy(it->title, sizeof(it->title), show);
        attr(t, "grandparentThumb", v, sizeof(v));
        if (!v[0]) attr(t, "parentThumb", v, sizeof(v));
        if (v[0]) copy(it->thumb, sizeof(it->thumb), v);
    } else if (it->kind == PK_SEASON) {
        char show[112];
        attr(t, "parentTitle", show, sizeof(show));
        if (list_path && !strstr(list_path, "/children") && show[0]) {
            /* a season outside its show (recently added): name the show */
            char s[112];
            snprintf(s, sizeof(s), "%s", it->title);
            copy(it->title, sizeof(it->title), show);
            join(it->sub, sizeof(it->sub), "", s);
        }
        if (it->leaves) { snprintf(v, sizeof(v), "%d episodes", it->leaves); join(it->sub, sizeof(it->sub), "", v); }
        if (!it->thumb[0]) attr(t, "parentThumb", it->thumb, sizeof(it->thumb));
    } else if (it->kind == PK_SHOW) {
        if (it->year) { snprintf(v, sizeof(v), "%d", it->year); join(it->sub, sizeof(it->sub), "", v); }
        if (it->leaves) { snprintf(v, sizeof(v), "%d episodes", it->leaves); join(it->sub, sizeof(it->sub), "", v); }
    } else {
        if (it->year) { snprintf(v, sizeof(v), "%d", it->year); join(it->sub, sizeof(it->sub), "", v); }
        join(it->sub, sizeof(it->sub), "", dur);
    }

    if (xtorr_mode || iptv_mode) attr(t, "summary", it->sub, sizeof(it->sub));
    if (it->kind == PK_MOVIE || it->kind == PK_EPISODE || it->kind == PK_OTHER) {
        snprintf(it->key, sizeof(it->key), "/library/metadata/%s", it->rating_key);
    } else {
        attr(t, "key", v, sizeof(v));
        if (v[0] == '/') copy(it->key, sizeof(it->key), v);
        else if (list_path) {
            char base[160];
            copy(base, sizeof(base), list_path);
            char *q = strchr(base, '?');
            if (q) *q = '\0';
            snprintf(it->key, sizeof(it->key), "%s/%s", base, v);
        }
    }
}

/* ----------------------------------------------------------------------- api */

int plex_tabs(struct plex_tab *tabs, int max) {
    int n = 0;
    if (iptv_mode) {
        struct http_reply r;
        if (api_get("/library/sections", &r, 8000) != 0) return -1;
        struct tag t;
        for (const char *p = r.body; n < max - 1 && (p = next_tag(p, &t));) {
            if (t.closing || strcmp(t.name, "Directory")) continue;
            attr(&t, "title", tabs[n].title, sizeof(tabs[n].title));
            attr(&t, "key", tabs[n].path, sizeof(tabs[n].path));
            if (tabs[n].title[0] && tabs[n].path[0]) n++;
        }
        free(r.body);
        if (n < max) {
            copy(tabs[n].title, sizeof(tabs[n].title), "Search");
            copy(tabs[n].path, sizeof(tabs[n].path), "@search");
            n++;
        }
        return n;
    }
    if (yt_mode) {
        struct http_reply r;
        if (api_get("/tabs", &r, 8000) != 0) return -1;
        struct tag t;
        for (const char *p = r.body; n < max - 1 && (p = next_tag(p, &t));) {
            if (t.closing || strcmp(t.name, "Directory")) continue;
            attr(&t, "title", tabs[n].title, sizeof(tabs[n].title));
            attr(&t, "key", tabs[n].path, sizeof(tabs[n].path));
            if (tabs[n].title[0] && tabs[n].path[0]) n++;
        }
        free(r.body);
        if (n < max) {
            copy(tabs[n].title, sizeof(tabs[n].title), "Search");
            copy(tabs[n].path, sizeof(tabs[n].path), "@search");
            n++;
        }
        return n;
    }
    if (n < max) {
        copy(tabs[n].title, sizeof(tabs[n].title), "Continue");
        copy(tabs[n].path, sizeof(tabs[n].path), "/hubs/continueWatching/items");
        n++;
    }
    struct http_reply r;
    if (api_get("/library/sections", &r, 6000) == 0) {
        struct tag t;
        for (const char *p = r.body; n < max - 4 && (p = next_tag(p, &t));) {
            if (t.closing || strcmp(t.name, "Directory")) continue;
            char type[16], key[16];
            attr(&t, "type", type, sizeof(type));
            if (strcmp(type, "movie") && strcmp(type, "show")) continue;
            attr(&t, "key", key, sizeof(key));
            attr(&t, "title", tabs[n].title, sizeof(tabs[n].title));
            snprintf(tabs[n].path, sizeof(tabs[n].path), "/library/sections/%s/all?sort=titleSort", key);
            n++;
        }
        free(r.body);
    } else {
        return -1;
    }
    if (!xtorr_mode && n < max - 3) {
        copy(tabs[n].title, sizeof(tabs[n].title), "Recently added");
        copy(tabs[n].path, sizeof(tabs[n].path), "/library/recentlyAdded");
        n++;
    }
    if (n < max) {
        copy(tabs[n].title, sizeof(tabs[n].title), "Search");
        copy(tabs[n].path, sizeof(tabs[n].path), "@search");
        n++;
    }
    if (n < max) {
        copy(tabs[n].title, sizeof(tabs[n].title), "Настройки");
        copy(tabs[n].path, sizeof(tabs[n].path), "@settings");
        n++;
    }
    return n;
}

void plex_search_path(const char *query, char *out, size_t size) {
    char enc[769];
    url_encode(enc, sizeof(enc), query ? query : "");
    if (yt_mode) snprintf(out, size, "/search?q=%s", enc);
    else if (torsher_mode || xtorr_mode || iptv_mode) snprintf(out, size, "/search?query=%s", enc);
    else snprintf(out, size, "/hubs/search?query=%s", enc);
}

void plex_list_reset(struct plex_list *l, const char *path) {
    l->count = 0;
    l->total = -1;
    l->next[0] = '\0';
    copy(l->path, sizeof(l->path), path);
}

void plex_list_free(struct plex_list *l) {
    free(l->items);
    memset(l, 0, sizeof(*l));
}

int plex_list_more(struct plex_list *l, int size) {
    if (l->total >= 0 && l->count >= l->total) return 0;
    int empty_youtube_pages = 0;
again:
    ;
    char path[920];
    if (yt_mode) {
        /* YouTube pages by "next" handles, not by offsets */
        if (l->count > 0 && !l->next[0]) { l->total = l->count; return 0; }
        copy(path, sizeof(path), l->count > 0 ? l->next : l->path);
    } else {
        snprintf(path, sizeof(path), "%s%cX-Plex-Container-Start=%d&X-Plex-Container-Size=%d",
                 l->path, strchr(l->path, '?') ? '&' : '?', l->count, size);
    }
    char requested[sizeof(path)];
    copy(requested, sizeof(requested), path);
    struct http_reply r;
    if (api_get(path, &r, xtorr_mode ? 20000 : 10000) != 0) return -1;
    int depth = 0, added = 0;
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));) {
        if (t.closing) { depth--; continue; }
        if (depth == 0 && !strcmp(t.name, "MediaContainer") && yt_mode) {
            attr(&t, "next", l->next, sizeof(l->next));
            l->total = -1;
        } else if (depth == 0 && !strcmp(t.name, "MediaContainer")) {
            long total = attr_long(&t, "totalSize");
            long sz = attr_long(&t, "size");
            l->total = total > 0 ? (int)total : -2;
            if (total <= 0 && sz < size) l->total = l->count + (int)sz;
        } else if (depth == 1 && (!strcmp(t.name, "Directory") || !strcmp(t.name, "Video"))) {
            if (l->count == l->cap) {
                int cap = l->cap ? l->cap * 2 : 64;
                struct plex_item *next = realloc(l->items, (size_t)cap * sizeof(*next));
                if (!next) break;
                l->items = next;
                l->cap = cap;
            }
            fill_item(&t, &l->items[l->count], l->path);
            if (l->items[l->count].kind != PK_OTHER || !strcmp(t.name, "Video")) {
                l->count++;
                added++;
            }
        }
        if (!t.self_closing) depth++;
    }
    free(r.body);
    if (yt_mode && !l->next[0]) l->total = l->count;
    if (l->total == -2) l->total = added < size ? l->count : -1;
    /* Shorts are deliberately hidden. If a whole YouTube page contains only
     * Shorts, continue until a playable card appears instead of showing an
     * empty tab with no way for the user to request the next page. */
    if (yt_mode && added == 0 && l->next[0] && strcmp(l->next, requested) && ++empty_youtube_pages < 8)
        goto again;
    return added;
}

int plex_details(const char *rating_key, struct plex_details *d) {
    memset(d, 0, sizeof(*d));
    char path[96];
    snprintf(path, sizeof(path), "/library/metadata/%s?includeMarkers=1", rating_key);
    d->intro_start = d->intro_end = d->credits_start = -1;
    struct http_reply r;
    if (api_get(path, &r, 8000) != 0) return -1;
    int depth = 0, found = 0, genres = 0, in_media = 0, parts = 0;
    char genre_line[96] = "", media[48] = "";
    d->audio_sel = d->sub_sel = -1;
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));) {
        if (t.closing) { depth--; continue; }
        if (depth == 1 && !found && (!strcmp(t.name, "Video") || !strcmp(t.name, "Directory"))) {
            found = 1;
            fill_item(&t, &d->item, path);
            attr(&t, "summary", d->summary, sizeof(d->summary));
            char title[112], v[112];
            attr(&t, "title", title, sizeof(title));
            if (d->item.kind == PK_EPISODE) {
                snprintf(d->heading, sizeof(d->heading), "%s - %s", d->item.title, title);
                snprintf(v, sizeof(v), "S%ld E%ld", attr_long(&t, "parentIndex"), attr_long(&t, "index"));
                join(d->info, sizeof(d->info), "", v);
            } else {
                copy(d->heading, sizeof(d->heading), title);
            }
            if (d->item.year) { snprintf(v, sizeof(v), "%d", d->item.year); join(d->info, sizeof(d->info), "", v); }
            if (d->item.duration_ms > 0) { format_duration(v, sizeof(v), d->item.duration_ms); join(d->info, sizeof(d->info), "", v); }
            if (d->item.rating10) { snprintf(v, sizeof(v), "%d.%d", d->item.rating10 / 10, d->item.rating10 % 10); join(d->info, sizeof(d->info), "", v); }
            if (iptv_mode) {
                attr(&t, "details", v, sizeof(v));
                join(d->info, sizeof(d->info), "", v);
                d->favorite = (int)attr_long(&t, "favorite");
            } else if (xtorr_mode) {
                attr(&t, "details", v, sizeof(v));
                join(d->info, sizeof(d->info), "", v);
                const char wiki_source[] = "https://ru.wikipedia.org/?curid=";
                if (attr(&t, "source", v, sizeof(v)) && !strncmp(v, wiki_source, sizeof wiki_source - 1))
                    snprintf(d->attribution, sizeof(d->attribution), "Википедия · CC BY-SA 4.0 · %.72s", v + 8);
                else if (rating_key[0] == 'n' && !strncmp(v, "https://www.imdb.com/", sizeof("https://www.imdb.com/") - 1))
                    snprintf(d->attribution, sizeof(d->attribution), "Cinemeta · %.84s", v + 8);
            }
        } else if (found && depth == 3 && !strcmp(t.name, "Part") && in_media == 1 && !parts++) {
            attr(&t, "id", d->part_id, sizeof(d->part_id));
        } else if (found && depth == 4 && !strcmp(t.name, "Stream") && parts == 1) {
            long type = attr_long(&t, "streamType");
            struct plex_stream *s = NULL;
            int selected = attr_long(&t, "selected") == 1;
            if (type == 2 && d->audio_count < 16) {
                s = &d->audio[d->audio_count];
                if (selected || d->audio_sel < 0) d->audio_sel = selected ? d->audio_count : d->audio_sel;
                d->audio_count++;
            } else if (type == 3 && d->sub_count < 24) {
                s = &d->subs[d->sub_count];
                if (selected) d->sub_sel = d->sub_count;
                d->sub_count++;
            }
            if (s) {
                char title[64], lang[40], codec[16], ch[8];
                attr(&t, "id", s->id, sizeof(s->id));
                attr(&t, "title", title, sizeof(title));
                attr(&t, "language", lang, sizeof(lang));
                attr(&t, "codec", codec, sizeof(codec));
                attr(&t, "channels", ch, sizeof(ch));
                for (char *q = codec; *q; q++) if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 32);
                if (title[0] && lang[0]) snprintf(s->label, sizeof(s->label), "%s %s", lang, title);
                else snprintf(s->label, sizeof(s->label), "%s", title[0] ? title : lang[0] ? lang : "Track");
                if (type == 2 && codec[0]) {
                    size_t n = strlen(s->label);
                    snprintf(s->label + n, sizeof(s->label) - n, " %s%s%s", codec, ch[0] ? " " : "", ch[0] ? (ch[0] == '2' && !ch[1] ? "2.0" : ch[0] == '6' ? "5.1" : ch[0] == '1' && !ch[1] ? "mono" : ch) : "");
                }
            }
        } else if (found && depth == 2 && !strcmp(t.name, "Marker")) {
            char type[16];
            attr(&t, "type", type, sizeof(type));
            long long s = attr_ll(&t, "startTimeOffset"), e = attr_ll(&t, "endTimeOffset");
            if (!strcmp(type, "intro") && d->intro_start < 0 && e > s) { d->intro_start = s; d->intro_end = e; }
            else if (!strcmp(type, "credits") && (d->credits_start < 0 || s < d->credits_start)) d->credits_start = s;
        } else if (found && depth == 2 && !strcmp(t.name, "Genre") && genres < 3) {
            char g[40];
            attr(&t, "tag", g, sizeof(g));
            size_t n = strlen(genre_line);
            snprintf(genre_line + n, sizeof(genre_line) - n, "%s%s", genres ? ", " : "", g);
            genres++;
        } else if (found && depth == 2 && !strcmp(t.name, "Media") && !in_media) {
            char res[16], codec[16];
            attr(&t, "videoResolution", res, sizeof(res));
            attr(&t, "videoCodec", codec, sizeof(codec));
            for (char *c = codec; *c; c++) if (*c >= 'a' && *c <= 'z') *c = (char)(*c - 32);
            snprintf(media, sizeof(media), "%s%s %s", res, (res[0] >= '0' && res[0] <= '9') ? "p" : "", codec);
            in_media = 1;
        } else if (found && depth == 2 && !strcmp(t.name, "Media")) {
            in_media++;   /* other versions of the file: their parts are not used */
        }
        if (!t.self_closing) depth++;
    }
    free(r.body);
    if (!found) return -1;
    if (d->audio_sel < 0 && d->audio_count) d->audio_sel = 0;
    join(d->info, sizeof(d->info), "", genre_line);
    join(d->info, sizeof(d->info), "", media);
    return 0;
}

static uint32_t fnv(const char *s, uint32_t h) {
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

void plex_image_path(const char *thumb, int w, int h, char *out, size_t out_size) {
    char key[340];
    snprintf(key, sizeof(key), "%s@%dx%d", thumb, w, h);
    snprintf(out, out_size, "%s/img/%08x.jpg", PLEX_CACHE, fnv(key, 2166136261u));
}

int plex_image(const char *thumb, int w, int h, char *out, size_t out_size) {
    if (!thumb || !thumb[0]) return -1;
    char key[340];
    snprintf(key, sizeof(key), "%s@%dx%d", thumb, w, h);
    mkdir(PLEX_CACHE, 0755);
    mkdir(PLEX_CACHE "/img", 0755);
    snprintf(out, out_size, "%s/img/%08x.jpg", PLEX_CACHE, fnv(key, 2166136261u));
    if (access(out, R_OK) == 0) return 0;
    char enc[700], path[800];
    if (iptv_mode) {
        snprintf(path, sizeof(path), "%s?w=%d&h=%d", thumb, w, h);
    } else if (yt_mode) {
        snprintf(path, sizeof(path), "%s&w=%d&h=%d", thumb, w, h);
    } else {
        url_encode(enc, sizeof(enc), thumb);
        snprintf(path, sizeof(path), "/photo/:/transcode?width=%d&height=%d&minSize=1&upscale=1&url=%s", w, h, enc);
    }
    struct http_reply r;
    if (api_get(path, &r, 6000) != 0) return -1;
    char tmp[200];
    snprintf(tmp, sizeof(tmp), "%s.part", out);
    FILE *f = fopen(tmp, "wb");
    int ok = f && r.len > 0 && fwrite(r.body, 1, (size_t)r.len, f) == (size_t)r.len;
    if (f && fclose(f) != 0) ok = 0;
    free(r.body);
    if (!ok || rename(tmp, out) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

void plex_new_session(char out[33]) {
    static const char hex[] = "0123456789abcdef";
    unsigned char raw[16] = {0};
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) { (void)!read(fd, raw, sizeof(raw)); close(fd); }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    raw[0] ^= (unsigned char)ts.tv_nsec;
    for (int i = 0; i < 16; i++) { out[i * 2] = hex[raw[i] >> 4]; out[i * 2 + 1] = hex[raw[i] & 15]; }
    out[32] = '\0';
}

/* What the glasses can play: HLS (MPEG-TS) with H.264 or HEVC (x265) 8-bit up to 1080p and AAC stereo.
 * Plex copies a stream that already fits (direct stream) and converts the rest. */
static const char PROFILE[] =
    "add-transcode-target(type=videoProfile&context=streaming&protocol=hls&container=mpegts&videoCodec=h264&audioCodec=aac)"
    "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound&name=video.width&value=1920)"
    "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound&name=video.height&value=1080)"
    "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound&name=video.bitDepth&value=8)"
    "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound&name=video.level&value=42)"
    "+add-limitation(scope=videoAudioCodec&scopeName=aac&type=upperBound&name=audio.channels&value=2)";

static void stream_query(char *out, size_t size, const char *rating_key, const char *session);

/* Plex wants a decision call for the session before start.m3u8 (400 otherwise) */
int plex_prepare_stream(const char *rating_key, const char *session) {
    /* xtorr отдаёт готовый поток: метаданные уже содержат абсолютный адрес Part,
     * решение для сессии не нужно и стоило бы лишнего запроса */
    if ((rating_key[0] == 'x' || rating_key[0] == 'h') && rating_key[1] >= '0' && rating_key[1] <= '9')
        return 0;
    char *path = malloc(4096);
    if (!path) return -1;
    memcpy(path, "/video/:/transcode/universal/decision?", 39);
    stream_query(path + 38, 4096 - 38, rating_key, session);
    struct http_reply r;
    int rc = api_get(path, &r, torsher_mode ? 65000 : 15000);
    free(path);
    if (rc != 0) return -1;
    char code[16] = "";
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));)
        if (!t.closing && !strcmp(t.name, "MediaContainer")) { attr(&t, "generalDecisionCode", code, sizeof(code)); break; }
    plex_log("decision %s: %s", rating_key, code);
    free(r.body);
    return 0;
}

int plex_xtorr_stream(const char *rating_key, char *out, size_t size, int (*cancel)(void)) {
    char path[96];
    snprintf(path, sizeof(path), "/library/metadata/%s?play=1", rating_key);
    struct http_reply r;
    int result = http_do("GET", iptv_mode ? IPTV_SERVER : XTORR_SERVER, path, NULL, &r, 65000, 65536, cancel);
    if (result != 0) return result;
    plex_log("GET %s -> %d, %d bytes", path, r.status, r.len);
    if (r.status != 200) { free(r.body); return -1; }
    struct tag t;
    out[0] = 0;
    for (const char *p = r.body; (p = next_tag(p, &t));) {
        if (t.closing || strcmp(t.name, "Part")) continue;
        attr(&t, "key", out, size);
        break;
    }
    free(r.body);
    return !strncmp(out, "http://127.0.0.1:", 17) ? 0 : -1;
}

void plex_stream_url(char *out, size_t size, const char *rating_key, const char *session) {
    /* ключи xtorr (x7, h2) и IPTV (c1a2b3c4) — готовый поток в метаданных */
    if (xtorr_mode || iptv_mode) {
        char path[160];
        snprintf(path, sizeof path, "/library/metadata/%s", rating_key);
        struct http_reply r;
        if (api_get(path, &r, 8000) == 0) {
            struct tag t;
            for (const char *p = r.body; (p = next_tag(p, &t));) {
                if (t.closing || strcmp(t.name, "Part")) continue;
                char key[512] = "";
                attr(&t, "key", key, sizeof key);
                if (!strncmp(key, "http://", 7)) {
                    snprintf(out, size, "%s", key);
                    free(r.body);
                    plex_log("прямой поток %s -> %s", rating_key, out);
                    return;
                }
            }
            free(r.body);
        }
        plex_log("прямой поток %s: адреса нет, падаю на HLS", rating_key);
    }
    if (!xtorr_mode && !iptv_mode) {
        /* Plex without transcoding whenever the glasses can decode it as-is: h264 up to
         * 1080p. Only 4K and foreign codecs (HEVC/AV1/VC-1) go through the transcode. */
        char path[160];
        snprintf(path, sizeof path, "/library/metadata/%s", rating_key);
        struct http_reply r;
        if (api_get(path, &r, 8000) == 0) {
            struct tag t;
            char res[16] = "", vcodec[16] = "", height[16] = "";
            int direct = 0;
            for (const char *p = r.body; (p = next_tag(p, &t));) {
                if (t.closing) continue;
                if (!strcmp(t.name, "Media")) {
                    attr(&t, "videoResolution", res, sizeof res);
                    attr(&t, "videoCodec", vcodec, sizeof vcodec);
                    attr(&t, "height", height, sizeof height);
                    long h = strtol(height, NULL, 10);
                    if (!(h > 0)) {                       /* some agents only give the string */
                        char *end = NULL;
                        h = strtol(res, &end, 10);
                        if (!strcmp(res, "sd")) h = 480;
                        else if (!(end && *end == 0)) h = 0;   /* "4k" and friends */
                    }
                    direct = (!strcmp(vcodec, "h264") || !strcmp(vcodec, "avc")) && h > 0 && h <= 1080;
                    plex_log("media %s: %s/%s -> %s", rating_key, res, vcodec,
                             direct ? "direct" : "transcode");
                    continue;
                }
                if (strcmp(t.name, "Part") || !direct) continue;
                char key[512] = "";
                attr(&t, "key", key, sizeof key);
                if (!strncmp(key, "http://", 7) || !strncmp(key, "https://", 8)) {
                    snprintf(out, size, "%s", key);
                    free(r.body);
                    plex_log("direct %s -> %s", rating_key, out);
                    return;
                }
                if (key[0] == '/') {
                    snprintf(out, size, "%s%s%cX-Plex-Token=%s", plex_server(), key,
                             strchr(key, '?') ? '&' : '?', token);
                    free(r.body);
                    plex_log("direct %s -> %s", rating_key, out);
                    return;
                }
            }
            free(r.body);
        }
        plex_log("no direct for %s, HLS transcode", rating_key);
    }
    int n = snprintf(out, size, "%s/video/:/transcode/universal/start.m3u8?", plex_server());
    if (n > 0 && (size_t)n < size) stream_query(out + n, size - (size_t)n, rating_key, session);
}

static void stream_query(char *out, size_t size, const char *rating_key, const char *session) {
    char profile[sizeof(PROFILE) * 3], path[64], enc_path[96];
    url_encode(profile, sizeof(profile), PROFILE);
    snprintf(path, sizeof(path), "/library/metadata/%s", rating_key);
    url_encode(enc_path, sizeof(enc_path), path);
    snprintf(out, size,
             "path=%s&mediaIndex=0&partIndex=0&protocol=hls"
             "&fastSeek=1&directPlay=0&directStream=0&directStreamAudio=0&videoQuality=100"
             "&maxVideoBitrate=%d&videoResolution=%s&subtitles=burn&audioBoost=100&location=%s"
             "&session=%s&X-Plex-Session-Identifier=%s&X-Plex-Client-Identifier=%s"
             "&X-Plex-Product=XREAL%%20Glasses&X-Plex-Platform=Generic&X-Plex-Device=XREAL%%20One%%20Pro"
             "&X-Plex-Client-Profile-Extra=%s&X-Plex-Token=%s",
             enc_path, low_memory && bitrate > 4000 ? 4000 : bitrate, low_memory ? "1280x720" : resolution,
             (!strncmp(plex_server(), "http://192.168.", 15) || !strncmp(plex_server(), "http://10.", 10)) ? "lan" : "wan",
             session, session, client_id, profile, token);
}

void plex_timeline(const char *rating_key, const char *state, int64_t time_ms, int64_t duration_ms,
                   const char *session) {
    char path[400];
    snprintf(path, sizeof(path),
             "/:/timeline?ratingKey=%s&key=%%2Flibrary%%2Fmetadata%%2F%s&state=%s&time=%lld&duration=%lld"
             "&X-Plex-Session-Identifier=%s",
             rating_key, rating_key, state, (long long)time_ms, (long long)duration_ms, session);
    struct http_reply r;
    if (current >= 0 && http_get(urls[current], path, &r, 1500, 65536) == 0) {
        plex_log("timeline %s %s %lld/%lld -> %d", rating_key, state, (long long)time_ms, (long long)duration_ms, r.status);
        free(r.body);
    }
}

void plex_scrobble(const char *rating_key) {
    char path[160];
    snprintf(path, sizeof(path), "/:/scrobble?identifier=com.plexapp.plugins.library&key=%s", rating_key);
    struct http_reply r;
    if (api_get(path, &r, 3000) == 0) {
        plex_log("scrobble %s -> %d", rating_key, r.status);
        free(r.body);
    }
}

void plex_stop(const char *session) {
    char path[160];
    snprintf(path, sizeof(path), "/video/:/transcode/universal/stop?session=%s", session);
    struct http_reply r;
    if (current >= 0 && http_get(urls[current], path, &r, 1500, 65536) == 0) free(r.body);
}

/* ------------------------------------------------------------------- sign-in */

/* a 4-character code for plex.tv/link */
int plex_pin_create(char *code, size_t code_size, long *id) {
    ensure_client_id();
    token[0] = '\0';
    struct http_reply r;
    if (http_do("POST", "https://plex.tv", "/api/v2/pins?strong=false", NULL, &r, 12000, 65536, NULL) != 0) return -1;
    int ok = -1;
    struct tag t;
    for (const char *p = r.body; r.status < 300 && (p = next_tag(p, &t));) {
        if (t.closing || strcmp(t.name, "pin")) continue;
        attr(&t, "code", code, code_size);
        *id = attr_long(&t, "id");
        ok = code[0] && *id > 0 ? 0 : -1;
        break;
    }
    plex_log("pin: HTTP %d code %s", r.status, ok == 0 ? code : "-");
    free(r.body);
    return ok;
}

/* plex.tv's picture of a QR code for the same link */
int plex_pin_qr(const char *code, char *out, size_t out_size) {
    char path[64];
    snprintf(path, sizeof(path), "/api/v2/pins/qr/%s", code);
    struct http_reply r;
    if (http_do("GET", "https://plex.tv", path, "image/png", &r, 8000, 1 << 20, NULL) != 0) return -1;
    int ok = -1;
    if (r.status == 200 && r.len > 8) {
        mkdir(PLEX_CACHE, 0755);
        snprintf(out, out_size, "%s/qr.png", PLEX_CACHE);
        FILE *f = fopen(out, "wb");
        if (f) {
            ok = fwrite(r.body, 1, (size_t)r.len, f) == (size_t)r.len ? 0 : -1;
            fclose(f);
        }
    }
    free(r.body);
    return ok;
}

/* 1 = signed in, 0 = not yet, -1 = error / expired */
int plex_pin_check(long id) {
    char path[64], value[64] = "";
    snprintf(path, sizeof(path), "/api/v2/pins/%ld", id);
    struct http_reply r;
    if (http_do("GET", "https://plex.tv", path, NULL, &r, 8000, 65536, NULL) != 0) return 0;   /* network hiccup: keep waiting */
    int result = r.status == 404 ? -1 : 0;
    struct tag t;
    for (const char *p = r.body; r.status == 200 && (p = next_tag(p, &t));) {
        if (t.closing || strcmp(t.name, "pin")) continue;
        attr(&t, "authToken", value, sizeof(value));
        break;
    }
    free(r.body);
    if (value[0]) {
        copy(token, sizeof(token), value);
        plex_log("pin: signed in");
        result = 1;
    }
    return result;
}

static int private_addr(const char *a, int docker) {
    if (!strncmp(a, "192.168.", 8) || !strncmp(a, "10.", 3)) return !docker;
    if (!strncmp(a, "172.", 4)) {
        int second = atoi(a + 4);
        if (second >= 16 && second <= 31) return docker;
    }
    return 0;
}

/* the owned server's plain-HTTP addresses from plex.tv: home LAN first, then the public
 * address, container-internal 172.16/12 ones last; saved to the conf */
int plex_discover(void) {
    if (!token[0]) return -1;
    struct http_reply r;
    if (http_do("GET", "https://clients.plex.tv", "/api/v2/resources?includeHttps=0&includeRelay=0", NULL, &r,
                12000, 1 << 20, NULL) != 0 || r.status != 200) {
        if (r.body) free(r.body);
        return -1;
    }
    char found[MAX_URLS * 3][64];
    int kind[MAX_URLS * 3], n = 0, in_server = 0, have_server = 0;
    char server_token[64] = "", name[64] = "";
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));) {
        if (!strcmp(t.name, "resource")) {
            if (t.closing) { if (in_server) have_server = 1; in_server = 0; continue; }
            if (have_server) break;
            char provides[64], owned[4];
            attr(&t, "provides", provides, sizeof(provides));
            attr(&t, "owned", owned, sizeof(owned));
            in_server = strstr(provides, "server") && owned[0] == '1';
            if (in_server) {
                attr(&t, "accessToken", server_token, sizeof(server_token));
                attr(&t, "name", name, sizeof(name));
            }
        } else if (in_server && !t.closing && !strcmp(t.name, "connection") && n < MAX_URLS * 3) {
            char proto[8], address[48], relay[4], local[4];
            attr(&t, "protocol", proto, sizeof(proto));
            attr(&t, "address", address, sizeof(address));
            attr(&t, "relay", relay, sizeof(relay));
            attr(&t, "local", local, sizeof(local));
            if (strcmp(proto, "http") || relay[0] == '1' || !address[0] || strchr(address, ':')) continue;
            snprintf(found[n], sizeof(found[n]), "http://%s:%ld", address, attr_long(&t, "port"));
            kind[n] = private_addr(address, 0) ? 0 : private_addr(address, 1) ? 2 : 1;
            n++;
        }
    }
    free(r.body);
    if (!n) {
        plex_log("discover: no owned server with an http address");
        return -1;
    }
    url_count = 0;
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < n && url_count < MAX_URLS; i++)
            if (kind[i] == k) copy(urls[url_count++], sizeof(urls[0]), found[i]);
    if (server_token[0]) copy(token, sizeof(token), server_token);
    current = -1;
    plex_log("discover: server %s, %d addresses, first %s", name, url_count, urls[0]);
    return save_conf();
}

int plex_next_episode(const struct plex_item *ep, char *rating_key, size_t size) {
    if (!ep->parent_key[0]) return -1;
    char path[96];
    snprintf(path, sizeof(path), "/library/metadata/%s/children", ep->parent_key);
    struct plex_list l;
    memset(&l, 0, sizeof(l));
    plex_list_reset(&l, path);
    while (plex_list_more(&l, 100) > 0) {}
    int found = -1;
    for (int i = 0; i < l.count; i++) {
        if (!strcmp(l.items[i].rating_key, ep->rating_key) && i + 1 < l.count) {
            copy(rating_key, size, l.items[i + 1].rating_key);
            found = 0;
            break;
        }
    }
    plex_list_free(&l);
    if (found == 0) return 0;
    /* last of the season: first episode of the next season */
    struct http_reply r;
    snprintf(path, sizeof(path), "/library/metadata/%s", ep->parent_key);
    if (api_get(path, &r, 6000) != 0) return -1;
    char show[16] = "";
    long season = 0;
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));)
        if (!t.closing && !strcmp(t.name, "Directory")) {
            attr(&t, "parentRatingKey", show, sizeof(show));
            season = attr_long(&t, "index");
            break;
        }
    free(r.body);
    if (!show[0]) return -1;
    snprintf(path, sizeof(path), "/library/metadata/%s/children", show);
    memset(&l, 0, sizeof(l));
    plex_list_reset(&l, path);
    while (plex_list_more(&l, 100) > 0) {}
    char next_season[96] = "";
    long next_index = LONG_MAX;
    for (int i = 0; i < l.count; i++) {
        if (l.items[i].kind == PK_SEASON && l.items[i].index > season && l.items[i].index < next_index) {
            next_index = l.items[i].index;
            copy(next_season, sizeof(next_season), l.items[i].key);
        }
    }
    plex_list_free(&l);
    if (!next_season[0]) return -1;
    memset(&l, 0, sizeof(l));
    plex_list_reset(&l, next_season);
    plex_list_more(&l, 100);
    long first_episode = LONG_MAX;
    for (int i = 0; i < l.count; i++) {
        if (l.items[i].kind == PK_EPISODE && l.items[i].index < first_episode) {
            first_episode = l.items[i].index;
            copy(rating_key, size, l.items[i].rating_key);
            found = 0;
        }
    }
    plex_list_free(&l);
    return found;
}

/* several /photo/:/transcode requests in parallel on plain HTTP: the server converts
 * them at the same time, so a page of posters costs about one round trip */
int plex_images(const char *const *thumbs, int n, int w, int h, char (*files)[200]) {
    enum { MAXP = 12 };
    if (n > MAXP) n = MAXP;
    if (plex_connect() != 0) return -1;
    struct target t;
    if (parse_base(urls[current], &t) != 0 || t.tls) return -1;
    struct job { int fd, state; char *buf; size_t used, cap; char req[1400]; size_t sent, len; } jobs[MAXP];
    int64_t deadline = now_ms() + 8000;
    int got = 0, active = 0;
    struct sockaddr_in addr;
    int resolved = 0;
    mkdir(PLEX_CACHE, 0755);
    mkdir(PLEX_CACHE "/img", 0755);
    for (int i = 0; i < n; i++) {
        struct job *j = &jobs[i];
        memset(j, 0, sizeof(*j));
        j->fd = -1;
        char key[340];
        snprintf(key, sizeof(key), "%s@%dx%d", thumbs[i], w, h);
        snprintf(files[i], 200, "%s/img/%08x.jpg", PLEX_CACHE, fnv(key, 2166136261u));
        if (!thumbs[i][0]) { files[i][0] = '\0'; continue; }
        if (access(files[i], R_OK) == 0) { got++; continue; }
        char enc[700], target[800];
        if (iptv_mode) {
            snprintf(target, sizeof(target), "%s?w=%d&h=%d", thumbs[i], w, h);
        } else if (yt_mode) {
            snprintf(target, sizeof(target), "%s&w=%d&h=%d", thumbs[i], w, h);
        } else {
            url_encode(enc, sizeof(enc), thumbs[i]);
            snprintf(target, sizeof(target), "/photo/:/transcode?width=%d&height=%d&minSize=1&upscale=1&url=%s", w, h, enc);
        }
        j->len = (size_t)snprintf(j->req, sizeof(j->req),
                                  "GET %s%s HTTP/1.1\r\n"
                                  "Host: %s:%d\r\nX-Plex-Token: %s\r\nX-Plex-Client-Identifier: %s\r\nConnection: close\r\n\r\n",
                                  t.path, target, t.host, t.port, token, client_id);
        if (j->len >= sizeof j->req || now_ms() >= deadline) continue;
        if (!resolved) resolved = resolve(&t, &addr) == 0 ? 1 : -1;
        if (resolved < 0 || now_ms() >= deadline) continue;
        j->fd = socket(AF_INET, SOCK_STREAM, 0);
        if (j->fd < 0) continue;
        fcntl(j->fd, F_SETFL, fcntl(j->fd, F_GETFL, 0) | O_NONBLOCK);
        if (connect(j->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS) { close(j->fd); j->fd = -1; continue; }
        j->state = 1;   /* connecting / sending */
        active++;
    }
    while (active > 0 && now_ms() < deadline) {
        struct pollfd p[MAXP];
        int map[MAXP], np = 0;
        for (int i = 0; i < n; i++)
            if (jobs[i].fd >= 0) { p[np].fd = jobs[i].fd; p[np].events = jobs[i].state == 1 ? POLLOUT : POLLIN; p[np].revents = 0; map[np++] = i; }
        int64_t left = deadline - now_ms();
        if (left <= 0) break;
        int ready = poll(p, (nfds_t)np, (int)left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        for (int k = 0; k < np; k++) {
            struct job *j = &jobs[map[k]];
            if (!p[k].revents) continue;
            int done = 0;
            if (j->state == 1) {
                ssize_t s = send(j->fd, j->req + j->sent, j->len - j->sent, MSG_NOSIGNAL);
                if (s < 0 && errno != EAGAIN) done = -1;
                else if (s > 0 && (j->sent += (size_t)s) == j->len) j->state = 2;
            } else {
                if (j->used + 8192 > j->cap) {
                    j->cap = j->cap ? j->cap * 2 : 65536;
                    size_t max_cap = iptv_mode ? 600 * 1024 : (1 << 21);
                    char *nb = j->cap <= max_cap ? realloc(j->buf, j->cap) : NULL;
                    if (!nb) done = -1; else j->buf = nb;
                }
                if (!done) {
                    ssize_t rd = read(j->fd, j->buf + j->used, j->cap - j->used - 1);
                    if (rd > 0) j->used += (size_t)rd;
                    else if (rd == 0) done = 1;
                    else if (errno != EAGAIN) done = -1;
                }
            }
            if (!done) continue;
            close(j->fd);
            j->fd = -1;
            active--;
            if (done == 1) j->buf[j->used] = 0;
            if (done == 1 && j->used > 12 && !strncmp(j->buf, "HTTP/1.", 7) && atoi(j->buf + 9) == 200) {
                char *body = strstr(j->buf, "\r\n\r\n");
                if (body) {
                    *body = '\0';
                    body += 4;
                    int len = (int)(j->used - (size_t)(body - j->buf));
                    len = response_length(j->buf, body, len);
                    if (len <= 0) continue;
                    char tmp[220];
                    snprintf(tmp, sizeof(tmp), "%s.part", files[map[k]]);
                    FILE *f = fopen(tmp, "wb");
                    int ok = 0;
                    if (f) {
                        ok = fwrite(body, 1, (size_t)len, f) == (size_t)len;
                        if (fclose(f) != 0) ok = 0;   /* f is gone either way */
                    }
                    if (ok && rename(tmp, files[map[k]]) == 0) got++;
                    else unlink(tmp);
                }
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (jobs[i].fd >= 0) close(jobs[i].fd);
        free(jobs[i].buf);
        if (access(files[i], R_OK) != 0) files[i][0] = '\0';
    }
    return got;
}

/* ------------------------------------------------------------------- YouTube */

/* youtube.conf (URL=http://nas:27200 lines); without it the Plex server's addresses
 * with port 27200: the service runs on the same NAS */
static int yt_init(void) {
    const char *yt_conf = getenv("XREAL_YT_CONF");
    FILE *f = fopen((yt_conf && yt_conf[0]) ? yt_conf : YT_CONF, "r");
    char line[256];
    /* LOCAL= (home network) addresses are tried first, then INTERNET= ones; an old-style URL=
     * counts as local when its host is a private address */
    char remote[MAX_URLS][64];
    int remote_count = 0;
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n ")] = '\0';
            char *eq = strchr(line, '=');
            if (!eq || line[0] == '#' || strncmp(eq + 1, "http://", 7)) continue;
            *eq = '\0';
            const char *v = eq + 1, *h = v + 7;
            int local;
            if (!strcmp(line, "LOCAL")) local = 1;
            else if (!strcmp(line, "INTERNET")) local = 0;
            else if (!strcmp(line, "URL"))
                local = !strncmp(h, "127.", 4) || !strncmp(h, "192.168.", 8) || !strncmp(h, "10.", 3) || !strncmp(h, "169.254.", 8) ||
                        (!strncmp(h, "172.", 4) && atoi(h + 4) >= 16 && atoi(h + 4) <= 31);
            else continue;
            if (local && url_count < MAX_URLS) { url_local[url_count] = 1; copy(urls[url_count++], sizeof(urls[0]), v); }
            else if (!local && remote_count < MAX_URLS) copy(remote[remote_count++], sizeof(remote[0]), v);
        }
        fclose(f);
        for (int i = 0; i < remote_count && url_count < MAX_URLS; i++) {
            url_local[url_count] = 0;
            copy(urls[url_count++], sizeof(urls[0]), remote[i]);
        }
    }
    if (!url_count && (f = fopen(PLEX_CONF, "r"))) {
        while (fgets(line, sizeof(line), f) && url_count < MAX_URLS) {
            line[strcspn(line, "\r\n")] = '\0';
            if (strncmp(line, "URL=http://", 11)) continue;
            char host[64];
            copy(host, sizeof(host), line + 11);
            char *colon = strchr(host, ':');
            if (colon) *colon = '\0';
            if (!strncmp(host, "172.", 4)) continue;   /* container-internal */
            url_local[url_count] = !strncmp(host, "192.168.", 8) || !strncmp(host, "10.", 3);
            snprintf(urls[url_count++], sizeof(urls[0]), "http://%s:27200", host);
        }
        fclose(f);
    }
    int locals = 0;
    for (int i = 0; i < url_count; i++) locals += url_local[i];
    plex_log("youtube: %d home + %d internet addresses", locals, url_count - locals);
    return url_count ? 0 : -1;
}

/* torsher.conf (LOCAL=/INTERNET=/URL= lines pointing to xreal-bridge's /torsher endpoint);
 * without it, reuses youtube.conf addresses with /torsher appended. */
static int torsher_init(void) {
    copy(token, sizeof(token), "torsher");
    FILE *f = fopen(TORSHER_CONF, "r");
    char line[256];
    char remote[MAX_URLS][128];
    int remote_count = 0;
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n ")] = '\0';
            char *eq = strchr(line, '=');
            if (!eq || line[0] == '#' || strncmp(eq + 1, "http://", 7)) continue;
            *eq = '\0';
            const char *v = eq + 1, *h = v + 7;
            int local;
            if (!strcmp(line, "LOCAL")) local = 1;
            else if (!strcmp(line, "INTERNET")) local = 0;
            else if (!strcmp(line, "URL"))
                local = !strncmp(h, "192.168.", 8) || !strncmp(h, "10.", 3) || !strncmp(h, "169.254.", 8) ||
                        (!strncmp(h, "172.", 4) && atoi(h + 4) >= 16 && atoi(h + 4) <= 31);
            else continue;
            if (local && url_count < MAX_URLS) { url_local[url_count] = 1; copy(urls[url_count++], sizeof(urls[0]), v); }
            else if (!local && remote_count < MAX_URLS) copy(remote[remote_count++], sizeof(remote[0]), v);
        }
        fclose(f);
        for (int i = 0; i < remote_count && url_count < MAX_URLS; i++) {
            url_local[url_count] = 0;
            copy(urls[url_count++], sizeof(urls[0]), remote[i]);
        }
    }
    if (!url_count && yt_init() == 0) {
        for (int i = 0; i < url_count; i++) {
            size_t len = strlen(urls[i]);
            while (len && urls[i][len - 1] == '/') urls[i][--len] = '\0';
            if (len + 8 < sizeof(urls[0])) strcat(urls[i], "/torsher");
        }
    }
    int locals = 0;
    for (int i = 0; i < url_count; i++) locals += url_local[i];
    plex_log("torsher: %d home + %d internet addresses", locals, url_count - locals);
    return url_count ? 0 : -1;
}

static int yt_attr_get(const char *path, const char *tagname, const char *name, char *out, size_t size, int timeout) {
    struct http_reply r;
    out[0] = '\0';
    if (api_get(path, &r, timeout) != 0) return -1;
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));)
        if (!t.closing && !strcmp(t.name, tagname)) { attr(&t, name, out, size); break; }
    free(r.body);
    return 0;
}

int plex_yt_signed_in(void) {
    char v[8];
    if (yt_attr_get("/status", "Status", "signedIn", v, sizeof(v), 6000) != 0) return -1;
    return v[0] == '1';
}

int plex_yt_signin_start(char *code, size_t size) {
    if (yt_attr_get("/signin/start", "Signin", "code", code, size, 15000) != 0) return -1;
    return code[0] ? 0 : -1;
}

int plex_yt_signin_poll(void) {
    char v[16];
    if (yt_attr_get("/signin/poll", "Signin", "state", v, sizeof(v), 15000) != 0) return 0;
    if (!strcmp(v, "done")) return 1;
    if (!strcmp(v, "expired") || !strcmp(v, "none")) return -1;
    return 0;
}

int plex_yt_play_url(const char *video_id, char *url, size_t size, char *audio, size_t audio_size, struct plex_details *details) {
    char path[64], v[200] = "", a[200] = "";
    snprintf(path, sizeof(path), "/play/%s%s", video_id, low_memory ? "?max=720" : "");
    struct http_reply r;
    if (api_get(path, &r, 60000) != 0) return -1;
    details->skip_count = 0;
    struct tag t;
    for (const char *p = r.body; (p = next_tag(p, &t));) {
        if (!t.closing && !strcmp(t.name, "Skip") && details->skip_count < 64) {
            int64_t start = attr_ll(&t, "start"), end = attr_ll(&t, "end");
            if (start >= 0 && end > start) {
                details->skips[details->skip_count].start = start;
                details->skips[details->skip_count++].end = end;
            }
        }
        if (!t.closing && !strcmp(t.name, "Play")) {
            attr(&t, "video", v, sizeof(v));
            attr(&t, "audio", a, sizeof(a));
        }
    }
    free(r.body);
    if (!v[0]) return -1;
    snprintf(url, size, "%s%s", plex_server(), v);
    if (a[0]) snprintf(audio, audio_size, "%s%s", plex_server(), a);
    else if (audio_size) audio[0] = '\0';
    return 0;
}

void plex_yt_details(const struct plex_item *it, struct plex_details *d) {
    memset(d, 0, sizeof(*d));
    d->item = *it;
    d->intro_start = d->intro_end = d->credits_start = -1;
    copy(d->heading, sizeof(d->heading), it->title);
    copy(d->info, sizeof(d->info), it->sub);
    copy(d->summary, sizeof(d->summary), it->summary);
    char path[80];
    snprintf(path, sizeof(path), "/prepare/%s", it->rating_key);
    struct http_reply reply;
    if (api_get(path, &reply, 1000) == 0) free(reply.body);
}

static int put_part(const char *part, const char *query) {
    if (!part[0] || plex_connect() != 0) return -1;
    char path[160];
    snprintf(path, sizeof(path), "/library/parts/%s?%s&allParts=1", part, query);
    struct http_reply r;
    if (http_do("PUT", urls[current], path, NULL, &r, 6000, 65536, NULL) != 0) return -1;
    int ok = r.status == 200 ? 0 : -1;
    plex_log("PUT %s -> %d", path, r.status);
    free(r.body);
    return ok;
}

int plex_select_audio(struct plex_details *d, int index) {
    if (index < 0 || index >= d->audio_count) return -1;
    char q[48];
    snprintf(q, sizeof(q), "audioStreamID=%s", d->audio[index].id);
    if (put_part(d->part_id, q) != 0) return -1;
    d->audio_sel = index;
    return 0;
}

int plex_select_subtitle(struct plex_details *d, int index) {
    char q[48];
    snprintf(q, sizeof(q), "subtitleStreamID=%s", index >= 0 && index < d->sub_count ? d->subs[index].id : "0");
    if (put_part(d->part_id, q) != 0) return -1;
    d->sub_sel = index >= 0 && index < d->sub_count ? index : -1;
    return 0;
}


int plex_iptv_fav(const char *rating_key, int on) {
    char path[160];
    snprintf(path, sizeof path, "/fav?id=%s&on=%d", rating_key, on ? 1 : 0);
    struct http_reply r;
    if (api_get(path, &r, 8000) != 0) return -1;
    free(r.body);
    plex_log("iptv fav %s -> %d", rating_key, on);
    return 0;
}
