#pragma once
#include <stdbool.h>
#include "esp_codec_dev.h"

// Utilities opened from the home screen's "实用工具" panel.
enum { TOOL_WEATHER = 3, TOOL_METER = 4 };

typedef struct {
    int temp, low, high;
    const char *condition;
    bool stale;
} weather_summary_t;

// Reads the latest report for the selected city without opening Wi-Fi.
bool tools_ui_weather_summary(weather_summary_t *out);

void tools_ui_init(esp_codec_dev_handle_t microphone);
void tools_ui_open(int tool);
void tools_ui_close(void);
// Closes without the fade-in, for screen-off and idle shutdown paths.
void tools_ui_suspend(void);
bool tools_ui_active(void);
void tools_ui_poll(void);
