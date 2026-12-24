#pragma once
#include <stdint.h>

/* Poster decoding by the glasses' JPEG block, in a helper process (xreal_jpegd).
 * The helper owns the vendor decoder, so a stall there never stops the UI: the caller
 * gives up after a deadline and decodes the file itself. */
#define JPEGD_MAX_OUT (640 * 640 * 2)

struct jpegd_request {
    int32_t width, height;   /* RGB565 picture wanted: cover-scaled, the overflow cropped */
    char path[248];
};
