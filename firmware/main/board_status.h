#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool available;
    bool battery_present;
    bool usb_power;
    bool charging;
    bool charge_done;
    uint8_t charge_state;
    int percent;
    int millivolt;     // battery voltage in mV, 0 when the ADC is unavailable
    int vbus_millivolt;
    // AXP2101 does not expose battery current. A separate sensor must set
    // current_valid before milliamp (negative discharge) may be used.
    bool current_valid;
    int milliamp;
    bool clock_valid;
    uint8_t hour;
    uint8_t minute;
} board_status_t;

// Wall clock held by the PCF85063 on the I2C bus. Kept in local time (UTC+8),
// so a plain HH:MM read is already what the user expects to see.
typedef struct {
    int year, month, day;
    int hour, minute, second;
    int weekday;  // 0 = Sunday
} board_time_t;

void board_status_init(void);
bool board_status_power_off(void);
board_status_t board_status_read(void);

// false when the chip is missing or its oscillator lost power (OS flag set).
bool board_status_rtc_get(board_time_t *out);
bool board_status_rtc_set(const board_time_t *in);
