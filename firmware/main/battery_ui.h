#pragma once
#include <stdbool.h>

// Battery gauge: live voltage, current and power from the AXP2101, plus the
// charge trend of the last hour. Opened from the tools panel.
void battery_ui_open(void);
void battery_ui_close(void);
bool battery_ui_active(void);
void battery_ui_poll(void);
