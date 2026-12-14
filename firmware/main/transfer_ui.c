#include "transfer_ui.h"
#include "file_server.h"
#include "media_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "transfer";

#define C_BG     0x0b111a
#define C_CARD   0x182332
#define C_LINE   0x28384d
#define C_TEXT   0xe9eef6
#define C_MUTED  0x76839a
#define C_LIVE   0x68cfb1
#define C_WARN   0xe2726f

enum { REFRESH_US = 1000000 };

static lv_obj_t *page;
static lv_obj_t *status_label, *activity_label, *link_label;
static int64_t next_refresh;

static lv_obj_t *text_at(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void refresh(void)
{
    unsigned clients = file_server_clients();
    unsigned long bytes = file_server_bytes();
    char buffer[96];
    if (clients)
        snprintf(buffer, sizeof(buffer), "已连接 %u 台 · 已传输 %.1f MB", clients, (double)bytes / 1048576.0);
    else
        snprintf(buffer, sizeof(buffer), "扫码连热点，连上后自动打开网页");
    if (status_label) {
        lv_label_set_text(status_label, buffer);
        lv_obj_set_style_text_color(status_label, lv_color_hex(clients ? C_LIVE : C_MUTED), 0);
    }
    if (activity_label) {
        const char *activity = file_server_activity();
        lv_label_set_text(activity_label, activity && activity[0] ? activity : "");
    }
    if (link_label) lv_label_set_text(link_label, file_server_url());
}

static void close_clicked(lv_event_t *event) { transfer_ui_close(); }

void transfer_ui_open(void)
{
    if (page) return;
    // The server writes to the same card the player reads from, and a decode
    // running at the same time only makes both slower.
    if (media_ui_active()) media_ui_close();

    ui_nav_push();
    page = lv_obj_create(NULL);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(page, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(page, &ui_font_16, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = lv_button_create(page);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, close_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *glyph = text_at(back, LV_SYMBOL_LEFT, &ui_font_20, C_TEXT);
    lv_obj_center(glyph);

    lv_obj_t *title = text_at(page, "无线传文件", &ui_font_28, C_TEXT);
    lv_obj_set_pos(title, 88, 20);

    esp_err_t err = file_server_open();
    if (err != ESP_OK) {
        lv_obj_t *fail = text_at(page, "热点启动失败，请退出后重试", &ui_font_20, C_WARN);
        lv_obj_align(fail, LV_ALIGN_CENTER, 0, -20);
        lv_obj_t *detail = text_at(page, esp_err_to_name(err), &ui_font_16, C_MUTED);
        lv_obj_align(detail, LV_ALIGN_CENTER, 0, 20);
        lv_screen_load(page);
        ESP_LOGE(TAG, "open failed: %s", esp_err_to_name(err));
        return;
    }

    // White card with a black code: a phone camera reads a light-on-dark code
    // poorly, and the quiet zone around it has to stay white anyway.
    //
    // The sizes are not arbitrary. LVGL rounds the drawn code down to a whole
    // number of pixels per module (176 / 25 = 7, so 175 px is drawn with a
    // 0.5 px margin), and the spec asks for a quiet zone of four modules on
    // every side. 232 - 176 = 56 px of white, i.e. 28 px per side, which is
    // exactly four 7 px modules. The previous 184 px card left under three
    // modules and phones refused the code as unreadable.
    lv_obj_t *code_box = lv_obj_create(page);
    lv_obj_remove_style_all(code_box);
    lv_obj_set_size(code_box, 232, 232);
    lv_obj_align(code_box, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_color(code_box, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(code_box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(code_box, 14, 0);
    lv_obj_remove_flag(code_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(code_box, LV_OBJ_FLAG_CLICKABLE);

    // A join-this-network code, not a URL: the phone camera offers to join the
    // hotspot on the spot, so the 8 character password never gets typed. The
    // page then opens by itself through the captive portal in file_server.
    lv_obj_t *qr = lv_qrcode_create(code_box);
    lv_qrcode_set_size(qr, 176);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    const char *link = file_server_url();
    const char *code = file_server_wifi_qr();
    if (lv_qrcode_update(qr, code, strlen(code)) != LV_RESULT_OK)
        ESP_LOGW(TAG, "qr encode failed for %.64s", code);
    else
        ESP_LOGI(TAG, "qr %dx%d for %.64s", 176, 176, code);
    lv_obj_center(qr);

    // Credentials sit in one panel: the name is what the phone lists, the
    // password is what it has to type.
    lv_obj_t *card = lv_obj_create(page);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 40, 298);
    lv_obj_set_size(card, 400, 60);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_LINE), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ssid_cap = text_at(card, "热点", &ui_font_12, C_MUTED);
    lv_obj_set_pos(ssid_cap, 18, 6);
    lv_obj_t *ssid = text_at(card, file_server_ssid(), &ui_font_20, C_TEXT);
    lv_obj_set_pos(ssid, 18, 24);

    lv_obj_t *pw_cap = text_at(card, "密码", &ui_font_12, C_MUTED);
    lv_obj_set_pos(pw_cap, 248, 6);
    lv_obj_t *pw = text_at(card, file_server_password(), &ui_font_20, C_LIVE);
    lv_obj_set_pos(pw, 248, 24);

    link_label = text_at(page, link, &ui_font_20, 0x63cbe2);
    lv_obj_align(link_label, LV_ALIGN_TOP_MID, 0, 360);

    status_label = text_at(page, "", &ui_font_16, C_MUTED);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 394);

    activity_label = text_at(page, "", &ui_font_12, C_MUTED);
    lv_obj_align(activity_label, LV_ALIGN_TOP_MID, 0, 418);

    // Nothing can be transferred before the phone has joined the hotspot, and
    // that is the step people skip: the code opens a page that does not answer
    // yet, which looks like a broken code.
    lv_obj_t *hint = text_at(page, "也可手动连热点，再输入网址", &ui_font_12, 0x4a5666);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    refresh();
    next_refresh = 0;
    lv_screen_load(page);
    ESP_LOGI(TAG, "transfer page opened, %s", link);
}

void transfer_ui_close(void)
{
    if (!page) return;
    lv_obj_t *old = page;
    page = NULL;
    status_label = activity_label = link_label = NULL;
    // The hotspot goes down with the page: leaving it up would keep the radio
    // powered for a transfer nobody is watching.
    file_server_close();
    ui_nav_pop(old);
    ui_nav_forget(old);
    lv_obj_delete(old);
    ESP_LOGI(TAG, "transfer page closed");
}

bool transfer_ui_active(void) { return page != NULL; }

void transfer_ui_poll(void)
{
    if (!page) return;
    int64_t now = esp_timer_get_time();
    if (now < next_refresh) return;
    next_refresh = now + REFRESH_US;
    refresh();
}
