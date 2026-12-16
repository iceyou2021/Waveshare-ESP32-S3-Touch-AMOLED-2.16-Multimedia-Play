#include "time_sync.h"
#include <stdatomic.h>
#include <time.h>
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "time_sync";
static atomic_bool requested, running, finished, succeeded, rtc_update;
static int64_t next_sync;
static bool was_connected;

static void sync_task(void *arg)
{
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    bool ok = false;
    if (esp_netif_sntp_init(&config) == ESP_OK) {
        ok = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) == ESP_OK;
        esp_netif_sntp_deinit();
    }
    if (ok) {
        atomic_store(&rtc_update, true);
        ESP_LOGI(TAG, "Network time synchronized");
    }
    else ESP_LOGW(TAG, "Network time synchronization failed");
    atomic_store(&succeeded, ok);
    atomic_store(&finished, true);
    vTaskDelete(NULL);
}

// Called from the main loop. Only one task owns the SNTP client at a time.
void time_sync_poll(bool connected)
{
    int64_t now = esp_timer_get_time();
    if (atomic_exchange(&finished, false)) {
        atomic_store(&running, false);
        next_sync = now + (atomic_load(&succeeded) ? 21600LL : 60LL) * 1000000;
    }
    if (connected && !was_connected) next_sync = 0;
    was_connected = connected;
    if (!connected || atomic_load(&running)) return;
    bool force = atomic_exchange(&requested, false);
    if (!force && now < next_sync) return;
    atomic_store(&running, true);
    if (xTaskCreate(sync_task, "time_sync", 4096, NULL, 3, NULL) != pdPASS) {
        atomic_store(&running, false);
        next_sync = now + 60000000;
        ESP_LOGW(TAG, "Could not start time synchronization task");
    }
}

// Called by the assistant worker when neither RTC nor system time is valid.
bool time_sync_wait_valid(void)
{
    if (time(NULL) >= 1735689600) return true;
    atomic_store(&requested, true);
    for (unsigned i = 0; i < 60; ++i) {
        if (time(NULL) >= 1735689600) return true;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return time(NULL) >= 1735689600;
}

bool time_sync_take_success(void)
{
    return atomic_exchange(&rtc_update, false);
}
