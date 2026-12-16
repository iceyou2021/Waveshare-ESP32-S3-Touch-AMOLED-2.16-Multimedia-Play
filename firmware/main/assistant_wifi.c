#include "assistant_wifi.h"
#include <stdatomic.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/inet.h"
#include "nvs.h"

enum { MAX_NETWORKS = 12, GOT_IP = BIT0, DISCONNECTED = BIT1, SCAN_DONE = BIT2 };
typedef struct {
    char ssid[33];
    char password[65];
} credentials_t;

static const char *TAG = "assistant_wifi";
static EventGroupHandle_t events;
static esp_netif_t *access_point;
static atomic_uint ap_clients;
static atomic_bool ap_has_lease;
static bool initialized, driver_started, changing_network;
static _Atomic assistant_wifi_state_t state;
static credentials_t credentials;
static char networks[MAX_NETWORKS][33];
static unsigned network_count;
static int64_t deadline;
static int64_t reconnect_at;
static unsigned reconnect_attempts;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
        xEventGroupSetBits(events, GOT_IP);
    if (base == IP_EVENT && id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        atomic_store(&ap_has_lease, true);
        ESP_LOGI(TAG, "Setup hotspot assigned an address");
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        atomic_fetch_add(&ap_clients, 1);
        ESP_LOGI(TAG, "Phone joined setup hotspot");
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        unsigned count = atomic_load(&ap_clients);
        if (count) atomic_store(&ap_clients, count - 1);
        if (count <= 1) atomic_store(&ap_has_lease, false);
        ESP_LOGI(TAG, "Phone left setup hotspot");
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
        xEventGroupSetBits(events, DISCONNECTED);
    if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE)
        xEventGroupSetBits(events, SCAN_DONE);
}

static esp_err_t init_network(void)
{
    if (initialized) return ESP_OK;
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    if (!events) events = xEventGroupCreate();
    if (!events) return ESP_ERR_NO_MEM;
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    if (!sta) return ESP_ERR_NO_MEM;
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
        if (err != ESP_OK)
            esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event);
    }
    if (err != ESP_OK) {
        esp_netif_destroy_default_wifi(sta);
        return err;
    }
    initialized = true;
    return ESP_OK;
}

static void load_credentials(void)
{
    nvs_handle_t handle;
    memset(&credentials, 0, sizeof(credentials));
    if (nvs_open("assistant", NVS_READONLY, &handle) != ESP_OK) return;
    size_t size = sizeof(credentials);
    esp_err_t err = nvs_get_blob(handle, "wifi", &credentials, &size);
    nvs_close(handle);
    if (err != ESP_OK || size != sizeof(credentials) ||
        credentials.ssid[32] || credentials.password[64])
        memset(&credentials, 0, sizeof(credentials));
}

static void save_credentials(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("assistant", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, "wifi", &credentials, sizeof(credentials));
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "Could not save Wi-Fi settings: %s", esp_err_to_name(err));
}

// A dropped link used to sit in FAILED until the user reopened a network page.
// Retry with a short backoff.  The driver is closed as soon as the weather or
// assistant page is left, so this never keeps probing Wi-Fi in the background.
static void schedule_reconnect(void)
{
    unsigned delay_s = reconnect_attempts < 3 ? 3u << reconnect_attempts : 30;
    reconnect_at = esp_timer_get_time() + (int64_t)delay_s * 1000000;
    if (reconnect_attempts < 16) ++reconnect_attempts;
}

static esp_err_t start_connection(void)
{
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, credentials.ssid, strlen(credentials.ssid));
    memcpy(config.sta.password, credentials.password, strlen(credentials.password));
    config.sta.pmf_cfg.capable = true;
    xEventGroupClearBits(events, GOT_IP | DISCONNECTED);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    memset(&config, 0, sizeof(config));
    if (err == ESP_OK) err = esp_wifi_connect();
    state = err == ESP_OK ? ASSISTANT_WIFI_CONNECTING : ASSISTANT_WIFI_FAILED;
    deadline = esp_timer_get_time() + 15000000;
    // Every entry point (boot, manual network change, backoff retry) passes
    // through here, so an immediate esp_wifi_connect() failure cannot strand
    // the state machine in FAILED without a scheduled retry.
    if (state == ASSISTANT_WIFI_FAILED) schedule_reconnect();
    else reconnect_at = 0;
    return err;
}

esp_err_t assistant_wifi_open(void)
{
    if (driver_started) return ESP_OK;
    esp_err_t err = init_network();
    if (err != ESP_OK) return err;
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable = false;
    config.static_rx_buf_num = 6;
    config.dynamic_rx_buf_num = 16;
    config.dynamic_tx_buf_num = 16;
    err = esp_wifi_init(&config);
    if (err != ESP_OK) return err;
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        esp_wifi_deinit();
        return err;
    }
    driver_started = true;
    state = ASSISTANT_WIFI_IDLE;
    network_count = 0;
    load_credentials();
    if (credentials.ssid[0]) start_connection();
    return ESP_OK;
}

void assistant_wifi_close(void)
{
    assistant_wifi_stop_ap();
    state = ASSISTANT_WIFI_OFF;
    changing_network = false;
    reconnect_at = 0;
    reconnect_attempts = 0;
    if (driver_started) {
        esp_wifi_stop();
        esp_wifi_deinit();
        driver_started = false;
        xEventGroupClearBits(events, GOT_IP | DISCONNECTED | SCAN_DONE);
    }
    memset(&credentials, 0, sizeof(credentials));
}

esp_err_t assistant_wifi_start_ap(const char *ssid, const char *password)
{
    esp_err_t err = assistant_wifi_open();
    if (err != ESP_OK) return err;
    if (access_point) return ESP_ERR_INVALID_STATE;
    access_point = esp_netif_create_default_wifi_ap();
    if (!access_point) return ESP_ERR_NO_MEM;
    uint8_t offer_dns = 1;
    esp_netif_dns_info_t dns = {.ip.type = ESP_IPADDR_TYPE_V4};
    dns.ip.u_addr.ip4.addr = inet_addr(ASSISTANT_AP_IP);
    err = esp_netif_set_dns_info(access_point, ESP_NETIF_DNS_MAIN, &dns);
    if (err == ESP_OK)
        err = esp_netif_dhcps_option(access_point, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                                    &offer_dns, sizeof(offer_dns));
    wifi_config_t config = {.ap = {
        .channel = 1,
        .authmode = WIFI_AUTH_WPA2_PSK,
        .max_connection = 2,
        .pmf_cfg = {.capable = true},
    }};
    config.ap.ssid_len = strlen(ssid);
    memcpy(config.ap.ssid, ssid, config.ap.ssid_len);
    memcpy(config.ap.password, password, strlen(password));
    if (err == ESP_OK) err = esp_wifi_stop();
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &config);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        assistant_wifi_close();
        assistant_wifi_open();
        return err;
    }
    changing_network = false;
    network_count = 0;
    state = ASSISTANT_WIFI_IDLE;
    reconnect_at = 0;
    reconnect_attempts = 0;
    xEventGroupClearBits(events, GOT_IP | DISCONNECTED | SCAN_DONE);
    return err;
}

void assistant_wifi_stop_ap(void)
{
    if (!access_point) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_netif_destroy_default_wifi(access_point);
    access_point = NULL;
    atomic_store(&ap_clients, 0);
    atomic_store(&ap_has_lease, false);
}

unsigned assistant_wifi_ap_clients(void) { return atomic_load(&ap_clients); }
bool assistant_wifi_ap_has_lease(void) { return atomic_load(&ap_has_lease); }

esp_err_t assistant_wifi_scan(void)
{
    if (!driver_started || state == ASSISTANT_WIFI_CONNECTING || state == ASSISTANT_WIFI_SCANNING)
        return ESP_ERR_INVALID_STATE;
    xEventGroupClearBits(events, SCAN_DONE);
    network_count = 0;
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err == ESP_OK) {
        state = ASSISTANT_WIFI_SCANNING;
        deadline = esp_timer_get_time() + 12000000;
    }
    return err;
}

esp_err_t assistant_wifi_connect(const char *ssid, const char *password)
{
    if (!driver_started || state == ASSISTANT_WIFI_SCANNING || state == ASSISTANT_WIFI_CONNECTING)
        return ESP_ERR_INVALID_STATE;
    size_t ssid_length = strlen(ssid), password_length = strlen(password);
    if (!ssid_length || ssid_length > 32 || password_length > 64 ||
        (password_length && password_length < 8)) return ESP_ERR_INVALID_ARG;
    memset(&credentials, 0, sizeof(credentials));
    memcpy(credentials.ssid, ssid, ssid_length + 1);
    memcpy(credentials.password, password, password_length + 1);
    if (esp_wifi_disconnect() == ESP_OK) {
        changing_network = true;
        state = ASSISTANT_WIFI_CONNECTING;
        deadline = esp_timer_get_time() + 500000;
        return ESP_OK;
    }
    return start_connection();
}

static void finish_scan(void)
{
    wifi_ap_record_t records[MAX_NETWORKS];
    uint16_t count = MAX_NETWORKS;
    if (esp_wifi_scan_get_ap_records(&count, records) == ESP_OK) {
        for (unsigned i = 0; i < count; ++i) {
            const char *name = (const char *)records[i].ssid;
            if (!*name) continue;
            bool found = false;
            for (unsigned j = 0; j < network_count; ++j)
                if (!strcmp(name, networks[j])) found = true;
            if (!found) memcpy(networks[network_count++], name, sizeof(networks[0]));
        }
    } else {
        esp_wifi_clear_ap_list();
    }
    wifi_ap_record_t current;
    state = esp_wifi_sta_get_ap_info(&current) == ESP_OK ?
        ASSISTANT_WIFI_CONNECTED : ASSISTANT_WIFI_IDLE;
    ESP_LOGI(TAG, "Wi-Fi scan finished, networks=%u", network_count);
}

void assistant_wifi_poll(void)
{
    if (!driver_started) return;
    EventBits_t bits = xEventGroupClearBits(events, GOT_IP | DISCONNECTED | SCAN_DONE);
    int64_t now = esp_timer_get_time();
    if (state == ASSISTANT_WIFI_SCANNING) {
        if (bits & SCAN_DONE) finish_scan();
        else if (now >= deadline) {
            esp_wifi_scan_stop();
            finish_scan();
        }
    } else if (state == ASSISTANT_WIFI_CONNECTING) {
        if (changing_network) {
            if ((bits & DISCONNECTED) || now >= deadline) {
                changing_network = false;
                start_connection();
            }
        } else if ((bits & GOT_IP) && !(bits & DISCONNECTED)) {
            state = ASSISTANT_WIFI_CONNECTED;
            reconnect_at = 0;
            reconnect_attempts = 0;
            save_credentials();
            ESP_LOGI(TAG, "Wi-Fi connected");
        } else if ((bits & DISCONNECTED) || now >= deadline) {
            esp_wifi_disconnect();
            state = ASSISTANT_WIFI_FAILED;
            schedule_reconnect();
            ESP_LOGW(TAG, "Wi-Fi connection failed, retry scheduled");
        }
    } else if (state == ASSISTANT_WIFI_CONNECTED && (bits & DISCONNECTED)) {
        state = ASSISTANT_WIFI_FAILED;
        schedule_reconnect();
        ESP_LOGW(TAG, "Wi-Fi link lost, retry scheduled");
    } else if (state == ASSISTANT_WIFI_IDLE && !access_point && credentials.ssid[0]) {
        start_connection();
    } else if (state == ASSISTANT_WIFI_FAILED) {
        // Do not interfere with the setup hotspot; scanning and manual network
        // changes can no longer be pending once the state is FAILED.
        if (!access_point && credentials.ssid[0] &&
            reconnect_at && now >= reconnect_at) {
            reconnect_at = 0;
            changing_network = false;
            ESP_LOGI(TAG, "Retrying Wi-Fi (attempt %u)", reconnect_attempts + 1);
            start_connection();
        }
    }
}

assistant_wifi_state_t assistant_wifi_state(void) { return state; }
unsigned assistant_wifi_network_count(void) { return network_count; }
const char *assistant_wifi_network(unsigned index) { return index < network_count ? networks[index] : ""; }
