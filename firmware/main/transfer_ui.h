#pragma once
#include <stdbool.h>

// On-device side of the Wi-Fi transfer page: the hotspot name, its password and
// a QR code that opens the file manager in the phone's browser.
void transfer_ui_open(void);
void transfer_ui_close(void);
bool transfer_ui_active(void);
void transfer_ui_poll(void);
