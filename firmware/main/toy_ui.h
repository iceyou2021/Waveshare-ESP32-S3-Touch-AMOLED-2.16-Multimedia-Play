#pragma once
#include <stdbool.h>
#include "lvgl.h"

// Two touch toys opened from the utilities panel. Neither of them touches the
// audio path, so they are safe for silent acceptance runs.
void toy_ui_open_particles(void);
void toy_ui_open_scratch(void);
void toy_ui_close(void);
bool toy_ui_active(void);
