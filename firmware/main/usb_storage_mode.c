#include "usb_storage_mode.h"

#include <stdarg.h>
#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "vfs_fat_internal.h"
#include "bsp/esp32_s3_touch_amoled_2_16.h"

static const char *TAG = "usb_storage";
RTC_DATA_ATTR static int s_previous_stage;
static sdmmc_card_t **s_card;
static bool s_spi_mode;
static bool s_active;
static tinyusb_msc_storage_handle_t s_storage;
static esp_err_t (*s_restore_app_mount)(void);
static vprintf_like_t s_previous_vprintf;

static int quiet_usb_logs(const char *format, va_list args)
{
    (void)format;
    (void)args;
    return 0;
}

static bool restore_serial_logging(void)
{
    usb_serial_jtag_driver_config_t serial_cfg = {.rx_buffer_size = 8192, .tx_buffer_size = 2048};
    if (usb_serial_jtag_driver_install(&serial_cfg) != ESP_OK) return false;
    usb_serial_jtag_vfs_use_driver();
    if (s_previous_vprintf) {
        esp_log_set_vprintf(s_previous_vprintf);
        s_previous_vprintf = NULL;
    }
    return true;
}

static esp_err_t init_raw_card(sdmmc_card_t **card_out)
{
    sdmmc_card_t *card = calloc(1, sizeof(*card));
    if (!card) return ESP_ERR_NO_MEM;

    esp_err_t result;
    bool host_inited = false;
    if (s_spi_mode) {
        const spi_bus_config_t bus = {
            .mosi_io_num = BSP_SD_CMD,
            .miso_io_num = BSP_SD_D0,
            .sclk_io_num = BSP_SD_CLK,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 16 * 1024,
        };
        result = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
            free(card);
            return result;
        }
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SPI3_HOST;
        host.max_freq_khz = 20000;
        sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot.host_id = SPI3_HOST;
        slot.gpio_cs = GPIO_NUM_41;
        result = esp_vfs_fat_sdspi_sdcard_init(&host, &slot, card, &host_inited);
        if (result != ESP_OK) {
            spi_bus_free(SPI3_HOST);
            free(card);
            return result;
        }
    } else {
        const sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        const sdmmc_slot_config_t slot = {
            .clk = BSP_SD_CLK, .cmd = BSP_SD_CMD, .d0 = BSP_SD_D0,
            .d1 = GPIO_NUM_NC, .d2 = GPIO_NUM_NC, .d3 = GPIO_NUM_NC,
            .d4 = GPIO_NUM_NC, .d5 = GPIO_NUM_NC, .d6 = GPIO_NUM_NC,
            .d7 = GPIO_NUM_NC, .cd = SDMMC_SLOT_NO_CD, .wp = SDMMC_SLOT_NO_WP,
            .width = 1,
        };
        result = esp_vfs_fat_sdmmc_sdcard_init(&host, &slot, card, &host_inited);
        if (result != ESP_OK) {
            free(card);
            return result;
        }
    }
    *card_out = card;
    return ESP_OK;
}

static void deinit_raw_card(void)
{
    if (s_spi_mode) {
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SPI3_HOST;
        if (host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) host.deinit_p(host.slot);
        else host.deinit();
        spi_bus_free(SPI3_HOST);
    } else {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        if (host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) host.deinit_p(host.slot);
        else host.deinit();
    }
}

void usb_storage_mode_init(sdmmc_card_t **card, bool spi_mode, esp_err_t (*restore_app_mount)(void))
{
    s_card = card;
    s_spi_mode = spi_mode;
    s_restore_app_mount = restore_app_mount;
}

bool usb_storage_mode_active(void)
{
    return s_active;
}

int usb_storage_mode_previous_stage(void)
{
    return s_previous_stage;
}

esp_err_t usb_storage_mode_enter(void)
{
    if (s_active) return ESP_OK;
    if (!s_card || !*s_card) return ESP_ERR_INVALID_STATE;

    esp_err_t result;
    bool created_storage = false;
    bool raw_card_reinitialized = false;
    if (!s_storage) {
        // Stop all application access before handing the filesystem to the host.
        s_previous_stage = 1;
        result = esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, *s_card);
        if (result != ESP_OK) return result;
        *s_card = NULL;
        if (s_spi_mode) spi_bus_free(SPI3_HOST);

        s_previous_stage = 2;
        result = init_raw_card(s_card);
        if (result != ESP_OK) {
            if (s_restore_app_mount) s_restore_app_mount();
            return result;
        }
        raw_card_reinitialized = true;

        const tinyusb_msc_storage_config_t storage_cfg = {
            .medium.card = *s_card,
            .fat_fs = {
                .base_path = BSP_SD_MOUNT_POINT,
                .config = {.format_if_mount_failed = false, .max_files = 12, .allocation_unit_size = 16 * 1024},
                .do_not_format = true,
            },
            .mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB,
        };
        s_previous_stage = 3;
        result = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_storage);
        if (result != ESP_OK) goto restore_filesystem;
        created_storage = true;
    } else {
        result = tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB);
        if (result != ESP_OK) return result;
    }

    // Once the USB Serial/JTAG driver is removed, its VFS writer recursively
    // reports "driver not initialized" for every log line. Silence logs until
    // that driver is restored, otherwise the recursive error path can reset us.
    s_previous_vprintf = esp_log_set_vprintf(quiet_usb_logs);
    s_previous_stage = 4;
    usb_serial_jtag_driver_uninstall();
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    s_previous_stage = 5;
    result = tinyusb_driver_install(&tusb_cfg);
    if (result != ESP_OK) {
        if (created_storage) {
            tinyusb_msc_delete_storage(s_storage);
            s_storage = NULL;
            tinyusb_msc_uninstall_driver();
        } else {
            tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
        goto restore_serial;
    }
    s_active = true;
    s_previous_stage = 6;
    ESP_LOGI(TAG, "SD card exposed as USB mass storage");
    return ESP_OK;

restore_serial:
    restore_serial_logging();
restore_filesystem:
    if (raw_card_reinitialized && *s_card) {
        deinit_raw_card();
        free(*s_card);
        *s_card = NULL;
        if (s_restore_app_mount) s_restore_app_mount();
    }
    s_previous_stage = -s_previous_stage;
    return result;
}

esp_err_t usb_storage_mode_exit(void)
{
    if (!s_active || !s_storage) return ESP_ERR_INVALID_STATE;

    // The UI asks the user to safely eject the disk on the computer first.
    esp_err_t result = tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_APP);
    if (result != ESP_OK) return result;
    result = tinyusb_driver_uninstall();
    if (result != ESP_OK) {
        tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB);
        return result;
    }
    s_active = false;
    s_previous_stage = 0;
    bool serial_ok = restore_serial_logging();
    result = serial_ok ? ESP_OK : ESP_FAIL;
    ESP_LOGI(TAG, "SD card returned to firmware; USB serial %s", esp_err_to_name(result));
    return result;
}
