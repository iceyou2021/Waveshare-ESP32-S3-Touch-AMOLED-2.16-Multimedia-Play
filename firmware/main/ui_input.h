#pragma once
#include <stdbool.h>
#include "lvgl.h"

// Records where the finger landed so a CLICKED handler can tell a real tap from
// the release of a swipe. Cards and rows used to fire on any release inside
// their box, which turned page swipes into accidental taps.
//
// Call ui_input_attach() *before* adding the object's own CLICKED handler: the
// filter it registers stops the event from reaching that handler when the finger
// travelled more than a few pixels.
void ui_input_attach(lv_obj_t *obj);
void ui_input_back_attach(lv_obj_t *obj);
bool ui_input_tapped(void);
void ui_input_forget(void);
