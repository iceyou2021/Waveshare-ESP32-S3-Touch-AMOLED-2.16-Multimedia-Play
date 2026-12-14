#pragma once
#include "media_image.h"

// The cover, if present, belongs to the caller and is freed with media_image_free.
uint32_t media_music_info(const char *path, uint32_t bytes, media_image_t *cover);
