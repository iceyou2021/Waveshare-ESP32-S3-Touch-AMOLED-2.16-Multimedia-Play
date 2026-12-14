#pragma once
#include "esp_err.h"

// Panel brightness lives here instead of in the vendor BSP because this project
// owns the display bus clock and therefore creates the panel IO itself.
esp_err_t display_brightness_set(int percent);
int display_brightness_get(void);
