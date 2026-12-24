/* xreal_jpegd REQUEST_FD REPLY_FD PIXELS_FD [MAX_W MAX_H]: decodes baseline 4:2:0 JPEG files with the
 * CODA9 block of the SoC (VDEC payload type 26) and leaves RGB565 in PIXELS_FD (a shared
 * file). One int32 reply per request: 0 done, <0 the caller decodes the file itself.
 *
 * Ends when the request pipe closes or after 5 s without work, always through Stop/Release: a process that dies with
 * a job in flight can take mpp_service, and with it the picture, down. */
#define _GNU_SOURCE
#include <arm_neon.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "jpegd.h"

static int max_w = 1280, max_h = 1536;   /* the channel's buffers are sized for this */
enum { MIN_SIDE = 64, MAX_FILE = 6 << 20, PT_JPEG = 26, IDLE_MS = 5000 };

struct frame_metadata {
    uint32_t flags, width, height, format;
    uint8_t *planes[3];
    uint8_t firmware[0x70 - 0x28];
    uint32_t stride_y, stride_uv;
};
struct decoder_frame {
    uint64_t index;
    int64_t pts;
    uint64_t size, physical_address;
    uint8_t *contiguous;
    void *firmware;
    struct frame_metadata *metadata;
};
struct __attribute__((packed)) vdec_stream {
    uint32_t size, reserved;
    int64_t pts;
    uint32_t end_of_frame, end_of_stream, display;
    const uint8_t *data;
    uint32_t tail[7];
};
_Static_assert(sizeof(struct decoder_frame) == 56, "decoder frame ABI");

/* ------------------------------------------------------------- vendor library */

/* The codec library only knows H.264/HEVC and finds the MPI calls with dlsym: this one
 * changes the payload type on the way into CreateChn and SetChnParam. */
typedef int (*chn_call)(int, uint32_t *);
static chn_call real_create, real_param;
static int create_jpeg(int chn, uint32_t *attr) { attr[0] = PT_JPEG; return real_create(chn, attr); }
static int param_jpeg(int chn, uint32_t *param) { param[0] = PT_JPEG; return real_param(chn, param); }

__attribute__((visibility("default"))) void *dlsym(void *handle, const char *name) {
    static void *(*next)(void *, const char *);
    if (!next) *(void **)&next = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    void *p = next(handle, name);
    if (p && !strcmp(name, "AR_MPI_VDEC_CreateChn")) { *(void **)&real_create = p; return (void *)create_jpeg; }
    if (p && !strcmp(name, "AR_MPI_VDEC_SetChnParam")) { *(void **)&real_param = p; return (void *)param_jpeg; }
    return p;
}

static void *codec;
static int (*codec_stop)(void *), (*codec_release)(void *);
static int (*frame_get)(void *, struct decoder_frame *, int), (*frame_put)(void *, struct decoder_frame *);
static int (*stream_send)(int, const struct vdec_stream *, int);

/* The library maps the pictures uncached, which makes reading one ~50 times slower than
 * decoding it: map the same memory cached (the pool is small and fixed) and invalidate. */
static void *(*map_cached)(uint64_t, uint32_t);
static int (*unmap)(void *, uint32_t), (*invalidate)(uint64_t, uint32_t);
static struct { uint64_t pa; uint32_t size; uint8_t *virt; } maps[16];
static int map_count;

static uint8_t *cached_base(uint64_t pa, uint64_t size) {
    if (!map_cached || !unmap || !invalidate || pa < 0x33000000ULL || !size || size > 64u << 20) return NULL;
    uint8_t *v = NULL;
    for (int i = 0; i < map_count && !v; i++) if (maps[i].pa == pa && maps[i].size == size) v = maps[i].virt;
    if (!v) {
        if (map_count == 16) return NULL;
        v = map_cached(pa, (uint32_t)size);
        if (!v || v == (void *)-1) return NULL;
        maps[map_count].pa = pa;
        maps[map_count].size = (uint32_t)size;
        maps[map_count++].virt = v;
    }
    return invalidate(pa, (uint32_t)size) == 0 ? v : NULL;
}

static int codec_open(void) {
    void *lib = dlopen("/usrdata/pilot/bin/libxrlinux_codec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) { fprintf(stderr, "jpegd: %s\n", dlerror()); return -1; }
    int (*create)(void **), (*start)(void *, int, int, int, int, int, int, int, int);
    *(void **)&create = dlsym(lib, "XrlinuxCodecCreateDecoder");
    *(void **)&start = dlsym(lib, "XrlinuxCodecStart");
    *(void **)&codec_stop = dlsym(lib, "XrlinuxCodecStop");
    *(void **)&codec_release = dlsym(lib, "XrlinuxCodecRelease");
    *(void **)&frame_get = dlsym(lib, "XrlinuxCodecAcquireFrameBuffer");
    *(void **)&frame_put = dlsym(lib, "XrlinuxCodecReleaseFrameBuffer");
    if (!create || !start || !codec_stop || !codec_release || !frame_get || !frame_put) return -1;
    if (create(&codec) != 0 || !codec) return -1;
    if (start(codec, 1, 3, max_w, max_h, 5000000, 30, 5, 1) != 0) { codec_release(codec); codec = NULL; return -1; }
    *(void **)&stream_send = dlsym(RTLD_DEFAULT, "AR_MPI_VDEC_SendStream");
    void *hal = dlopen("/usr/lib/libhal_sys.so", RTLD_LAZY | RTLD_GLOBAL);
    if (hal) {
        *(void **)&map_cached = dlsym(hal, "ar_hal_sys_mmap_cache");
        *(void **)&unmap = dlsym(hal, "ar_hal_sys_munmap");
        *(void **)&invalidate = dlsym(hal, "ar_hal_sys_mmz_invalid_cache_pa");
    }
    if (!real_create || !stream_send) { codec_stop(codec); codec_release(codec); codec = NULL; return -1; }
    return 0;
}

/* ------------------------------------------------------------------ the file */

/* Accepts only what the block was tried with: a complete baseline 8-bit 4:2:0 YCbCr file
 * with one scan. Returns the length up to and including EOI, 0 = not for the hardware. */
static size_t jpeg_check(const uint8_t *b, size_t n, int *w, int *h) {
    size_t i = 2;
    int frame = 0, quant = 0, quant_used = 0, huff_dc = 0, huff_ac = 0;
    if (n < 256 || b[0] != 0xff || b[1] != 0xd8) return 0;
    for (;;) {
        if (i + 4 > n || b[i] != 0xff) return 0;
        int m = b[i + 1];
        if (m == 0xff) { i++; continue; }
        if (m < 0xc0 || (m >= 0xd0 && m <= 0xd9)) return 0;
        size_t len = (size_t)b[i + 2] << 8 | b[i + 3];
        const uint8_t *p = b + i + 4;
        if (len < 2 || i + 2 + len > n) return 0;
        size_t body = len - 2;
        if (m == 0xdb) {                                      /* quantisation: 8-bit tables */
            if (!body || body % 65) return 0;
            for (size_t k = 0; k < body; k += 65) {
                if (p[k] > 3) return 0;
                for (int q = 1; q <= 64; q++) if (!p[k + q]) return 0;
                quant |= 1 << p[k];
            }
        } else if (m == 0xc4) {                               /* Huffman tables */
            size_t k = 0;
            while (k < body) {
                if (k + 17 > body || (p[k] & 0xee)) return 0;
                int ac = p[k] >> 4, id = p[k] & 1, code = 0;
                size_t count = 0;
                for (int l = 1; l <= 16; l++) {
                    count += p[k + l];
                    code = (code + p[k + l]) << 1;
                    if (code > 2 << l) return 0;
                }
                if (!count || count > (ac ? 162u : 12u) || k + 17 + count > body) return 0;
                for (size_t v = 0; v < count; v++) {
                    int sym = p[k + 17 + v];
                    if (ac ? (sym & 15) > 10 || (!(sym & 15) && sym && sym != 0xf0) : sym > 11) return 0;
                }
                if (ac) huff_ac |= 1 << id; else huff_dc |= 1 << id;
                k += 17 + count;
            }
        } else if (m == 0xc0) {
            if (frame || body != 15 || p[0] != 8 || p[5] != 3) return 0;
            *h = p[1] << 8 | p[2];
            *w = p[3] << 8 | p[4];
            if (*w < MIN_SIDE || *h < MIN_SIDE || *w > max_w || *h > max_h) return 0;
            if (p[7] != 0x22 || p[10] != 0x11 || p[13] != 0x11) return 0;
            for (int c = 0; c < 3; c++) { if (p[8 + c * 3] > 3) return 0; quant_used |= 1 << p[8 + c * 3]; }
            frame = 1;
        } else if (m > 0xc0 && m < 0xd0) {
            return 0;                                         /* progressive, arithmetic, ... */
        } else if (m == 0xee) {
            if (body >= 12 && !memcmp(p, "Adobe", 5) && p[11] != 1) return 0;
        } else if (m == 0xdd) {
            if (body != 2 || p[0] || p[1]) return 0;          /* restart intervals: not tried */
        } else if (m == 0xda) {
            if (!frame || (quant_used & ~quant) || body != 10 || p[0] != 3 || p[7] != 0 || p[8] != 63 || p[9] != 0) return 0;
            for (int c = 0; c < 3; c++) {
                int t = p[2 + c * 2];
                if ((t & 0xee) || !(huff_dc >> (t >> 4) & 1) || !(huff_ac >> (t & 1) & 1)) return 0;
            }
            i += 2 + len;
            break;
        }
        i += 2 + len;
    }
    /* the scan: stuffed bytes only, then EOI (a cut file has none) */
    size_t scan = i;
    while (i + 1 < n) {
        const uint8_t *f = memchr(b + i, 0xff, n - 1 - i);
        if (!f) return 0;
        i = (size_t)(f - b);
        if (b[i + 1] == 0xd9) return i - scan >= (size_t)(*w / 16) * (size_t)(*h / 16) / 2 ? i + 2 : 0;
        if (b[i + 1] != 0) return 0;
        i += 2;
    }
    return 0;
}

/* ------------------------------------------------------------------- picture */

/* One row of full-range BT.601 (JFIF) samples, one u and v per pixel, to RGB565. */
static void row_565(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint16_t *out, int n) {
    const int16x8_t rnd = vdupq_n_s16(32);
    for (; n > 0; n -= 8, y += 8, u += 8, v += 8, out += 8) {      /* buffers have 8 spare samples */
        int16x8_t l = vaddq_s16(vreinterpretq_s16_u16(vshll_n_u8(vld1_u8(y), 6)), rnd);
        int16x8_t cu = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(u), vdup_n_u8(128)));
        int16x8_t cv = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(v), vdup_n_u8(128)));
        uint8x8_t r = vqshrun_n_s16(vqaddq_s16(l, vmulq_n_s16(cv, 90)), 6);
        uint8x8_t g = vqshrun_n_s16(vqsubq_s16(vqsubq_s16(l, vmulq_n_s16(cu, 22)), vmulq_n_s16(cv, 46)), 6);
        uint8x8_t b = vqshrun_n_s16(vqaddq_s16(l, vmulq_n_s16(cu, 113)), 6);
        uint16x8_t px = vshll_n_u8(r, 8);
        px = vsriq_n_u16(px, vshll_n_u8(g, 8), 5);
        px = vsriq_n_u16(px, vshll_n_u8(b, 8), 11);
        if (n >= 8) vst1q_u16(out, px);
        else { uint16_t t[8]; vst1q_u16(t, px); memcpy(out, t, (size_t)n * 2); }
    }
}

/* same crop as decode() in ui.c, nearest sample */
static void cover_565(const struct frame_metadata *m, uint8_t *const plane[3], int w, int h,
                      uint16_t *out, int dw, int dh) {
    int sw = w, sh = h;
    if ((long)w * dh > (long)h * dw) sw = (int)((long)h * dw / dh);
    else sh = (int)((long)w * dh / dw);
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    int ox = (w - sw) / 2, oy = (h - sh) / 2;
    static uint16_t col[640];
    static uint8_t ly[648], lu[648], lv[648];
    for (int x = 0; x < dw; x++) col[x] = (uint16_t)(ox + (int)((long)x * sw / dw));
    int last = -1;
    for (int y = 0; y < dh; y++, out += dw) {
        int sy = oy + (int)((long)y * sh / dh);
        if (sy == last) { memcpy(out, out - dw, (size_t)dw * 2); continue; }
        const uint8_t *py = plane[0] + (size_t)sy * m->stride_y;
        if (last < 0 || sy / 2 != last / 2) {
            const uint8_t *pu = plane[1] + (size_t)(sy / 2) * m->stride_uv;
            const uint8_t *pv = plane[2] + (size_t)(sy / 2) * m->stride_uv;
            for (int x = 0; x < dw; x++) { lu[x] = pu[col[x] >> 1]; lv[x] = pv[col[x] >> 1]; }
        }
        last = sy;
        if (sw == dw) memcpy(ly, py + ox, (size_t)dw);
        else for (int x = 0; x < dw; x++) ly[x] = py[col[x]];
        row_565(ly, lu, lv, out, dw);
    }
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static int decode(const struct jpegd_request *rq, uint16_t *out) {
    static uint8_t file[MAX_FILE];
    if (rq->width < 1 || rq->height < 1 || rq->width > 640 || rq->height > 640) return -1;
    int fd = open(rq->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = 0;
    ssize_t got;
    while (n < sizeof(file) && (got = read(fd, file + n, sizeof(file) - n)) > 0) n += (size_t)got;
    close(fd);
    int w = 0, h = 0;
    if (n == sizeof(file) || !(n = jpeg_check(file, n, &w, &h))) return -2;
    static int64_t pts;
    struct vdec_stream s = {.size = (uint32_t)n, .pts = ++pts * 33333, .end_of_frame = 1, .display = 1, .data = file};
    long begin = now_ms();
    if (stream_send(0, &s, 200) != 0) return -3;
    for (long end = now_ms() + 250; now_ms() < end; usleep(300)) {
        struct decoder_frame f = {0};
        if (frame_get(codec, &f, 0) != 0 || !f.metadata) continue;
        const struct frame_metadata *m = f.metadata;
        int ok = m->planes[0] && m->planes[1] && m->planes[2] && (int)m->width >= w && (int)m->height >= h &&
                 (int)m->width < w + 16 && (int)m->height < h + 16 && m->stride_y >= m->width;
        if (getenv("JPEGD_LOG")) fprintf(stderr, "jpegd: %dx%d -> %ux%u stride %u %u ok=%d\n", w, h, m->width, m->height,
                                         m->stride_y, m->stride_uv, ok);
        if (ok) {
            uint8_t *plane[3] = {m->planes[0], m->planes[1], m->planes[2]};
            const uint8_t *base = f.contiguous ? f.contiguous : plane[0];
            uint64_t y_bytes = (uint64_t)m->stride_y * m->height, uv_bytes = (uint64_t)m->stride_uv * ((m->height + 1) / 2);
            uint64_t o0 = (uint64_t)(plane[0] - base), o1 = (uint64_t)(plane[1] - base), o2 = (uint64_t)(plane[2] - base);
            uint8_t *v = f.size >= y_bytes + 2 * uv_bytes && o0 <= f.size - y_bytes && o1 <= f.size - uv_bytes &&
                         o2 <= f.size - uv_bytes ? cached_base(f.physical_address, f.size) : NULL;
            if (v) { plane[0] = v + o0; plane[1] = v + o1; plane[2] = v + o2; }
            if (getenv("JPEGD_LOG")) fprintf(stderr, "jpegd: %ld ms, cached=%d\n", now_ms() - begin, !!v);
            cover_565(m, plane, w, h, out, rq->width, rq->height);
        }
        frame_put(codec, &f);
        return ok ? 0 : -4;
    }
    return -5;   /* no picture: the next one could be this late one, so stop here */
}

/* atoi() would import a GLIBC_2.38 symbol with new headers */
static int number(const char *s) {
    int n = 0;
    while (*s >= '0' && *s <= '9') n = n * 10 + *s++ - '0';
    return n;
}

/* An idle helper leaves: a player needs the same decoder channel and the memory. */
static int wait_request(int fd) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, IDLE_MS) > 0 && (p.revents & POLLIN);
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    int in = number(argv[1]), reply = number(argv[2]), px = number(argv[3]);
    if (argc > 5) { max_w = number(argv[4]); max_h = number(argv[5]); }
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    uint16_t *out = mmap(NULL, JPEGD_MAX_OUT, PROT_READ | PROT_WRITE, MAP_SHARED, px, 0);
    if (out == MAP_FAILED) return 2;
    int32_t rc = codec_open();
    (void)!write(reply, &rc, sizeof(rc));      /* ready, or not available */
    struct jpegd_request rq;
    while (rc != -5 && codec && wait_request(in) && read(in, &rq, sizeof(rq)) == (ssize_t)sizeof(rq)) {
        rq.path[sizeof(rq.path) - 1] = '\0';
        rc = decode(&rq, out);
        if (write(reply, &rc, sizeof(rc)) != (ssize_t)sizeof(rc)) break;
    }
    for (int i = 0; i < map_count; i++) unmap(maps[i].virt, maps[i].size);
    if (codec) { codec_stop(codec); codec_release(codec); }
    _exit(0);
}
