#ifndef XREAL_PLEX_H
#define XREAL_PLEX_H

/* Plex Media Server client: plain HTTP to the server (the glasses have no TLS),
 * XML parsed by hand. Sign-in happens on the phone (XREAL Stream), which leaves
 * the token and the server addresses in PLEX_CONF. */

#include <stddef.h>
#include <stdint.h>

#ifndef PLEX_CONF
#define PLEX_CONF "/usrdata/opt/var/plex.conf"
#endif
#ifndef PLEX_CACHE
#define PLEX_CACHE "/tmp/xreal-plex"
#endif

enum plex_kind { PK_DIR, PK_MOVIE, PK_SHOW, PK_SEASON, PK_EPISODE, PK_OTHER };

struct plex_item {
    int kind;
    char title[112];       /* card title (show name for an episode) */
    char sub[112];         /* second line: year, S1 E3, number of episodes... */
    char key[96];          /* children path (folder, show, season) or /library/metadata/N */
    char rating_key[48];
    char parent_key[16];   /* season of an episode */
    int index;
    char thumb[288];       /* poster path on the server (YouTube's /thumb?u=... are long) */
    int64_t duration_ms, offset_ms;
    int year, rating10, viewed, leaves, viewed_leaves;
    char summary[160];     /* YouTube: published / views line */
};

struct plex_list {
    struct plex_item *items;
    int count, cap, total;   /* total: what the server has, may be more than count */
    char path[832];
    char next[200];          /* YouTube: the next page's path, empty at the end */
};

struct plex_details {
    struct plex_item item;
    char heading[160];     /* full title line */
    char info[160];        /* year · duration · rating · genres */
    char summary[2400];
    char attribution[120];
    int64_t intro_start, intro_end, credits_start;   /* markers, -1 when absent */
    /* the file's audio and subtitle tracks (first part); *_sel = index, -1 = none/off */
    char part_id[16];
    struct plex_stream { char id[12]; char label[56]; } audio[16], subs[24];
    int audio_count, sub_count, audio_sel, sub_sel;
    struct { int64_t start, end; } skips[64];
    int skip_count;
    int favorite;          /* IPTV: канал в избранном */
};

struct plex_tab {
    char title[48];
    char path[96];
};

/* reads PLEX_CONF; 0 = token present */
int plex_init(void);
const char *plex_server(void);           /* the address in use, after plex_connect */
int plex_connect(void);                   /* finds a reachable address, 0 = ok */
int plex_tabs(struct plex_tab *tabs, int max);
/* builds a URL-encoded search path for the active mode (YouTube / Torsher / Plex) */
void plex_search_path(const char *query, char *out, size_t size);
/* appends up to `size` items from path starting at l->count */
int plex_list_more(struct plex_list *l, int size);
void plex_list_reset(struct plex_list *l, const char *path);
void plex_list_free(struct plex_list *l);
int plex_details(const char *rating_key, struct plex_details *d);
/* next episode in the same season (or the first of the next season); 0 = found */
/* makes Plex use another audio track / subtitle (-1 = off) for this file; 0 = ok */
int plex_select_audio(struct plex_details *d, int index);
int plex_select_subtitle(struct plex_details *d, int index);
int plex_next_episode(const struct plex_item *episode, char *rating_key, size_t size);
/* fetches several posters at once into the cache; files[i][0] == 0 when one failed */
int plex_images(const char *const *thumbs, int n, int w, int h, char (*files)[200]);
int plex_option(const char *name);
int plex_set_skip_intro(int enabled);   /* persist the per-device Plex setting */

/* YouTube / Torsher modes: the same client against xreal-bridge (port 27200) */
void plex_set_youtube(int on);
void plex_set_torsher(int on);
void plex_set_xtorr(void);
int plex_is_xtorr(void);
void plex_set_iptv(void);
int plex_is_iptv(void);
int plex_iptv_fav(const char *rating_key, int on);
/* Returns -2 if cancel interrupts the request. */
int plex_xtorr_stream(const char *rating_key, char *out, size_t size, int (*cancel)(void));
void plex_set_low_memory(int on);   /* 720p streams (DP input keeps video memory busy) */
int plex_is_youtube(void);
int plex_is_torsher(void);
int plex_yt_signed_in(void);                     /* 1 yes, 0 no, -1 no answer */
int plex_yt_signin_start(char *code, size_t size);
int plex_yt_signin_poll(void);                   /* 1 done, 0 pending, -1 expired */
int plex_yt_play_url(const char *video_id, char *url, size_t size, char *audio, size_t audio_size, struct plex_details *details);
void plex_yt_details(const struct plex_item *it, struct plex_details *d);   /* SKIP_INTRO, AUTOPLAY from the conf (default 1) */
/* poster as JPEG in the cache, path written to out; 0 = ok */
void plex_image_path(const char *thumb, int w, int h, char *out, size_t out_size);
int plex_image(const char *thumb, int w, int h, char *out, size_t out_size);
/* HLS address for the player: H.264 <= 1080p, AAC stereo, BITRATE from the conf */
int plex_prepare_stream(const char *rating_key, const char *session);
void plex_stream_url(char *out, size_t size, const char *rating_key, const char *session);
void plex_timeline(const char *rating_key, const char *state, int64_t time_ms, int64_t duration_ms,
                   const char *session);
void plex_scrobble(const char *rating_key);
void plex_stop(const char *session);
void plex_new_session(char out[33]);
void plex_log(const char *fmt, ...);

/* sign-in on the glasses: code for plex.tv/link, then poll; plex_discover saves the conf */
int plex_pin_create(char *code, size_t code_size, long *id);
int plex_pin_qr(const char *code, char *out, size_t out_size);
int plex_pin_check(long id);
int plex_discover(void);
void plex_sign_out(void);
int plex_has_token(void);

#endif
