#pragma once
#include "lvgl.h"

void ui_transition_in(lv_obj_t *page);
void ui_transition_out(lv_obj_t *page, lv_anim_completed_cb_t complete);
void ui_transition_panel_in(lv_obj_t *page, lv_anim_completed_cb_t complete);
void ui_transition_panel_out(lv_obj_t *page, lv_anim_completed_cb_t complete);
void ui_transition_cancel_panel_fade(void);
