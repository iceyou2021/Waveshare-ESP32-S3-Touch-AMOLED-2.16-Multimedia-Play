#include "clock_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "display_control.h"
#include "board_status.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "clock";

// The wall clock is stored as UTC and the project reports Asia/Shanghai
// everywhere else, so the face applies the same fixed offset.
enum { CLOCK_OFFSET = 8 * 3600, CLOCK_VALID_FROM = 1735689600 };

#define C_BG     0x000000
#define C_TEXT   0xe9eef6
#define C_MUTED  0x76839a
#define C_ACCENT 0x63cbe2

static lv_obj_t *clock_page;
static lv_obj_t *clock_time, *clock_second, *clock_date, *clock_power;
static lv_obj_t *aod_page;
static lv_obj_t *aod_time, *aod_date;
static int aod_saved_brightness = 100;
static int64_t next_tick;

static bool clock_known(void) { return time(NULL) >= CLOCK_VALID_FROM; }

static void clock_parts(char *hm, size_t hm_size, char *sec, size_t sec_size, char *date,
                        size_t date_size)
{
    static const char *week[] = {"日", "一", "二", "三", "四", "五", "六"};
    if (!clock_known()) {
        snprintf(hm, hm_size, "--:--");
        snprintf(sec, sec_size, "--");
        snprintf(date, date_size, "等待校时");
        return;
    }
    time_t stamp = time(NULL) + CLOCK_OFFSET;
    struct tm parts;
    gmtime_r(&stamp, &parts);
    snprintf(hm, hm_size, "%02d:%02d", parts.tm_hour, parts.tm_min);
    snprintf(sec, sec_size, "%02d", parts.tm_sec);
    snprintf(date, date_size, "%d年%d月%d日 星期%s", parts.tm_year + 1900, parts.tm_mon + 1,
             parts.tm_mday, week[parts.tm_wday]);
}

static lv_obj_t *text_at(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void clock_tick(void)
{
    char hm[8], sec[4], date[48];
    clock_parts(hm, sizeof(hm), sec, sizeof(sec), date, sizeof(date));
    if (clock_time) lv_label_set_text(clock_time, hm);
    if (clock_second) lv_label_set_text(clock_second, sec);
    if (clock_date) lv_label_set_text(clock_date, date);
}

static void back_clicked(lv_event_t *event) { clock_ui_close(); }

void clock_ui_show(void)
{
    if (clock_page) {
        ESP_LOGW(TAG, "show ignored, page already %p", clock_page);
        return;
    }
    ui_nav_push();
    // A real screen swap, not an overlay: an object covering the home screen
    // was never composed into the panel on this setup.
    clock_page = lv_obj_create(NULL);
    lv_obj_set_size(clock_page, 480, 480);
    lv_obj_set_style_bg_color(clock_page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(clock_page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(clock_page, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = lv_button_create(clock_page);
    lv_obj_set_pos(back, 18, 18);
    lv_obj_set_size(back, 52, 52);
    lv_obj_set_style_radius(back, 16, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x11161f), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = text_at(back, LV_SYMBOL_LEFT, &ui_font_20, C_TEXT);
    lv_obj_center(icon);

    clock_time = text_at(clock_page, "--:--", &ui_font_clock, C_TEXT);
    lv_obj_align(clock_time, LV_ALIGN_CENTER, -16, -62);
    clock_second = text_at(clock_page, "--", &ui_font_20, C_ACCENT);
    lv_obj_align(clock_second, LV_ALIGN_CENTER, 168, -22);

    clock_date = text_at(clock_page, "等待校时", &ui_font_20, C_MUTED);
    lv_obj_align(clock_date, LV_ALIGN_CENTER, 0, 78);

    clock_power = text_at(clock_page, "", &ui_font_16, C_MUTED);
    lv_obj_align(clock_power, LV_ALIGN_BOTTOM_MID, 0, -52);

    clock_tick();
    next_tick = 0;
    lv_screen_load(clock_page);
    ESP_LOGI(TAG, "clock face opened");
}

void clock_ui_close(void)
{
    if (!clock_page) return;
    lv_obj_t *page = clock_page;
    clock_page = NULL;
    clock_time = clock_second = clock_date = clock_power = NULL;
    ui_nav_pop(page);
    ui_nav_forget(page);
    lv_obj_delete(page);
}

bool clock_ui_active(void) { return clock_page != NULL; }

void clock_ui_poll(void)
{
    if (!clock_page) return;
    int64_t now = esp_timer_get_time();
    if (now < next_tick) return;
    next_tick = now + 1000000;
    clock_tick();
    static int64_t next_power;
    if (clock_power && now >= next_power) {
        next_power = now + 30000000;
        board_status_t status = board_status_read();
        if (!status.available) lv_label_set_text(clock_power, "");
        else if (!status.battery_present) lv_label_set_text(clock_power, "外接供电");
        else if (status.charge_done) lv_label_set_text(clock_power, "已充满");
        else if (status.percent >= 0)
            lv_label_set_text_fmt(clock_power, "电量 %d%%", status.percent);
        else lv_label_set_text(clock_power, "");
    }
}

void clock_aod_show(void)
{
    if (aod_page) return;
    aod_saved_brightness = display_brightness_get();
    aod_page = lv_obj_create(lv_layer_top());
    lv_obj_set_pos(aod_page, 0, 0);
    lv_obj_set_size(aod_page, 480, 480);
    lv_obj_set_style_radius(aod_page, 0, 0);
    lv_obj_set_style_border_width(aod_page, 0, 0);
    lv_obj_set_style_pad_all(aod_page, 0, 0);
    lv_obj_set_style_bg_color(aod_page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(aod_page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(aod_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(aod_page, LV_OBJ_FLAG_CLICKABLE);

    aod_time = text_at(aod_page, "--:--", &ui_font_clock, C_TEXT);
    lv_obj_align(aod_time, LV_ALIGN_CENTER, 0, -30);
    aod_date = text_at(aod_page, "", &ui_font_16, C_MUTED);
    lv_obj_align(aod_date, LV_ALIGN_CENTER, 0, 92);

    clock_aod_poll();
    lv_obj_invalidate(aod_page);
    // Retina-searing at full brightness, and the panel stays lit unlike a real
    // screen off, so drop to a level that is still readable in a dark room.
    display_brightness_set(4);
    lv_refr_now(lv_display_get_default());
}

void clock_aod_hide(void)
{
    if (!aod_page) return;
    lv_obj_t *page = aod_page;
    aod_page = NULL;
    aod_time = aod_date = NULL;
    lv_obj_delete(page);
    display_brightness_set(aod_saved_brightness);
}

bool clock_aod_active(void) { return aod_page != NULL; }

void clock_aod_poll(void)
{
    if (!aod_page) return;
    char hm[8], sec[4], date[48];
    clock_parts(hm, sizeof(hm), sec, sizeof(sec), date, sizeof(date));
    lv_label_set_text(aod_time, hm);
    lv_label_set_text(aod_date, date);
}
