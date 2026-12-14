#include "boot_anim.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "media_image.h"
#include "media_video.h"

#define TAG "bootanim"

// A still frame is a splash, not a slideshow: hold it long enough to be seen and
// no longer, otherwise every power-on gains two seconds of dead time.
#define IMAGE_HOLD_MAX_MS 2000
#define IMAGE_HOLD_MIN_MS 600

static boot_anim_blit_t blit_frame;
static boot_anim_refresh_t refresh_lock;

void boot_anim_init(boot_anim_blit_t blit, boot_anim_refresh_t refresh)
{
    blit_frame = blit;
    refresh_lock = refresh;
}

const char *boot_anim_name(const char *path)
{
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

bool boot_anim_is_video(const char *path)
{
    const char *dot = path ? strrchr(path, '.') : NULL;
    return dot && !strcasecmp(dot, ".avi");
}

// The clip's own audio track is dropped instead of being decoded to the speaker.
// media_video still calls these on the audio path, so they have to exist.
static esp_err_t anim_audio_configure(uint32_t rate) { (void)rate; return ESP_OK; }
static esp_err_t anim_audio_write(const void *data, size_t bytes) { (void)data; (void)bytes; return ESP_OK; }
static void anim_audio_mute(bool mute) { (void)mute; }

static bool play_image(const char *path, uint32_t limit_ms)
{
    media_image_t image;
    if (media_image_load(path, &image) != ESP_OK) {
        ESP_LOGW(TAG, "cannot decode %s", path);
        return false;
    }
    uint32_t hold = limit_ms > IMAGE_HOLD_MAX_MS ? IMAGE_HOLD_MAX_MS : limit_ms;
    if (hold < IMAGE_HOLD_MIN_MS) hold = IMAGE_HOLD_MIN_MS;

    lv_obj_t *page = lv_obj_create(NULL);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_t *view = lv_image_create(page);
    lv_image_set_src(view, &image.descriptor);
    // Anything larger than the panel is scaled down; smaller pictures keep their
    // own size and are centred with black around them, like the photo page.
    const uint32_t w = image.descriptor.header.w, h = image.descriptor.header.h;
    if (w > 480 || h > 480) {
        uint32_t sx = 480 * 256 / w, sy = 480 * 256 / h;
        lv_image_set_scale(view, sx < sy ? sx : sy);
    }
    lv_obj_center(view);
    // Whatever was on screen when the animation started has to come back: the
    // same player is used for a rehearsal from the settings page, not just at
    // power-on where the screen behind it is still blank.
    lv_obj_t *previous = lv_screen_active();
    lv_screen_load(page);
    lv_refr_now(NULL);

    for (uint32_t waited = 0; waited < hold; waited += 20) {
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (previous) {
        lv_screen_load(previous);
    } else {
        // No screen to return to (first boot): the home page is built on
        // whatever lv_screen_active() returns, so leave a clean one behind.
        lv_obj_t *blank = lv_obj_create(NULL);
        lv_screen_load(blank);
    }
    lv_obj_delete(page);
    media_image_free(&image);
    ESP_LOGI(TAG, "still %ux%u held %u ms", (unsigned)w, (unsigned)h, (unsigned)hold);
    return true;
}

static bool play_video(const char *path, uint32_t limit_ms)
{
    if (!blit_frame) return false;
    media_video_audio_t audio = {
        .configure = anim_audio_configure, .write = anim_audio_write, .mute = anim_audio_mute,
    };
    media_video_info_t info;
    if (media_video_open(path, audio, &info) != ESP_OK) {
        ESP_LOGW(TAG, "cannot open %s", path);
        return false;
    }
    if (refresh_lock) refresh_lock(true);
    bool started = false, drawn = false;
    media_video_frame_t *shown = NULL, *pending = NULL;
    const int64_t began = esp_timer_get_time();
    uint32_t frames = 0, total_frames = info.frame_count;
    while (esp_timer_get_time() - began < (int64_t)limit_ms * 1000) {
        esp_err_t failure = media_video_error();
        if (failure != ESP_OK) {
            ESP_LOGW(TAG, "playback error %s", esp_err_to_name(failure));
            break;
        }
        if (!started) {
            if (!media_video_buffered()) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            if (!media_video_start_if_ready()) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
            started = true;
        }
        if (!pending) pending = media_video_take();
        if (pending &&
            media_video_position_us() >= (int64_t)media_video_frame_time(&info, pending->index)) {
            media_video_prepare_direct(pending);
            int64_t start = esp_timer_get_time();
            if (blit_frame(&pending->image) == ESP_OK) {
                drawn = true;
                ++frames;
            }
            media_video_presented(pending->index, esp_timer_get_time() - start);
            media_video_release(shown);
            shown = pending;
            pending = NULL;
        }
        if (media_video_finished()) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    media_video_release(shown);
    media_video_release(pending);
    media_video_stop();
    if (refresh_lock) refresh_lock(false);
    // The panel was written behind LVGL's back, so the screen underneath has to
    // be repainted from scratch once the refresh timer runs again.
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(TAG, "clip %s shown=%u of %u", path, (unsigned)frames, (unsigned)total_frames);
    return drawn;
}

bool boot_anim_play(const char *path, uint32_t limit_ms)
{
    if (!path || !path[0]) return false;
    if (!limit_ms) limit_ms = 3000;
    ESP_LOGI(TAG, "%s: %s limit_ms=%u", boot_anim_is_video(path) ? "clip" : "still", path,
             (unsigned)limit_ms);
    bool played = boot_anim_is_video(path) ? play_video(path, limit_ms) : play_image(path, limit_ms);
    ESP_LOGI(TAG, "done %s played=%d", boot_anim_name(path), played);
    return played;
}
