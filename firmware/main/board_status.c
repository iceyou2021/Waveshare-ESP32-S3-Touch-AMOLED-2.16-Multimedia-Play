#include "board_status.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"

static i2c_master_dev_handle_t pmu, rtc;

static bool read_register(i2c_master_dev_handle_t device, uint8_t reg, uint8_t *data, size_t size);
static bool write_register(i2c_master_dev_handle_t device, uint8_t reg, const uint8_t *data,
                           size_t size);

static void add_device(uint8_t address, i2c_master_dev_handle_t *device)
{
    if (i2c_master_probe(bsp_i2c_get_handle(), address, 50) != ESP_OK) return;
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address, .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &config, device) != ESP_OK) *device = NULL;
}

void board_status_init(void)
{
    add_device(0x34, &pmu);
    add_device(0x51, &rtc);

    // The fuel gauge reports a percentage, but the ADC has to be switched on
    // before the raw pack voltage is readable. Do it as a read-modify-write so
    // the channels the BSP already enabled stay that way.
    uint8_t channels;
    if (read_register(pmu, 0x30, &channels, 1) && !(channels & 0x01)) {
        channels |= 0x01;
        write_register(pmu, 0x30, &channels, 1);
    }
}

static bool read_register(i2c_master_dev_handle_t device, uint8_t reg, uint8_t *data, size_t size)
{
    return device && i2c_master_transmit_receive(device, &reg, 1, data, size, 50) == ESP_OK;
}

static bool write_register(i2c_master_dev_handle_t device, uint8_t reg, const uint8_t *data,
                            size_t size)
{
    uint8_t buffer[8];
    if (!device || size + 1 > sizeof(buffer)) return false;
    buffer[0] = reg;
    for (size_t i = 0; i < size; ++i) buffer[i + 1] = data[i];
    return i2c_master_transmit(device, buffer, size + 1, 50) == ESP_OK;
}

static int from_bcd(uint8_t value) { return (value >> 4) * 10 + (value & 0x0F); }
static uint8_t to_bcd(int value) { return (uint8_t)(((value / 10) << 4) | (value % 10)); }

// PCF85063 register map used here: 0x00 control, 0x04 seconds .. 0x0A year.
// Bit 5 of the control register halts the counter; bit 7 of the seconds
// register (OS) is set by the chip when its supply dropped and the time can no
// longer be trusted.
bool board_status_rtc_get(board_time_t *out)
{
    uint8_t control, data[7];
    if (!out || !read_register(rtc, 0x00, &control, 1)) return false;
    if (control & 0x20) return false;
    if (!read_register(rtc, 0x04, data, sizeof(data))) return false;
    if (data[0] & 0x80) return false;

    board_time_t value = {
        .year = 2000 + from_bcd(data[6]),
        .month = from_bcd(data[5] & 0x1F),
        .day = from_bcd(data[3] & 0x3F),
        .hour = from_bcd(data[2] & 0x3F),
        .minute = from_bcd(data[1] & 0x7F),
        .second = from_bcd(data[0] & 0x7F),
        .weekday = data[4] & 0x07,
    };
    if (value.year < 2025 || value.year > 2099 || value.month < 1 || value.month > 12 ||
        value.day < 1 || value.day > 31 || value.hour > 23 || value.minute > 59 || value.second > 59)
        return false;
    *out = value;
    return true;
}

bool board_status_rtc_set(const board_time_t *in)
{
    if (!rtc || !in) return false;
    uint8_t control;
    if (!read_register(rtc, 0x00, &control, 1)) return false;
    // Stop the counter while the registers change so the write cannot land in
    // the middle of a tick.
    uint8_t halted = control | 0x20;
    if (!write_register(rtc, 0x00, &halted, 1)) return false;
    uint8_t data[7] = {
        to_bcd(in->second), to_bcd(in->minute), to_bcd(in->hour), to_bcd(in->day),
        (uint8_t)(in->weekday & 0x07), to_bcd(in->month), to_bcd(in->year % 100),
    };
    bool ok = write_register(rtc, 0x04, data, sizeof(data));
    // Clearing the halt bit also resets the OS flag on this part.
    write_register(rtc, 0x00, &control, 1);
    return ok;
}

bool board_status_power_off(void)
{
    uint8_t command[] = {0x10, 0};
    if (!read_register(pmu, command[0], &command[1], 1)) return false;
    command[1] |= 1;
    return i2c_master_transmit(pmu, command, sizeof(command), 50) == ESP_OK;
}

static unsigned bcd(uint8_t value) { return (value >> 4) * 10 + (value & 15); }

board_status_t board_status_read(void)
{
    board_status_t status = {.percent = -1};
    uint8_t data[7];
    // Read-only AXP2101 status and fuel gauge. Leave power and charging setup intact.
    if (read_register(pmu, 0x00, data, 2)) {
        status.available = true;
        status.battery_present = (data[0] & (1 << 3)) != 0;
        status.usb_power = (data[0] & (1 << 5)) != 0;
        status.charging = (data[1] & 0x60) == 0x20;
        status.charge_state = data[1] & 7;
        status.charge_done = status.battery_present && status.usb_power && status.charge_state == 4;
        if (status.battery_present && read_register(pmu, 0xa4, data, 1) && data[0] <= 100)
            status.percent = data[0];
        // 14 bit ADC, 1 mV per LSB. A dead battery reads ~3000 mV and a full
        // one ~4200 mV, so anything outside that window means no reading.
        uint8_t adc[2];
        if (read_register(pmu, 0x34, adc, 2)) {
            int mv = ((adc[0] & 0x3F) << 8) | adc[1];
            if (mv > 2000) status.millivolt = mv;
        }
        if (read_register(pmu, 0x38, adc, 2)) {
            int mv = ((adc[0] & 0x3F) << 8) | adc[1];
            if (mv > 1000) status.vbus_millivolt = mv;
        }
        // 0x36/0x37 is TS-pin voltage, NOT signed battery current. AXP2101
        // exposes no battery-current ADC; keep current unavailable unless a
        // separate current sensor is implemented. Do not derive power from TS.
    }
    uint8_t control;
    if (read_register(rtc, 0x00, &control, 1) && !(control & 0x02) &&
        read_register(rtc, 0x04, data, sizeof(data)) && !(data[0] & 0x80)) {
        unsigned hour = bcd(data[2] & 0x3f), minute = bcd(data[1] & 0x7f);
        unsigned day = bcd(data[3] & 0x3f), month = bcd(data[5] & 0x1f);
        if (hour < 24 && minute < 60 && day >= 1 && day <= 31 && month >= 1 && month <= 12) {
            status.clock_valid = true;
            status.hour = hour;
            status.minute = minute;
        }
    }
    return status;
}
