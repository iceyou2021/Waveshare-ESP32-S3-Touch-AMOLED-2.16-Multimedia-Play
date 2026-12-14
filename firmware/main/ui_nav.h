#pragma once
#include "lvgl.h"

// One shared back stack for the full-screen pages (clock, charging, reader,
// 2048, pet). Each of them used to keep its own `previous_screen`, which could
// dangle when another page was closed in between, and had no fallback at all
// when the pointer was NULL. The home screen is the ultimate fallback.
void ui_nav_set_home(lv_obj_t *screen);
// Remember the screen that is active before a full-screen page opens.
void ui_nav_push(void);
// Restore the remembered screen (or home) before `closing_page` is deleted.
void ui_nav_pop(lv_obj_t *closing_page);
// Replace references to a screen that is about to be deleted with home.
void ui_nav_forget(lv_obj_t *screen);
// Clear any stale entries after a global "back to home" command.
void ui_nav_reset(void);
// House style for new full-screen pages: no header bar, content edge to edge,
// and a translucent floating back button in the top-left corner. Returns the
// button so the caller can raise it above freshly created content.
lv_obj_t *ui_nav_floating_back(lv_obj_t *parent, lv_event_cb_t on_click);
