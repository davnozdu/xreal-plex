#ifndef XREAL_PLEX_UI_H
#define XREAL_PLEX_UI_H

#include "osd.h"
#include "plex.h"

#define UI_MAX_TABS 12
#define UI_MAX_DEPTH 8
/* Plex: 6x2 portrait posters; YouTube: 4x3 landscape thumbnails (12 per page both) */
extern int ui_cols, ui_rows, ui_poster_w, ui_poster_h;
extern const char *ui_brand, *ui_login_title, *ui_login_site;
#define UI_COLS ui_cols
#define UI_ROWS ui_rows
#define UI_PER_PAGE 12
#define UI_POSTER_W ui_poster_w
#define UI_POSTER_H ui_poster_h
void ui_set_torsher(void);
void ui_set_youtube(void);
void ui_set_iptv(void);

enum { FOCUS_TABS, FOCUS_GRID };

struct ui_level {
    struct plex_list list;
    int cursor;
    char title[64];
};

struct ui_state {
    struct plex_tab tabs[UI_MAX_TABS];
    int tab_count, tab;
    struct ui_level levels[UI_MAX_DEPTH];
    int depth;                 /* levels[depth] is on screen */
    int focus;
    const char *message;       /* shown instead of the grid (loading, errors) */
    struct plex_list tab_lists[UI_MAX_TABS];   /* pages of the tabs not on screen */
    int tab_cursor[UI_MAX_TABS];
};

struct ui_level *ui_top(struct ui_state *s);
void ui_draw_browser(struct osd *d, struct ui_state *s);
/* fetches and decodes posters of the visible page that are not cached yet; stops
 * early when stop() says a key is waiting. Returns 1 when something new arrived. */
int ui_load_posters(struct ui_state *s, int (*stop)(void));

/* details: button 0..count-1 */
struct ui_details {
    struct plex_details info;
    int button, buttons;
    char labels[7][64];
};
void ui_details_setup(struct ui_details *u);
void ui_draw_details(struct osd *d, struct ui_details *u);
int ui_load_details_poster(struct ui_details *u);

/* opens a folder/show/season as a new level (a show with one season opens the season) */
int ui_push(struct ui_state *s, const struct plex_item *it);
void ui_pop(struct ui_state *s);
/* tab switch: drops the levels and loads the tab's first page */
int ui_open_tab(struct ui_state *s, int tab);
int ui_switch_tab(struct ui_state *s, int tab);
void ui_forget_tab(struct ui_state *s, int tab);
/* loads the next page when the cursor gets near the end of what is loaded */
void ui_ensure_loaded(struct ui_state *s);

/* sign-in page: the code for plex.tv/link (and plex.tv's QR picture when it loaded) */
void ui_draw_login(struct osd *d, const char *code, const char *qr_file, const char *status);
void ui_draw_message(struct osd *d, const char *title, const char *lines);
void ui_draw_playing(struct osd *d, const char *title);
void ui_reset_cache(void);
void ui_posters_stop(void);
void ui_jpegd_stop(void);   /* frees the hardware decoder for a player */

#endif
