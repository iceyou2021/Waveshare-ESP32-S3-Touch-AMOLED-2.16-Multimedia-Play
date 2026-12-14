#pragma once
#include <stdbool.h>
#include "esp_codec_dev.h"

void recorder_ui_open(esp_codec_dev_handle_t microphone);
void recorder_ui_close(void);
bool recorder_ui_busy(void);
void recorder_ui_poll(void);
