/* Desktop check: renders the screens with live server data into BMP files.
 *   cc -DPLEX_CONF=... -DPLEX_CACHE=... -DPLEX_LOG=... -Isrc tools/snap.c src/plex.c src/ui.c src/osd.c */
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int write_bmp(const char *path, const uint32_t *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int row = w * 3, size = 54 + row * h;
    unsigned char hdr[54] = {'B', 'M'};
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    unsigned char *line = malloc((size_t)row);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint32_t v = px[(size_t)y * w + x];
            line[x * 3] = v & 255; line[x * 3 + 1] = (v >> 8) & 255; line[x * 3 + 2] = (v >> 16) & 255;
        }
        fwrite(line, 1, (size_t)row, f);
    }
    free(line);
    fclose(f);
    return 0;
}

int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : ".";
    int tab = argc > 2 ? atoi(argv[2]) : 1;
    uint32_t *buf = calloc(1920 * 1080, 4);
    struct osd d;
    osd_init_headless(&d, buf, 1920, 1080, 0);
    char path[512];
    if (argc > 4 && !strcmp(argv[4], "yt")) { plex_set_youtube(1); ui_set_youtube(); }

    if (argc > 2 && !strcmp(argv[2], "login")) {
        plex_init();
        char code[16] = "", qr[200] = "";
        long id = 0;
        printf("pin %d code %s id %ld\n", plex_pin_create(code, sizeof(code), &id), code, id);
        printf("qr %d\n", plex_pin_qr(code, qr, sizeof(qr)));
        ui_draw_login(&d, code, qr[0] ? qr : NULL, "");
        snprintf(path, sizeof(path), "%s/login.bmp", out);
        write_bmp(path, buf, 1920, 1080);
        printf("check %d\n", plex_pin_check(id));
        return 0;
    }
    if (argc > 2 && !strcmp(argv[2], "discover")) {
        plex_init();
        printf("discover %d\n", plex_discover());
        return 0;
    }

    if (plex_init() != 0 || plex_connect() != 0) {
        ui_draw_message(&d, "Not signed in", "On the phone: XREAL Stream -> Plex -> Sign in\nKeep the glasses on the phone's USB");
        snprintf(path, sizeof(path), "%s/nosign.bmp", out);
        write_bmp(path, buf, 1920, 1080);
        return 1;
    }
    static struct ui_state s;
    s.tab_count = plex_tabs(s.tabs, UI_MAX_TABS);
    printf("tabs %d\n", s.tab_count);
    for (int i = 0; i < s.tab_count; i++) printf("  %s %s\n", s.tabs[i].title, s.tabs[i].path);
    s.tab = tab;
    plex_list_reset(&s.levels[0].list, s.tabs[tab].path);
    printf("more %d\n", plex_list_more(&s.levels[0].list, 60));
    s.focus = FOCUS_GRID;
    s.levels[0].cursor = argc > 3 ? atoi(argv[3]) : 0;
    for (int i = 0; i < 40; i++) { ui_load_posters(&s, NULL); usleep(200000); }
    ui_draw_browser(&d, &s);
    snprintf(path, sizeof(path), "%s/grid.bmp", out);
    write_bmp(path, buf, 1920, 1080);

    struct plex_item *it = &s.levels[0].list.items[s.levels[0].cursor];
    printf("selected %s | %s | kind %d key %s\n", it->title, it->sub, it->kind, it->key);
    if (it->kind == PK_MOVIE || it->kind == PK_EPISODE) {
        static struct ui_details u;
        if (plex_is_youtube() ? (plex_yt_details(it, &u.info), 1) : plex_details(it->rating_key, &u.info) == 0) {
            ui_details_setup(&u);
            ui_load_details_poster(&u);
            ui_draw_details(&d, &u);
            snprintf(path, sizeof(path), "%s/details.bmp", out);
            write_bmp(path, buf, 1920, 1080);
            char url[3000];
            char session[33];
            plex_new_session(session);
            if (plex_is_youtube()) printf("yt play %d\n", plex_yt_play_url(it->rating_key, url, sizeof(url), url + 2048, 512, &u.info));
            else { printf("prepare %d\n", plex_prepare_stream(it->rating_key, session)); plex_stream_url(url, sizeof(url), it->rating_key, session); }
            printf("url %zu chars\n%s\n", strlen(url), url);
        }
    } else {
        printf("push %d count %d\n", ui_push(&s, it), ui_top(&s)->list.count);
        ui_load_posters(&s, NULL);
        ui_draw_browser(&d, &s);
        snprintf(path, sizeof(path), "%s/children.bmp", out);
        write_bmp(path, buf, 1920, 1080);
    }
    return 0;
}
