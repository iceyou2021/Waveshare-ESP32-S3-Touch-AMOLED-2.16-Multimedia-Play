#pragma once
#include <stdbool.h>

// Full-screen charging ring, shown when a charger is plugged in.
void charge_ui_show(void);
void charge_ui_hide(void);
bool charge_ui_active(void);
void charge_ui_poll(void);
