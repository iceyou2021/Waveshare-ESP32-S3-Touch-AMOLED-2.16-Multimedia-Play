#include "recorder_ui.h"
#include "files_ui.h"
#include "media_ui.h"
#include "board_status.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RECORDINGS "/sdcard/recordings"
#define TEMP_RECORDING RECORDINGS "/.recording.tmp"
enum { RATE = 16000, FRAME_SAMPLES = 320, MAX_SECONDS = 600 };
typedef enum { IDLE, RECORDING, SAVED, FAILED } record_state_t;
static esp_codec_dev_handle_t mic;
static atomic_int state;
static atomic_bool stop_requested;
static atomic_uint sample_count;
static char output_path[96];
static lv_obj_t *page, *elapsed, *status, *record_label, *list_button, *play_button;
static bool last_saved;
static int shown_state = -1;
static unsigned shown_seconds;

static void le16(uint8_t *p, unsigned n)
{
    p[0] = n;
    p[1] = n >> 8;
}

static void le32(uint8_t *p, unsigned n)
{
    le16(p, n);
    le16(p + 2, n >> 16);
}

static bool write_header(FILE *file, unsigned bytes)
{
    uint8_t header[44] = "RIFF";
    le32(header + 4, bytes + 36);
    memcpy(header + 8, "WAVEfmt ", 8);
    le32(header + 16, 16);
    le16(header + 20, 1);
    le16(header + 22, 1);
    le32(header + 24, RATE);
    le32(header + 28, RATE * 2);
    le16(header + 32, 2);
    le16(header + 34, 16);
    memcpy(header + 36, "data", 4);
    le32(header + 40, bytes);
    return fseek(file, 0, SEEK_SET) == 0 && fwrite(header, 1, sizeof(header), file) == sizeof(header);
}

static void record_task(void *argument)
{
    FILE *file = fopen(TEMP_RECORDING, "wb");
    bool ok = file && write_header(file, 0);
    esp_codec_dev_sample_info_t format = {.sample_rate = RATE, .bits_per_sample = 16, .channel = 2};
    bool opened = ok && esp_codec_dev_open(mic, &format) == ESP_CODEC_DEV_OK;
    ok = opened && esp_codec_dev_set_in_gain(mic, 24.0f) == ESP_CODEC_DEV_OK;
    unsigned samples = 0;
    int16_t pcm[FRAME_SAMPLES * 2];
    for (int warmup = 0; ok && !atomic_load(&stop_requested) && warmup < 15; ++warmup)
        ok = esp_codec_dev_read(mic, pcm, sizeof(pcm)) == ESP_CODEC_DEV_OK;
    while (ok && !atomic_load(&stop_requested) && samples < RATE * MAX_SECONDS) {
        if (esp_codec_dev_read(mic, pcm, sizeof(pcm)) != ESP_CODEC_DEV_OK) {
            ok = false;
            break;
        }
        for (unsigned i = 0; i < FRAME_SAMPLES; ++i) pcm[i] = pcm[2 * i];
        ok = fwrite(pcm, sizeof(*pcm), FRAME_SAMPLES, file) == FRAME_SAMPLES;
        if (ok) {
            samples += FRAME_SAMPLES;
            atomic_store(&sample_count, samples);
        }
    }
    if (opened) esp_codec_dev_close(mic);
    ok = ok && samples && write_header(file, samples * sizeof(*pcm));
    if (file && fclose(file)) ok = false;
    if (ok) ok = rename(TEMP_RECORDING, output_path) == 0;
    if (!ok) unlink(TEMP_RECORDING);
    ESP_LOGI("recorder", "recording %s samples=%u file=%s", ok ? "saved" : "failed", samples, output_path);
    atomic_store(&state, ok ? SAVED : FAILED);
    vTaskDelete(NULL);
}

bool recorder_ui_busy(void) { return atomic_load(&state) == RECORDING; }

static void start_stop(lv_event_t *event)
{
    if (recorder_ui_busy()) {
        atomic_store(&stop_requested, true);
        lv_label_set_text(status, "正在保存…");
        return;
    }
    if (!mic || (mkdir(RECORDINGS, 0775) && errno != EEXIST) || !media_ui_prepare_assistant()) {
        lv_label_set_text(status, "录音不可用，请检查存储卡");
        return;
    }
    struct tm now = {0};
    bool valid_time = false;
    board_time_t rtc;
    if (board_status_rtc_get(&rtc)) {
        now.tm_year = rtc.year - 1900;
        now.tm_mon = rtc.month - 1;
        now.tm_mday = rtc.day;
        now.tm_hour = rtc.hour;
        now.tm_min = rtc.minute;
        now.tm_sec = rtc.second;
        valid_time = true;
    } else if (time(NULL) >= 1735689600) {
        time_t timestamp = time(NULL);
        struct tm *utc = gmtime_r(&timestamp, &now);
        if (utc) {
            timestamp += 8 * 60 * 60;
            valid_time = gmtime_r(&timestamp, &now) != NULL;
        }
    }
    if (!valid_time) {
        // Recording must remain available without a working RTC or network.
        // A monotonically numbered fallback avoids inventing a wrong date.
        for (unsigned suffix = 1; suffix < 10000; ++suffix) {
            if (suffix == 1)
                snprintf(output_path, sizeof(output_path), RECORDINGS "/memo-%04u.wav", suffix);
            else
                snprintf(output_path, sizeof(output_path), RECORDINGS "/memo-%04u.wav", suffix);
            struct stat info;
            if (stat(output_path, &info) && errno == ENOENT) break;
            if (suffix == 9999) {
                lv_label_set_text(status, "无法创建录音文件");
                return;
            }
        }
        goto start_recording;
    }
    char stamp[24];
    if (!strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &now)) {
        lv_label_set_text(status, "无法读取当前日期时间");
        return;
    }
    unsigned suffix;
    for (suffix = 0; suffix < 10000; ++suffix) {
        if (suffix)
            snprintf(output_path, sizeof(output_path), RECORDINGS "/%s-%02u.wav", stamp, suffix);
        else
            snprintf(output_path, sizeof(output_path), RECORDINGS "/%s.wav", stamp);
        struct stat info;
        if (stat(output_path, &info) && errno == ENOENT) break;
    }
    if (suffix == 10000) {
        lv_label_set_text(status, "无法创建录音文件");
        return;
    }
start_recording:
    atomic_store(&sample_count, 0);
    last_saved = false;
    atomic_store(&stop_requested, false);
    atomic_store(&state, RECORDING);
    shown_state = -1;
    if (xTaskCreate(record_task, "memo", 6144, NULL, 4, NULL) != pdPASS)
        atomic_store(&state, FAILED);
}

void recorder_ui_close(void)
{
    if (recorder_ui_busy()) atomic_store(&stop_requested, true);
    if (page) lv_obj_delete(page);
    page = NULL;
}

static void back(lv_event_t *event)
{
    if (recorder_ui_busy()) {
        atomic_store(&stop_requested, true);
        lv_label_set_text(status, "正在保存…");
    } else recorder_ui_close();
}

static void recordings(lv_event_t *event)
{
    if (recorder_ui_busy()) return;
    recorder_ui_close();
    files_ui_open(MEDIA_MUSIC, RECORDINGS);
}

static void listen(lv_event_t *event)
{
    if (last_saved && !recorder_ui_busy() && media_ui_play_path(output_path)) recorder_ui_close();
    else lv_label_set_text(status, "无法打开文件");
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    return obj;
}

static lv_obj_t *button(const char *text, int x, int y, int w, int h, lv_event_cb_t callback)
{
    lv_obj_t *obj = lv_button_create(page);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x22364c), 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x1a2533), LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    ui_input_attach(obj);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_center(label(obj, text, &ui_font_20, 0xedf3fa));
    return obj;
}

void recorder_ui_open(esp_codec_dev_handle_t microphone)
{
    recorder_ui_close();
    mic = microphone;
    page = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(button(LV_SYMBOL_LEFT, 24, 16, 46, 46, back), 12);
    lv_obj_set_pos(label(page, "录音备忘", &ui_font_28, 0xedf3fa), 88, 21);
    elapsed = label(page, "00:00", &ui_font_28, 0x83dbc5);
    lv_obj_align(elapsed, LV_ALIGN_TOP_MID, 0, 139);
    status = label(page, "", &ui_font_16, 0xb5c3d4);
    lv_obj_set_width(status, 424);
    lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 197);
    record_label = lv_obj_get_child(button("开始录音", 28, 268, 424, 66, start_stop), 0);
    list_button = button("录音文件", 28, 355, 206, 60, recordings);
    play_button = button("回听", 246, 355, 206, 60, listen);
    shown_state = -1;
    shown_seconds = UINT32_MAX;
    recorder_ui_poll();
}

void recorder_ui_poll(void)
{
    int current = atomic_load(&state);
    if (current == SAVED) {
        // Only the new file needs indexing; a full card rescan used to freeze
        // the main loop and all touch input right after saving.
        media_ui_add_path(output_path);
        last_saved = true;
        atomic_store(&state, IDLE);
    }
    if (!page) return;
    unsigned seconds = atomic_load(&sample_count) / RATE;
    if (shown_seconds != seconds) {
        shown_seconds = seconds;
        lv_label_set_text_fmt(elapsed, "%02u:%02u", seconds / 60, seconds % 60);
    }
    if (shown_state == current || (shown_state == SAVED && current == IDLE)) return;
    shown_state = current;
    lv_label_set_text(record_label, current == RECORDING ? "停止并保存" : "开始录音");
    if (current == RECORDING) lv_obj_add_state(list_button, LV_STATE_DISABLED);
    else lv_obj_remove_state(list_button, LV_STATE_DISABLED);
    if (last_saved) lv_obj_remove_state(play_button, LV_STATE_DISABLED);
    else lv_obj_add_state(play_button, LV_STATE_DISABLED);
    const char *filename = strrchr(output_path, '/');
    if (current == SAVED) lv_label_set_text_fmt(status, "已保存 %s", filename + 1);
    else lv_label_set_text(status, current == FAILED ? "录音未保存，请检查存储卡" :
                                 current == RECORDING ? "正在录音" : "单次最多 10 分钟");
}
