#pragma once
#include <stdbool.h>
#include "lvgl.h"

typedef void (*home_action_cb_t)(int action);
void home_ui_create(home_action_cb_t callback);
void home_ui_poll(void);
void home_ui_show_status(const char *text);
