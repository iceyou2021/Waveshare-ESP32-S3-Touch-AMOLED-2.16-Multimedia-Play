#pragma once
#include <stdbool.h>
#include "esp_err.h"

#define ASSISTANT_AP_IP "192.168.4.1"

typedef enum {
    ASSISTANT_WIFI_OFF,
    ASSISTANT_WIFI_IDLE,
    ASSISTANT_WIFI_SCANNING,
    ASSISTANT_WIFI_CONNECTING,
    ASSISTANT_WIFI_CONNECTED,
    ASSISTANT_WIFI_FAILED,
} assistant_wifi_state_t;

esp_err_t assistant_wifi_open(void);
void assistant_wifi_close(void);
void assistant_wifi_poll(void);
esp_err_t assistant_wifi_scan(void);
esp_err_t assistant_wifi_connect(const char *ssid, const char *password);
esp_err_t assistant_wifi_start_ap(const char *ssid, const char *password);
void assistant_wifi_stop_ap(void);
unsigned assistant_wifi_ap_clients(void);
bool assistant_wifi_ap_has_lease(void);
assistant_wifi_state_t assistant_wifi_state(void);
unsigned assistant_wifi_network_count(void);
const char *assistant_wifi_network(unsigned index);
