#ifndef XREAL_PLEX_KBD_H
#define XREAL_PLEX_KBD_H

#include "osd.h"
#include <stddef.h>

/* On-screen RU / EN / 123 keyboard for XREAL One Pro.
 * Supports BOTH temple hardware buttons (+ / - / ALT / center) AND IMU AirMouse
 * head-aiming (via /lib/libimu.so) simultaneously.
 * Pre-populates input with `out`; returns 1 on Search, 0 on Cancel. */
int kbd_run(struct osd *d, int kfd, char *out, size_t out_size);

#endif
