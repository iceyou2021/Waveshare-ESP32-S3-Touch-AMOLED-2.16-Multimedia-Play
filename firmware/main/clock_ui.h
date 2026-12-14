#pragma once
#include <stdbool.h>

// Full clock face drawn over whatever screen is active.
void clock_ui_show(void);
void clock_ui_close(void);
bool clock_ui_active(void);
void clock_ui_poll(void);

// Always-on display: a black overlay on the top layer plus a very low panel
// brightness, so the time stays readable while the screen is "off".
void clock_aod_show(void);
void clock_aod_hide(void);
bool clock_aod_active(void);
void clock_aod_poll(void);
