#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"

void usb_storage_mode_init(sdmmc_card_t **card, bool spi_mode, esp_err_t (*restore_app_mount)(void));
esp_err_t usb_storage_mode_enter(void);
esp_err_t usb_storage_mode_exit(void);
bool usb_storage_mode_active(void);
int usb_storage_mode_previous_stage(void);
