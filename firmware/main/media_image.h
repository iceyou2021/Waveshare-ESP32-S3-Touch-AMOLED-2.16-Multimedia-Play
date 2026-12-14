#pragma once
#include "esp_err.h"
#include "lvgl.h"

typedef struct {
    lv_image_dsc_t descriptor;
    uint8_t *pixels;
} media_image_t;

// Decode for display: the longest side is brought down to roughly the panel
// size, which keeps the buffer small and the decode short.
esp_err_t media_image_load(const char *path, media_image_t *image);
// Decode again for close inspection. `target_side` is the wanted longest side in
// pixels and is allowed to exceed the display decode - a 1080x1600 photo is
// stored at 1080x1600 here, so enlarging it on screen resamples real detail
// instead of blowing up a buffer that was already cut down. The ceiling is
// MEDIA_IMAGE_DETAIL_PIXELS; a picture larger than that is decimated to fit.
esp_err_t media_image_load_detail(const char *path, media_image_t *image, unsigned target_side);
esp_err_t media_image_decode(uint8_t *encoded, size_t size, media_image_t *image);
// Decode a PNG into LVGL's ARGB8888 buffer, keeping the alpha channel so the
// image can be blended over whatever is behind it. Used for the assistant's
// cut-out character; ordinary photos keep the smaller RGB565 path.
esp_err_t media_image_decode_alpha(uint8_t *encoded, size_t size, media_image_t *image);
void media_image_free(media_image_t *image);

// 3 MB of RGB565, about 1.7 megapixels: what is left in PSRAM next to the
// display copy and the video buffers.
#define MEDIA_IMAGE_DETAIL_PIXELS (1600u * 1024u)
