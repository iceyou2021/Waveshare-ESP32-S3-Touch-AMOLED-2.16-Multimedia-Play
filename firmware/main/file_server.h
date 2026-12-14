#pragma once
#include <stdbool.h>
#include "esp_err.h"

// Wi-Fi file transfer. The device raises its own hotspot and serves a small web
// page, so a phone can browse the card, upload and download files and manage
// folders without an app, a router or pulling the card out.
//
// Only one thing talks to the card at a time: the page should be opened from
// the home screen, where no player is running.
esp_err_t file_server_open(void);
void file_server_close(void);
bool file_server_active(void);

// Network name, password and the address to type into the browser.
const char *file_server_ssid(void);
const char *file_server_password(void);
const char *file_server_url(void);

// "WIFI:T:WPA;S:<ssid>;P:<password>;;" — the format phone cameras understand as
// a join-this-network code, so nothing has to be typed by hand.
const char *file_server_wifi_qr(void);

// Phones currently attached to the hotspot.
unsigned file_server_clients(void);
// Megabytes moved since the page opened, for the on-device progress line.
unsigned long file_server_bytes(void);
// Last thing the browser asked for ("上传 xxx.mp3"), or "" when idle.
const char *file_server_activity(void);

// Walks every route against the running hotspot from inside the device: upload,
// list, download, rename, delete and the two requests that must be refused.
// Needs the transfer page open (press T); returns the number of failed checks.
int file_server_selftest(void);
