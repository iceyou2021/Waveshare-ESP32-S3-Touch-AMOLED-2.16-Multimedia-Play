#pragma once
#include <stdbool.h>
#include "lvgl.h"

// Picture painted behind the home screen. The chosen file is stored as a path in
// NVS and decoded once into PSRAM; a missing card, a deleted file or a decode
// failure all fall back to the plain background colour, so nothing here is
// allowed to fail loudly.
//
// Call wallpaper_attach() as the *first* thing after the home screen's own
// styles are set: children added later stack on top of it.
void wallpaper_attach(lv_obj_t *parent);

// True once a picture is decoded and on screen.
bool wallpaper_loaded(void);

// Re-reads media_settings_wallpaper() and decodes it again. Called after the
// user picks a new picture, and by wallpaper_attach() the first time.
bool wallpaper_reload(void);

// Path currently painted, or "" when the plain background is showing.
const char *wallpaper_source(void);
