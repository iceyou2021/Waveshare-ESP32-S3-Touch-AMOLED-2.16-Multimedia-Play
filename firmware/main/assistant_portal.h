#pragma once
#include "esp_err.h"

#include "assistant_wifi.h"

#define ASSISTANT_PORTAL_URL "http://" ASSISTANT_AP_IP

typedef enum {
    ASSISTANT_PORTAL_READY,
    ASSISTANT_PORTAL_SCANNING,
    ASSISTANT_PORTAL_CONNECTING,
    ASSISTANT_PORTAL_FAILED,
    ASSISTANT_PORTAL_CONNECTED,
    ASSISTANT_PORTAL_DONE,
} assistant_portal_state_t;

esp_err_t assistant_portal_open(void);
void assistant_portal_close(void);
assistant_portal_state_t assistant_portal_poll(void);
const char *assistant_portal_ssid(void);
const char *assistant_portal_password(void);
bool assistant_portal_browser_opened(void);
void assistant_portal_check_http(void);
