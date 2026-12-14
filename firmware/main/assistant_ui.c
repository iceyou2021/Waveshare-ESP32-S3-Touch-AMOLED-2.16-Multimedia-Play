#include "assistant_ui.h"
#include "assistant_portal.h"
#include "assistant_voice.h"
#include "assistant_scene.h"
#include "assistant_wifi.h"
#include "media_ui.h"
#include "ui_fonts.h"
#include "ui_transition.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>

static lv_obj_t *page, *status, *talk, *talk_label, *wifi_button;
static lv_obj_t *network_status;
static lv_obj_t *chat_page, *history, *empty_hint, *last_message;
static lv_obj_t *record_button,*latest_card,*latest_line;
static bool records_visible;
static uint32_t last_turn;
static bool last_user;
static bool setup, closing, leaving, stop_without_fade;
static bool talk_pressed_busy;
static int last_wifi, last_voice, last_busy;
static const char *last_portal_text;

enum { HISTORY_ROWS = 20, HISTORY_GAP = 12, BUBBLE_BYTES = 4096, HISTORY_BYTES = 8192 };
static char *history_cache;
static size_t history_size;
static bool history_dirty;
static void add_message(const assistant_chat_message_t *message);
static void save_history(void);
static void show_records(bool visible);

static lv_obj_t *label(const char *text, int x, int y, int width, const lv_font_t *font)
{
    lv_obj_t *obj = lv_label_create(page);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_width(obj, width);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_label_set_text(obj, text);
    return obj;
}

static lv_obj_t *button(const char *text, int x, int y, int width, int height, lv_event_cb_t click)
{
    lv_obj_t *obj = lv_button_create(page);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, width, height);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x20344d), 0);
    lv_obj_add_event_cb(obj, click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *caption = lv_label_create(obj);
    lv_label_set_text(caption, text);
    lv_obj_center(caption);
    return obj;
}

static void make_page(const char *title)
{
    if (page && page != chat_page) lv_obj_delete(page);
    page = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(page, lv_color_hex(0xedf3fa), 0);
    lv_obj_set_style_text_font(page, &ui_font_16, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    if (title) label(title, 30, 26, 420, &ui_font_28);
    last_wifi = last_voice = last_busy = -1;
}

static void set_enabled(lv_obj_t *obj, bool enabled)
{
    if (enabled) lv_obj_remove_state(obj, LV_STATE_DISABLED);
    else lv_obj_add_state(obj, LV_STATE_DISABLED);
}

static void destroy_assistant(void)
{
    assistant_portal_close();
    assistant_wifi_close();
    assistant_chat_message_t message;
    while (assistant_voice_next_message(&message)) {
        if (history) add_message(&message);
    }
    save_history();
    assistant_scene_close();
    if (chat_page && chat_page != page) lv_obj_delete(chat_page);
    lv_obj_delete(page);
    page = chat_page = history = empty_hint = last_message = NULL;
    record_button=latest_card=latest_line=NULL;
    records_visible=false;
    closing = leaving = stop_without_fade = false;
}

static void finish_assistant_exit(lv_anim_t *animation)
{
    destroy_assistant();
    ui_transition_panel_in(lv_screen_active(),NULL);
}

void assistant_ui_close(void)
{
    if (!page || leaving) return;
    if (assistant_voice_busy()) {
        closing = true;
        assistant_voice_cancel();
        lv_label_set_text(status, "正在结束语音，请稍候…");
        return;
    }
    if (stop_without_fade) {
        destroy_assistant();
        return;
    }
    leaving = true;
    ui_transition_panel_out(page, finish_assistant_exit);
}

void assistant_ui_stop(void)
{
    if (!page) return;
    if (leaving) {
        destroy_assistant();
        return;
    }
    stop_without_fade = true;
    assistant_ui_close();
}

static void close_clicked(lv_event_t *event)
{
    if(records_visible)show_records(false);
    else assistant_ui_close();
}
static void show_assistant(void);

static void talk_pressed(lv_event_t *event)
{
    (void)event;
    talk_pressed_busy = assistant_voice_busy();
}

static void talk_clicked(lv_event_t *event)
{
    assistant_voice_state_t voice = assistant_voice_state();
    if (talk_pressed_busy || assistant_voice_busy()) {
        // The reply can finish and reopen the mic between press and click.
        // Stopping must keep its meaning across that state change, rather than
        // submitting an empty recording (or the tap picked up by the mic).
        assistant_voice_cancel();
    } else if (assistant_wifi_state() == ASSISTANT_WIFI_CONNECTED) {
        bool binding = voice == ASSISTANT_VOICE_BINDING;
        if (!assistant_voice_start(binding ? ASSISTANT_VOICE_PROBE : ASSISTANT_VOICE_TALK, binding))
            lv_label_set_text(status, "语音资源暂不可用");
    }
}

static void return_clicked(lv_event_t *event)
{
    assistant_portal_close();
    assistant_wifi_close();
    assistant_wifi_open();
    show_assistant();
}

static void configure_clicked(lv_event_t *event)
{
    if (assistant_portal_open() != ESP_OK) {
        lv_label_set_text(status, "配网热点启动失败，请重试");
        return;
    }
    setup = true;
    lv_obj_add_flag(chat_page, LV_OBJ_FLAG_HIDDEN);
    make_page("手机配网");
    label("手机扫描二维码，或手动连接下方热点", 30, 72, 420, &ui_font_16);
    lv_obj_t *code = lv_qrcode_create(page);
    lv_qrcode_set_size(code, 144);
    lv_obj_align(code, LV_ALIGN_TOP_MID, 0, 105);
    lv_obj_set_style_border_color(code, lv_color_white(), 0);
    lv_obj_set_style_border_width(code, 8, 0);
    char payload[88];
    lv_snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;",
                assistant_portal_ssid(), assistant_portal_password());
    lv_qrcode_update(code, payload, strlen(payload));
    lv_label_set_text_fmt(label("", 32, 265, 416, &ui_font_20), "热点  %s", assistant_portal_ssid());
    lv_label_set_text_fmt(label("", 32, 296, 416, &ui_font_20), "密码  %s", assistant_portal_password());
    label("连上后点配网通知，或在浏览器打开", 32, 333, 416, &ui_font_16);
    label(ASSISTANT_PORTAL_URL, 32, 355, 416, &ui_font_24);
    network_status = label("", 32, 397, 416, &ui_font_16);
    last_portal_text = NULL;
    button("取消配网", 28, 427, 424, 39, return_clicked);
}

static lv_obj_t *flat(lv_obj_t *parent, uint32_t color, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

static void show_records(bool visible)
{
    records_visible=visible;
    assistant_scene_visible(!visible);
    if(visible) {
        lv_obj_remove_flag(history,LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(latest_card,LV_OBJ_FLAG_HIDDEN);
        if(!lv_obj_get_child_count(history))lv_obj_remove_flag(empty_hint,LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(history,LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(empty_hint,LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(latest_card,LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(lv_obj_get_child(record_button,0),visible?"人物":"记录");
}
static void records_clicked(lv_event_t *event) { show_records(!records_visible); }
static void set_subtitle(bool user,const char *text)
{
    if(latest_line)lv_label_set_text_fmt(latest_line,"%s：%s",user?"我":"小智",text);
}

static void append_bubble(bool user, const char *text)
{
    lv_obj_t *row = flat(history, 0x101821, 0);
    lv_obj_set_user_data(row, (void *)(uintptr_t)user);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, user ? LV_FLEX_FLOW_ROW_REVERSE : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, user ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 8, 0);

    lv_obj_t *avatar = flat(row, user ? 0x28614f : 0x304765, 11);
    lv_obj_set_size(avatar, 36, 36);
    lv_obj_t *initial = lv_label_create(avatar);
    lv_obj_set_style_text_font(initial, &ui_font_16, 0);
    lv_label_set_text(initial, user ? "我" : "智");
    lv_obj_center(initial);

    lv_obj_t *bubble = flat(row, user ? 0x244c40 : 0x202e3d, 14);
    lv_obj_set_size(bubble, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(bubble, 13, 0);
    lv_obj_set_style_pad_ver(bubble, 10, 0);
    last_message = lv_label_create(bubble);
    lv_obj_set_style_text_font(last_message, &ui_font_chat, 0);
    lv_obj_set_style_text_line_space(last_message, 3, 0);
    lv_obj_set_style_max_width(last_message, 320, 0);
    lv_label_set_long_mode(last_message, LV_LABEL_LONG_WRAP);
    lv_label_set_text(last_message, text);
}

static const char *bubble_text(lv_obj_t *row)
{
    return lv_label_get_text(lv_obj_get_child(lv_obj_get_child(row, 1), 0));
}

static void save_history(void)
{
    if (!history_dirty || !history) return;
    if (!history_cache) history_cache = heap_caps_malloc(HISTORY_BYTES, MALLOC_CAP_SPIRAM);
    if (!history_cache) return;

    unsigned count = lv_obj_get_child_count(history);
    unsigned first = count;
    size_t bytes = 0;
    while (first) {
        size_t record = strlen(bubble_text(lv_obj_get_child(history, first - 1))) + 2;
        if (record > HISTORY_BYTES - bytes) break;
        bytes += record;
        --first;
    }
    // Each record stores its side followed by a NUL-terminated UTF-8 string.
    history_size = 0;
    for (unsigned i = first; i < count; ++i) {
        lv_obj_t *row = lv_obj_get_child(history, i);
        const char *text = bubble_text(row);
        size_t length = strlen(text) + 1;
        history_cache[history_size++] = lv_obj_get_user_data(row) != NULL;
        memcpy(history_cache + history_size, text, length);
        history_size += length;
    }

    nvs_handle_t handle;
    esp_err_t result = nvs_open("chat_history", NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, "recent_v1", history_cache, history_size);
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result != ESP_OK) ESP_LOGW("chat", "History save failed: %s", esp_err_to_name(result));
    else ESP_LOGI("chat", "History saved rows=%u", count - first);
    history_dirty = false;
}

static void restore_history(void)
{
    if (!history_cache) {
        history_cache = heap_caps_malloc(HISTORY_BYTES, MALLOC_CAP_SPIRAM);
        if (!history_cache) return;
        nvs_handle_t handle;
        if (nvs_open("chat_history", NVS_READONLY, &handle) == ESP_OK) {
            size_t bytes = HISTORY_BYTES;
            if (nvs_get_blob(handle, "recent_v1", history_cache, &bytes) == ESP_OK) history_size = bytes;
            nvs_close(handle);
        }
    }
    unsigned count = 0;
    for (size_t pos = 0; pos + 1 < history_size && count < HISTORY_ROWS; ++count) {
        unsigned char user = history_cache[pos++];
        const char *text = history_cache + pos;
        const char *end = memchr(text, '\0', history_size - pos);
        if (user > 1 || !end) break;
        append_bubble(user, text);
        pos = end - history_cache + 1;
    }
    last_message = NULL;
    if (count) {
        lv_obj_add_flag(empty_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(history);
        lv_obj_scroll_to_y(history, lv_obj_get_scroll_bottom(history), LV_ANIM_OFF);
        ESP_LOGI("chat", "History restored rows=%u", count);
        lv_obj_t *row=lv_obj_get_child(history,-1);
        set_subtitle(lv_obj_get_user_data(row)!=NULL,bubble_text(row));
    }
}

static void add_message(const assistant_chat_message_t *message)
{
    set_subtitle(message->user,message->text);
    bool follow = lv_obj_get_scroll_bottom(history) <= 18 && !lv_obj_is_scrolling(history);
    int32_t removed = 0;
    int32_t position = lv_obj_get_scroll_y(history);
    bool same = last_message && message->turn == last_turn && message->user == last_user;
    if (same && message->user) {
        if (!strcmp(lv_label_get_text(last_message), message->text)) return;
        lv_label_set_text(last_message, message->text);
    } else if (same && strlen(lv_label_get_text(last_message)) + strlen(message->text) + 2 <= BUBBLE_BYTES) {
        lv_label_ins_text(last_message, LV_LABEL_POS_LAST, "\n");
        lv_label_ins_text(last_message, LV_LABEL_POS_LAST, message->text);
    } else {
        if (lv_obj_get_child_count(history) >= HISTORY_ROWS) {
            lv_obj_t *oldest = lv_obj_get_child(history, 0);
            removed = lv_obj_get_height(oldest) + HISTORY_GAP;
            lv_obj_delete(oldest);
        }
        append_bubble(message->user, message->text);
        last_turn = message->turn;
        last_user = message->user;
    }
    lv_obj_add_flag(empty_hint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(history);
    history_dirty = true;
    if (follow) {
        lv_obj_scroll_to_y(history, lv_obj_get_scroll_y(history) + lv_obj_get_scroll_bottom(history), LV_ANIM_OFF);
    } else if (removed) {
        lv_obj_scroll_to_y(history, LV_MAX(0, position - removed), LV_ANIM_OFF);
    }
}

static void show_assistant(void)
{
    setup = false;
    if (chat_page) {
        lv_obj_delete(page);
        page = chat_page;
        lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
        last_wifi = last_voice = last_busy = -1;
        return;
    }
    make_page(NULL);
    chat_page = page;
    assistant_scene_create(page,talk_clicked);
    lv_obj_set_ext_click_area(button(LV_SYMBOL_LEFT, 23, 16, 43, 40, close_clicked), 12);
    label("小智助手", 79, 19, 168, &ui_font_24);
    record_button=button("记录",260,16,88,40,records_clicked);
    wifi_button = button("配网", 360, 16, 96, 40, configure_clicked);
    lv_obj_set_ext_click_area(record_button,4);
    lv_obj_set_ext_click_area(wifi_button,4);
    latest_card=flat(page,0x142334,14);
    lv_obj_set_pos(latest_card,21,320);lv_obj_set_size(latest_card,438,66);
    lv_obj_set_style_bg_opa(latest_card,LV_OPA_90,0);
    lv_obj_remove_flag(latest_card,LV_OBJ_FLAG_CLICKABLE);
    latest_line=lv_label_create(latest_card);
    lv_obj_set_pos(latest_line,13,4);lv_obj_set_size(latest_line,412,58);
    lv_obj_set_style_text_font(latest_line,&ui_font_chat,0);
    lv_label_set_long_mode(latest_line,LV_LABEL_LONG_DOT);
    lv_label_set_text(latest_line,"轻点人物，和小智聊一会儿\n识别文字和回复会显示在这里");
    history = flat(page, 0x101821, 16);
    lv_obj_set_pos(history, 21, 67);
    lv_obj_set_size(history, 438, 319);
    lv_obj_add_flag(history, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(history, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(history, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_bg_color(history, lv_color_hex(0x536579), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(history, LV_OPA_70, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(history, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(history, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_all(history, 11, 0);
    lv_obj_set_style_pad_row(history, HISTORY_GAP, 0);
    lv_obj_set_flex_flow(history, LV_FLEX_FLOW_COLUMN);
    empty_hint = label("说句话，开始聊天\n对话文字会显示在这里", 61, 191, 358, &ui_font_20);
    lv_obj_set_style_text_align(empty_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(empty_hint, lv_color_hex(0xaab8c7), 0);
    lv_obj_set_style_text_line_space(empty_hint, 8, 0);
    status = label("", 28, 390, 424, &ui_font_16);
    lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status, lv_color_hex(0xaab8c7), 0);
    talk = button("开始对话", 28, 421, 424, 43, talk_clicked);
    talk_pressed_busy = false;
    lv_obj_add_event_cb(talk, talk_pressed, LV_EVENT_PRESSED, NULL);
    talk_label = lv_obj_get_child(talk, 0);
    lv_obj_set_style_text_font(talk_label, &ui_font_20, 0);
    lv_obj_set_style_bg_color(talk, lv_color_hex(0x2c6354), 0);
    restore_history();
    show_records(false);
    ui_transition_panel_in(page,NULL);
}

void assistant_ui_open(void)
{
    if (page) return;
#ifdef AMOLED_SILENT_QA
    // The quiet validation build intentionally has no speaker codec. Its
    // visual UI, history and Wi-Fi setup remain available for inspection.
    media_ui_close();
#else
    if (!media_ui_prepare_assistant()) return;
#endif
    assistant_wifi_open();
    show_assistant();
    assistant_ui_poll();
}

static void update_setup(void)
{
    assistant_portal_state_t portal = assistant_portal_poll();
    if (portal == ASSISTANT_PORTAL_DONE) {
        assistant_portal_close();
        show_assistant();
        return;
    }
    const char *text = "热点已开启，等待手机连接";
    if (assistant_wifi_ap_clients()) text = "手机已连上热点，正在分配地址…";
    if (assistant_wifi_ap_has_lease()) text = "手机已获得地址，请打开配网页";
    if (assistant_portal_browser_opened()) text = "配网页已打开，请在手机上操作";
    if (portal == ASSISTANT_PORTAL_SCANNING) text = "正在扫描附近网络…";
    if (portal == ASSISTANT_PORTAL_CONNECTING) text = "开发板正在连接无线网络…";
    if (portal == ASSISTANT_PORTAL_FAILED) text = "连接失败，请在手机上重试";
    if (portal == ASSISTANT_PORTAL_CONNECTED) text = "已连接，即将返回小智助手";
    if (text != last_portal_text) {
        lv_label_set_text(network_status, text);
        last_portal_text = text;
    }
}

static void update_assistant(assistant_wifi_state_t wifi, assistant_voice_state_t voice, bool busy)
{
    if (wifi == last_wifi && voice == last_voice && busy == last_busy) return;
    last_wifi = wifi;
    last_voice = voice;
    last_busy = busy;
    const char *text = "请先配置无线网络";
    const char *action = "开始对话";
    if (wifi == ASSISTANT_WIFI_CONNECTED) text = "网络已连接，点击开始对话";
    if (wifi == ASSISTANT_WIFI_CONNECTING) text = "正在连接已保存的网络…";
    if (wifi == ASSISTANT_WIFI_FAILED) text = "网络连接失败，可重新配置";
    switch (voice) {
    case ASSISTANT_VOICE_CONNECTING: text = "正在连接小智服务…"; break;
    case ASSISTANT_VOICE_READY: text = "已连接小智，可以开始对话"; break;
    case ASSISTANT_VOICE_LISTENING: text = "正在聆听，停顿后自动提交"; break;
    case ASSISTANT_VOICE_WAITING: text = "正在等待小智回复…"; break;
    case ASSISTANT_VOICE_SPEAKING: text = "正在播放语音，说完可接着讲"; break;
    case ASSISTANT_VOICE_COMPLETE: text = "对话已结束，点击可继续"; break;
    case ASSISTANT_VOICE_TESTING: text = "正在本地录音，稍后自动回放"; break;
    case ASSISTANT_VOICE_TEST_DONE: text = "本地试音完成"; break;
    case ASSISTANT_VOICE_TIME_ERROR: text = "校时失败，请检查网络"; break;
    case ASSISTANT_VOICE_NETWORK_ERROR: text = "小智连接或回复超时，请重试"; break;
    case ASSISTANT_VOICE_PROTOCOL_ERROR: text = "服务返回的对话协议暂不支持"; break;
    case ASSISTANT_VOICE_AUDIO_ERROR: text = "语音设备暂不可用"; break;
    default: break;
    }
    if (voice == ASSISTANT_VOICE_BINDING) {
        lv_label_set_text_fmt(status, "绑定码 %s · 前往小智控制台添加", assistant_voice_binding_code());
        action = "检查绑定";
    } else {
        lv_label_set_text(status, text);
    }
    if (busy) action = "结束对话";
    lv_label_set_text(talk_label, action);
    set_enabled(talk, busy || wifi == ASSISTANT_WIFI_CONNECTED);
    set_enabled(wifi_button, !busy);
}

void assistant_ui_poll(void)
{
    if (!page || leaving) return;
    assistant_wifi_poll();
    if (closing) {
        if (!assistant_voice_busy()) assistant_ui_close();
        return;
    }
    assistant_wifi_state_t wifi = assistant_wifi_state();
    if (setup) update_setup();
    else {
        update_assistant(wifi, assistant_voice_state(), assistant_voice_busy());
        assistant_scene_poll(assistant_voice_state(),assistant_voice_emotion());
        assistant_chat_message_t message;
        unsigned count = 0;
        while (count < 4 && assistant_voice_next_message(&message)) {
            add_message(&message);
            ++count;
        }
        if (count < 4 && !assistant_voice_busy()) save_history();
    }
}

bool assistant_ui_active(void) { return page != NULL; }

void assistant_ui_check_service(bool test_reply)
{
    if (page && !setup && !closing && !leaving && assistant_wifi_state() == ASSISTANT_WIFI_CONNECTED)
        assistant_voice_start(test_reply ? ASSISTANT_VOICE_REPLY_TEST : ASSISTANT_VOICE_PROBE,
                              assistant_voice_state() == ASSISTANT_VOICE_BINDING);
}

void assistant_ui_test_transcript(void)
{
    if (page && !setup && !closing && !leaving) assistant_voice_test_transcript();
}

void assistant_ui_preview_scene(void)
{
    if(page && !setup && !closing && !leaving) {
        show_records(false);
        assistant_scene_preview();
    }
}
