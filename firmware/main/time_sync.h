#pragma once
#include <stdbool.h>

void time_sync_poll(bool connected);
bool time_sync_wait_valid(void);
bool time_sync_take_success(void);
