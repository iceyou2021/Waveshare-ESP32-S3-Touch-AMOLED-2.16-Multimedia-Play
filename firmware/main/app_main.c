#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/sdmmc_host.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_codec_dev.h"
#include "boot_anim.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_co5300.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <sys/time.h>
#include <sys/stat.h>
#include <time.h>
#include "lvgl.h"
#include "sdmmc_cmd.h"
#include "media_ui.h"
#include "home_ui.h"
#include "ui_fonts.h"
#include "board_status.h"
#include "charge_ui.h"
#include "clock_ui.h"
#include "reader_ui.h"
#include "files_ui.h"
#include "recorder_ui.h"
#include "game_ui.h"
#include "toy_ui.h"
#include "display_control.h"
#include "media_settings.h"
#include "weather_places.h"
#include "usb_storage_mode.h"
#include "media_transfer.h"
#include "assistant_ui.h"
#include "assistant_wifi.h"
#include "time_sync.h"
#include "assistant_portal.h"
#include "assistant_voice.h"
#include "tools_ui.h"
#include "battery_ui.h"
#include "file_server.h"
#include "transfer_ui.h"
#include "ui_transition.h"
#include "ui_nav.h"

enum { WIDTH = 480, HEIGHT = 480, LINES = 80, TEST_FRAMES = 240 };
static const char *TAG = "media";
static const gpio_num_t SCREEN_KEY = GPIO_NUM_18;
static esp_lcd_panel_handle_t panel;
static esp_lcd_panel_io_handle_t panel_io;
static int panel_brightness = 100;
static esp_lcd_touch_handle_t touch;
static lv_indev_t *touch_input;
static bool screen_off, touch_wait_release;
static bool screen_aod;  // screen is dark but the clock overlay is still drawn
static int64_t screen_off_at;
static atomic_uint screen_key_presses;
static atomic_bool shutdown_request;   // user held the side key; shut down from the main loop
static atomic_llong last_activity_us;
static esp_codec_dev_handle_t speaker;
static SemaphoreHandle_t transfer_done;
static uint16_t *draw_buffer;
static uint8_t *video_dma;
static uint32_t video_full_writes, video_region_writes, video_identical_frames;
static uint64_t video_region_pixels;
static int64_t video_region_sum_us, video_region_max_us;
static bool request_benchmark, request_tone;
static unsigned touch_count;
static char diagnostic_touch;
static int diagnostic_x, diagnostic_y;
static char diagnostic_point[24];
// "x,y" is a tap, "x,yL" holds long enough to reach LVGL's long-press event,
// and "x,yD" is two taps 180 ms apart. A single tap and a double tap cannot be
// told apart otherwise: every injected press is held for 340 ms, which already
// exceeds any sane double-tap window.
static bool diagnostic_long;
static bool diagnostic_double;
static unsigned diagnostic_point_size;
static bool diagnostic_read_point;
static int64_t diagnostic_touch_start;

static bool transfer_complete(esp_lcd_panel_io_handle_t io,
                              esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(transfer_done, &wake);
    return wake == pdTRUE;
}

static void panel_wait(void)
{
    // If DMA times out it may still own the buffer. Stop instead of reusing it.
    if (xSemaphoreTake(transfer_done, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGE(TAG, "display DMA completion timeout");
        abort();
    }
}

static void panel_write(int x1, int y1, int x2, int y2, const void *pixels)
{
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, x1, y1, x2, y2, pixels));
    panel_wait();
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    // The direct video sender composites the same controls into its DMA stripes.
    // The AOD overlay keeps the panel lit at low brightness, so its pixels still
    // have to reach the panel; only a fully dark screen may drop them. Losing
    // them here froze the always-on clock at the moment the screen went off.
    if ((!screen_off || screen_aod) && !media_ui_video_running()) {
        lv_draw_sw_rgb565_swap(pixels, lv_area_get_width(area) * lv_area_get_height(area));
        panel_write(area->x1, area->y1, area->x2 + 1, area->y2 + 1, pixels);
    }
    lv_display_flush_ready(display);
}

static void prepare_video_rows(uint8_t *dest, const lv_image_dsc_t *image, unsigned first,
                               unsigned rows, const media_video_hud_t *hud)
{
    unsigned width = image->header.w, height = image->header.h;
    unsigned left = ((WIDTH - width) / 2) & ~1, top = ((HEIGHT - height) / 2) & ~1;
    if (!hud && width == WIDTH && height == HEIGHT) {
        memcpy(dest, image->data + first * image->header.stride, WIDTH * rows * 2);
        return;
    }
    for (unsigned i = 0; i < rows; ++i, dest += WIDTH * 2) {
        unsigned y = first + i;
        if (hud && hud->top && y < hud->top->header.h) {
            memcpy(dest, hud->top->data + y * hud->top->header.stride, WIDTH * 2);
        } else if (hud && hud->bottom && y >= HEIGHT - hud->bottom->header.h) {
            unsigned hud_y = y - (HEIGHT - hud->bottom->header.h);
            const lv_draw_buf_t *layer = hud->bottom;
            if (hud->timeline && hud_y >= hud->timeline_y &&
                hud_y < hud->timeline_y + hud->timeline->header.h) {
                hud_y -= hud->timeline_y;
                layer = hud->timeline;
            }
            memcpy(dest, layer->data + hud_y * layer->header.stride, WIDTH * 2);
        } else if (y >= top && y < top + height) {
            if (width != WIDTH) memset(dest, 0, WIDTH * 2);
            memcpy(dest + left * 2, image->data + (y - top) * image->header.stride, width * 2);
        } else {
            memset(dest, 0, WIDTH * 2);
        }
        if (hud && hud->volume && y >= hud->volume_y && y - hud->volume_y < hud->volume->header.h) {
            unsigned hud_y = y - hud->volume_y;
            memcpy(dest + hud->volume_x * 2, hud->volume->data + hud_y * hud->volume->header.stride,
                   hud->volume->header.w * 2);
        }
        if (hud && hud->brightness && y >= hud->brightness_y &&
            y - hud->brightness_y < hud->brightness->header.h) {
            unsigned hud_y = y - hud->brightness_y;
            memcpy(dest + hud->brightness_x * 2,
                   hud->brightness->data + hud_y * hud->brightness->header.stride,
                   hud->brightness->header.w * 2);
        }
    }
}

static bool send_changed_region(const lv_image_dsc_t *image, const lv_image_dsc_t *previous)
{
    const unsigned stride = WIDTH * sizeof(uint16_t);
    unsigned changed_samples = 0;
    // Skip the comparison for footage with motion across most of the screen.
    for (unsigned y = 40; y < HEIGHT; y += 80) {
        if (memcmp(image->data + y * stride, previous->data + y * stride, stride) &&
            ++changed_samples > 2) return false;
    }

    unsigned left = WIDTH, right = 0, top = HEIGHT, bottom = 0;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        const uint8_t *row = image->data + y * stride;
        const uint8_t *old = previous->data + y * stride;
        if (!memcmp(row, old, stride)) continue;
        // CO5300 windows are aligned to two pixels. Compare in those units.
        unsigned first = 0, end = WIDTH;
        while (memcmp(row + first * 2, old + first * 2, 4) == 0) first += 2;
        while (memcmp(row + (end - 2) * 2, old + (end - 2) * 2, 4) == 0) end -= 2;
        if (first < left) left = first;
        if (end > right) right = end;
        if (top == HEIGHT) top = y & ~1u;
        bottom = (y + 2) & ~1u;
        if ((right - left) * (bottom - top) > WIDTH * LINES) return false;
    }
    if (!bottom) {
        ++video_identical_frames;
        return true;
    }
    unsigned row_bytes = (right - left) * 2;
    uint8_t *dest = (uint8_t *)draw_buffer;
    for (unsigned y = top; y < bottom; ++y, dest += row_bytes)
        memcpy(dest, image->data + y * stride + left * 2, row_bytes);
    int64_t start = esp_timer_get_time();
    panel_write(left, top, right, bottom, draw_buffer);
    int64_t elapsed = esp_timer_get_time() - start;
    ++video_region_writes;
    video_region_pixels += (right - left) * (bottom - top);
    video_region_sum_us += elapsed;
    if (elapsed > video_region_max_us) video_region_max_us = elapsed;
    return true;
}

static esp_err_t present_video(const lv_image_dsc_t *image, const lv_image_dsc_t *previous,
                               const media_video_hud_t *hud)
{
    if (!image) {
        if (video_full_writes || video_region_writes || video_identical_frames)
            ESP_LOGI(TAG, "VIDEO_WRITES full=%u region=%u unchanged=%u region_avg_pixels=%.0f region_avg_ms=%.2f region_max_ms=%.2f",
                     video_full_writes, video_region_writes, video_identical_frames,
                     video_region_writes ? (double)video_region_pixels / video_region_writes : 0,
                     video_region_writes ? video_region_sum_us / (1000.0 * video_region_writes) : 0,
                     video_region_max_us / 1000.0);
        video_full_writes = video_region_writes = video_identical_frames = 0;
        video_region_pixels = video_region_sum_us = video_region_max_us = 0;
        free(video_dma);
        video_dma = NULL;
        return ESP_OK;
    }
    const unsigned image_width=image->header.w, image_height=image->header.h;
    if ((image_width&1) || (image_height&1) || image_width>WIDTH || image_height>HEIGHT ||
        image->header.stride!=image_width*2)
        return ESP_ERR_NOT_SUPPORTED;
    if (!hud && previous && image_width == WIDTH && image_height == HEIGHT &&
        previous->header.w == WIDTH && previous->header.h == HEIGHT &&
        previous->header.stride == WIDTH * 2 && send_changed_region(image, previous)) return ESP_OK;
    ++video_full_writes;
    const unsigned width = WIDTH, height = HEIGHT;
    if (!video_dma) video_dma=heap_caps_malloc(WIDTH*LINES*2,MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA);
    const unsigned rows=video_dma?LINES:LINES/2;
    unsigned left=((WIDTH-width)/2)&~1, top=((HEIGHT-height)/2)&~1;
    uint8_t *sending=(uint8_t *)draw_buffer;
    uint8_t *preparing=video_dma?video_dma:sending+WIDTH*rows*2;
    unsigned count=height<rows?height:rows;
    prepare_video_rows(sending, image, 0, count, hud);
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel,left,top,left+width,top+count,sending));
    for (unsigned y=count;y<height;y+=rows) {
        count=height-y<rows?height-y:rows;
        prepare_video_rows(preparing, image, y, count, hud);
        panel_wait();
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel,left,top+y,left+width,top+y+count,preparing));
        uint8_t *finished=sending; sending=preparing; preparing=finished;
    }
    panel_wait();
    return ESP_OK;
}

// --- boot / shutdown animation ---------------------------------------------

// The animation reuses the video page's panel path: same letterbox maths, same
// draw buffer, no HUD and no region comparison (there is nothing on screen to
// compare against).
static esp_err_t anim_blit(const lv_image_dsc_t *image)
{
    return present_video(image, NULL, NULL);
}

static void anim_refresh(bool pause)
{
    lv_display_t *display = lv_display_get_default();
    lv_timer_t *timer = display ? lv_display_get_refr_timer(display) : NULL;
    if (!timer) return;
    if (pause) lv_timer_pause(timer);
    else lv_timer_resume(timer);
}

static uint32_t ticks(void) { return esp_timer_get_time() / 1000; }
static void suppress_video_refresh(lv_event_t *event)
{
    if (media_ui_video_running())
        lv_timer_pause(lv_display_get_refr_timer(lv_event_get_target(event)));
}

static void round_area(lv_event_t *event)
{
    lv_area_t *area = lv_event_get_param(event);
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

static void read_touch(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (screen_off) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    // USB diagnostic gestures exercise the same LVGL input path as real touch.
    if(diagnostic_touch) {
        int elapsed=(esp_timer_get_time()-diagnostic_touch_start)/1000;
        // Double tap: 90 ms down, 110 ms up, 90 ms down. The gap has to stay
        // under the 420 ms window the photo viewer uses to pair two taps, while
        // a 60 ms press was short enough to fall between two input reads once
        // the picture has to be redrawn in between.
        if (diagnostic_double) {
            bool down = elapsed < 90 || (elapsed >= 230 && elapsed < 320);
            data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->point.x = diagnostic_x;
            data->point.y = diagnostic_y;
            atomic_store(&last_activity_us, esp_timer_get_time());
            if (elapsed >= 380) { diagnostic_touch = 0; diagnostic_double = false; }
            return;
        }
        int position=elapsed>300?300:elapsed;
        const int hold=diagnostic_long?850:340;
        data->state=elapsed<hold?LV_INDEV_STATE_PRESSED:LV_INDEV_STATE_RELEASED;
        data->point.x=240; data->point.y=240;
        if(diagnostic_touch=='L') data->point.x=390-position;
        if(diagnostic_touch=='R') data->point.x=90+position;
        if(diagnostic_touch=='X') { data->point.x=66; data->point.y=42; }
        if(diagnostic_touch=='S') { data->point.x=345; data->point.y=355; }
        if(diagnostic_touch=='V') { data->point.x=140+position*174/300; data->point.y=437; }
        if(diagnostic_touch=='Q') { data->point.x=225; data->point.y=36; }
        if(diagnostic_touch=='W') { data->point.x=140+position*174/300; data->point.y=237; }
        if(diagnostic_touch=='&') { data->point.x=437; data->point.y=272-position*114/300; }
        if(diagnostic_touch=='(') { data->point.x=437; data->point.y=272-position*57/300; }
        if(diagnostic_touch==')') { data->point.x=437; data->point.y=272-position*28/300; }
        if(diagnostic_touch=='P') { data->point.x=240; data->point.y=375; }
        if(diagnostic_touch=='M') { data->point.x=422; data->point.y=36; }
        if(diagnostic_touch=='N') { data->point.x=120; data->point.y=141; }
        if(diagnostic_touch=='Z') { data->point.x=145+position*3/5; data->point.y=404; }
        if(diagnostic_touch=='D') { data->point.x=240; data->point.y=441; }
        if(diagnostic_touch=='E') { data->point.x=409; data->point.y=36; }
        if(diagnostic_touch=='I') { data->point.x=318; data->point.y=36; }
        if(diagnostic_touch=='Y') data->point.y=105+position*4/5;
        if(diagnostic_touch=='[') { data->point.x=340; data->point.y=310; }
        if(diagnostic_touch==']') { data->point.x=340; data->point.y=387; }
        if(diagnostic_touch=='}') { data->point.x=340; data->point.y=205; }  // idle shutdown at list bottom
        if(diagnostic_touch=='{') { data->point.x=135+position*175/300; data->point.y=302; }
        if(diagnostic_touch=='y') { data->point.x=131; data->point.y=135; }
        if(diagnostic_touch=='z') { data->point.x=349; data->point.y=135; }
        if(diagnostic_touch=='r') { data->point.x=43; data->point.y=240-position*40/300; }
        // 0.9.5 layout probes: nine-cell pill in the player header, first grid
        // tile, grid back button, settings city tile and the picker close button.
        if(diagnostic_touch=='i') { data->point.x=240; data->point.y=33; }
        if(diagnostic_touch=='e') { data->point.x=240; data->point.y=240; }
        if(diagnostic_touch=='f') { data->point.x=98; data->point.y=128; }
        if(diagnostic_touch=='a') { data->point.x=36; data->point.y=32; }
        if(diagnostic_touch=='n') { data->point.x=350; data->point.y=426; }
        if(diagnostic_touch=='l') { data->point.x=235; data->point.y=134; }
        if(diagnostic_touch=='d') { data->point.x=390; data->point.y=78; }
        if(diagnostic_touch=='!') { data->point.x=398; data->point.y=407; }  // weather refresh
        if(diagnostic_touch=='>') data->point.y=450-position;  // settings: scroll down
        if(diagnostic_touch=='<') { data->point.x=16; data->point.y=39; }  // back: extended hit area
        if(diagnostic_touch=='=') { data->point.x=398; data->point.y=39; }  // reader: font size
        if(diagnostic_touch==':') { data->point.x=240; data->point.y=438; }  // home: weather strip
        if(diagnostic_touch==';') { data->point.x=131; data->point.y=252; }  // home music card
        if(diagnostic_touch==',') { data->point.x=349; data->point.y=146; }  // home video card
        if(diagnostic_touch=='C') { data->point.x=130; data->point.y=355; }  // night mode at list bottom
        if(diagnostic_touch=='^') { data->point.x=127; data->point.y=260; }  // tools: reader card
        if(diagnostic_touch=='/') { data->point.x=353; data->point.y=260; }  // tools: 2048 card
        if(diagnostic_touch=='@') { data->point.x=131; data->point.y=358; }  // home: tools card
        if(diagnostic_touch=='J') { data->point.x=353; data->point.y=386; }  // tools page 1: pet card
        if(diagnostic_touch=='4') { data->point.x=66;  data->point.y=442; }  // pet: feed
        if(diagnostic_touch=='5') { data->point.x=182; data->point.y=442; }  // pet: pat
        if(diagnostic_touch=='6') { data->point.x=298; data->point.y=442; }  // pet: play
        if(diagnostic_touch=='7') { data->point.x=414; data->point.y=442; }  // pet: sleep
        if(diagnostic_touch=='*') { data->point.x=240; data->point.y=208; }  // music: stage tap
        if(diagnostic_touch=='$') { data->point.x=129; data->point.y=380; }  // tools page 1: files
        if(diagnostic_touch=='%') { data->point.x=127; data->point.y=134; }  // tools page 2: recorder
        if(diagnostic_touch=='9') { data->point.x=421; data->point.y=36; }   // tools: next page
        if(diagnostic_touch=='0') { data->point.x=375; data->point.y=36; }   // tools: previous page
        if(diagnostic_touch=='_') { data->point.x=245; data->point.y=297; }  // recorder: start/stop
        if(diagnostic_touch=='\'') { data->point.x=100; data->point.y=177; }  // reader: second book
        if(diagnostic_touch=='`') { data->point.x=diagnostic_x; data->point.y=diagnostic_y; }
        if (data->state == LV_INDEV_STATE_PRESSED) {
            static char reported;
            if (reported != diagnostic_touch) {
                reported = diagnostic_touch;
                ESP_LOGI(TAG, "diag touch %c at x=%d y=%d", diagnostic_touch, (int)data->point.x,
                         (int)data->point.y);
            }
            atomic_store(&last_activity_us, esp_timer_get_time());
        }
        // Keep the synthetic release visible long enough for the input read to
        // sample it; a video frame can occupy the main loop for over 40 ms.
        if(elapsed>=hold+360) diagnostic_touch=0;
        return;
    }
    esp_lcd_touch_point_data_t point;
    uint8_t points = 0;
    esp_err_t err = esp_lcd_touch_read_data(touch);
    if (err == ESP_OK) err = esp_lcd_touch_get_data(touch, &point, &points, 1);
    bool down = err == ESP_OK && points > 0;
    if (down) atomic_store(&last_activity_us, esp_timer_get_time());
    static bool was_down;
    if (touch_wait_release) {
        if (err == ESP_OK && !down) touch_wait_release = false;
        was_down = false;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (down && !was_down) ESP_LOGI(TAG, "touch down x=%u y=%u", point.x, point.y);
    was_down = down;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (down) { data->point.x = point.x; data->point.y = point.y; }
}

static void sample_screen_key(void *arg)
{
    static bool previous, stable;
    static unsigned samples, released;
    static int64_t pressed_at;
    static bool long_fired, ready;
    bool pressed = gpio_get_level(SCREEN_KEY) == 0;
    static int boot_level = -1, power_level = -1;
    int boot = gpio_get_level(GPIO_NUM_0), power = gpio_get_level(GPIO_NUM_16);
    if (pressed || boot != boot_level || power != power_level)
        atomic_store(&last_activity_us, esp_timer_get_time());
    boot_level = boot;
    power_level = power;
    // This key also wakes the board from deep sleep. Wait until it has been
    // released for a few samples before honouring it, otherwise holding the
    // button through a wake-up would power the device straight back off.
    if (pressed) released = 0;
    else if (released < 5 && ++released >= 5) ready = true;
    if (pressed != previous) {
        previous = pressed;
        samples = 0;
    }
    if (pressed != stable && ++samples >= 3) {
        stable = pressed;
        if (stable) {
            pressed_at = esp_timer_get_time();
            long_fired = false;
        } else if (ready && !long_fired && esp_timer_get_time() - pressed_at <= 800000) {
            // A tap toggles the screen. A long hold is a shutdown request, so the
            // tap only counts if it was released well before that.
            atomic_fetch_add(&screen_key_presses, 1);
        }
    }
    if (stable && ready && !long_fired && esp_timer_get_time() - pressed_at >= 2000000) {
        long_fired = true;
        atomic_store(&shutdown_request, true);
    }
}

static void init_screen_key(void)
{
    gpio_config_t config = {
        .pin_bit_mask = 1ULL << SCREEN_KEY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_ERROR_CHECK(gpio_input_enable(GPIO_NUM_0));
    ESP_ERROR_CHECK(gpio_input_enable(GPIO_NUM_16));
    esp_timer_handle_t timer;
    const esp_timer_create_args_t timer_config = {.callback = sample_screen_key, .name = "screen_key"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_config, &timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer, 10000));
}

static void toggle_screen(lv_display_t *display)
{
    if (!screen_off) {
        // Nothing is playing, so keep the panel alive at the lowest brightness
        // and draw just the clock. A video writes straight to the panel and
        // would tear through the overlay, hence the guard.
        bool aod = !media_ui_playback_active();
        if (aod) clock_aod_show();
        else if (esp_lcd_panel_disp_on_off(panel, false) != ESP_OK) return;
        screen_aod = aod;
        screen_off = true;
        screen_off_at = esp_timer_get_time();
        diagnostic_touch = 0;
        request_benchmark = request_tone = false;
        if (touch_input) {
            lv_indev_enable(touch_input, false);
            lv_indev_reset(touch_input, NULL);
        }
        bool keep_music = media_ui_screen_off();
        // The assistant may still own the radio, so stop it before the weather
        // page tears Wi-Fi down.
        assistant_ui_stop();
        tools_ui_suspend();
        files_ui_close();
        recorder_ui_close();
        toy_ui_close();
            ui_transition_cancel_panel_fade();
        ESP_LOGI(TAG, "SCREEN off keep_music=%d", keep_music);
        return;
    }

    // Send the current UI before turning the panel back on.
    screen_off = false;
    bool was_aod = screen_aod;
    if (was_aod) {
        clock_aod_hide();
        screen_aod = false;
    }
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(display);
    if (!was_aod && esp_lcd_panel_disp_on_off(panel, true) != ESP_OK) {
        screen_off = true;
        return;
    }
    if (touch_input) {
        touch_wait_release = true;
        lv_indev_enable(touch_input, true);
    }
    ESP_LOGI(TAG, "SCREEN on");
}

// Something is playing on purpose: the panel must stay lit and the idle timers
// must not advance. A clip, a track and an active recording all count.
static bool ui_media_session(void)
{
    return media_ui_video_session() || media_ui_playback_active() ||
           media_ui_music_session() || recorder_ui_busy();
}

// The user is still working inside a full-screen page. Such a page may well dim
// on schedule, but the device must never power itself off from under someone who
// is reading, playing a game or talking to the assistant. Keeping the list in one
// place is the point: it used to be copied into both poll functions, so every new
// page silently missed one of them.
static bool ui_foreground_busy(void)
{
    // The transfer page is the phone driving the device: the panel is untouched
    // for minutes at a time, so neither timer may act on it.
    return usb_storage_mode_active() || media_ui_thumbnail_busy() || ui_media_session() || assistant_ui_active() || reader_ui_active() ||
           game_ui_active() || transfer_ui_active();
}

// Reads the touch controller even while the panel is dark, so a tap can wake it.
static bool screen_touched(void)
{
    if (!touch) return false;
    esp_lcd_touch_point_data_t point;
    uint8_t points = 0;
    if (esp_lcd_touch_read_data(touch) != ESP_OK) return false;
    return esp_lcd_touch_get_data(touch, &point, &points, 1) == ESP_OK && points > 0;
}

// The CJK subsets only carry the glyphs the UI needs, so a dash, a curly
// quote or an ellipsis coming from the assistant or an ID3 tag used to land on
// the placeholder box. Each subset now chains to a symbol companion; this
// reports whether the chain really resolves them, so a font regeneration that
// drops a range is caught at boot instead of on screen.
static void log_font_symbol_coverage(void)
{
    static const uint32_t probes[] = {0x2014, 0x2018, 0x201c, 0x2026, 0x2022, 0x2192, 0x2713, 0x2605, 0x2103};
    static const char *names[] = {"dash", "quote", "dquote", "ellipsis", "bullet", "arrow", "check", "star", "celsius"};
    const int total = (int)(sizeof(probes) / sizeof(probes[0]));
    int resolved = 0;
    for (int i = 0; i < total; ++i) {
        lv_font_glyph_dsc_t dsc;
        if (lv_font_get_glyph_dsc(&ui_font_chat, &dsc, probes[i], 0) && !dsc.is_placeholder && dsc.box_w) {
            ++resolved;
        } else {
            ESP_LOGW(TAG, "chat font missing %s U+%04X", names[i], (unsigned)probes[i]);
        }
    }
    ESP_LOGI(TAG, "chat font symbols %d/%d resolved", resolved, total);
}

static void poll_auto_screen_off(lv_display_t *display)
{
    int minutes = media_settings_screen_minutes();
    if (!minutes || screen_off) return;
    // Watching a clip or a slideshow is not idling. The whole video player
    // session counts, not just the frames being decoded, so a pause, a seek or
    // a clip change cannot let the timer slip through.
    // The assistant is excluded too: dimming here would call assistant_ui_stop()
    // and cut a conversation in half.
    if (usb_storage_mode_active() || ui_media_session() || media_ui_thumbnail_busy() || assistant_ui_active()) return;
    // A reading or gaming page is deliberately *not* excluded: the screen should
    // still dim to save power, and a tap brings it straight back. The idle
    // shutdown is the one that must not fire there (see ui_foreground_busy()).
    if (esp_timer_get_time() - atomic_load(&last_activity_us) < (int64_t)minutes * 60000000) return;
    ESP_LOGI(TAG, "Auto screen off after %d min", minutes);
    toggle_screen(display);
}

// The PCF85063 keeps counting through a full power loss, so after any network
// sync the system clock is pushed back into it and the next cold boot starts
// accurate. The offset matches the rest of the firmware, which reports UTC+8.
static void poll_rtc_writeback(bool force)
{
    static int64_t next;
    int64_t now = esp_timer_get_time();
    if (!force && now < next) return;
    next = now + 60000000;
    time_t system = time(NULL);
    if (system < 1735689600) return;
    struct tm parts;
    time_t local = system + 8 * 3600;
    gmtime_r(&local, &parts);
    board_time_t rtc;
    if (!force && board_status_rtc_get(&rtc) && rtc.year == parts.tm_year + 1900 &&
        rtc.month == parts.tm_mon + 1 && rtc.day == parts.tm_mday &&
        rtc.hour == parts.tm_hour && rtc.minute == parts.tm_min)
        return;
    const board_time_t value = {
        .year = parts.tm_year + 1900,
        .month = parts.tm_mon + 1,
        .day = parts.tm_mday,
        .hour = parts.tm_hour,
        .minute = parts.tm_min,
        .second = parts.tm_sec,
        .weekday = parts.tm_wday,
    };
    if (board_status_rtc_set(&value))
        ESP_LOGI(TAG, "RTC updated to %04d-%02d-%02d %02d:%02d:%02d", value.year, value.month,
                 value.day, value.hour, value.minute, value.second);
}

// The splash path is stored as text, so a file the user later moves into a
// subfolder leaves it dangling. Ask the index for the same name and repoint the
// setting, otherwise the animation is skipped without a word.
static const char *anim_resolve(const char *stored, bool shutdown_mode)
{
    enum { KEEP = 512 };
    static char boot_path[KEEP], shut_path[KEEP];
    const char *found = media_ui_relocate_path(stored);
    if (!found || !found[0]) return "";
    if (stored && strcmp(found, stored)) {
        char *keep = shutdown_mode ? shut_path : boot_path;
        snprintf(keep, KEEP, "%s", found);
        if (shutdown_mode) media_settings_set_shutdown_anim(keep);
        else media_settings_set_boot_anim(keep);
        ESP_LOGW(TAG, "animation repointed to %s", keep);
        return keep;
    }
    return found;
}

// Shared shutdown path: idle timeout and the low battery guard both end here.
// Returns false when the assistant is still winding down, so the caller can try
// again on the next poll instead of losing the request.
static bool power_off(lv_display_t *display, const char *reason)
{
    // The closing animation is the last thing the panel shows, so it runs before
    // the panel is blanked. Audio is stopped first so nothing plays behind it,
    // and a screen that was asleep is woken just for the clip.
    const char *closing = anim_resolve(media_settings_shutdown_anim_play(), true);
    if (closing[0]) {
        media_ui_close();
        if (screen_off) toggle_screen(display);
        boot_anim_play(closing, BOOT_ANIM_CLIP_LIMIT_MS);
        present_video(NULL, NULL, NULL);
        // Blank the panel straight away instead of going through toggle_screen(),
        // which would paint the clock overlay (AOD) over the closing frame. The
        // panel is powered down a moment later anyway.
        if (!screen_off && esp_lcd_panel_disp_on_off(panel, false) == ESP_OK) screen_off = true;
    }
    if (!screen_off) toggle_screen(display);
    media_ui_close();
    assistant_ui_stop();
    tools_ui_suspend();
    files_ui_close();
    recorder_ui_close();
    reader_ui_close();
    game_ui_close();
    toy_ui_close();
    if (assistant_ui_active() || recorder_ui_busy()) return false;
    ESP_LOGI(TAG, "%s: powering off", reason);
    if (!board_status_power_off()) ESP_LOGW(TAG, "PMU shutdown unavailable");
    vTaskDelay(pdMS_TO_TICKS(350));
    // USB power can keep the board alive after the PMU command.
    ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(SCREEN_KEY, 0));
    esp_deep_sleep_start();
    return true;
}

static void poll_idle_shutdown(lv_display_t *display)
{
    static int64_t retry_at;
    int64_t now = esp_timer_get_time();
    int minutes = media_settings_idle_minutes();
    if (!minutes || now - atomic_load(&last_activity_us) < (int64_t)minutes * 60000000) {
        retry_at = 0;   // a fresh interaction re-arms the attempt
        return;
    }
    // A video session is activity, not idle time - including pause, seeking
    // and the gap between clips. The main loop refreshes last_activity_us while
    // the player is open, so leaving a long film starts a fresh idle period.
    // Music counts too: a track is long, the timer is short, and powering off
    // mid-song is what the user noticed. The page stays open with the panel
    // dark, which is why this check cannot rely on the overlay being awake.
    if (ui_foreground_busy()) return;
    // power_off() repaints the panel and plays the closing animation before it
    // can report failure, so retrying it on every 5 ms pass turned a stuck page
    // into a screen that flashed roughly every ten seconds.
    if (retry_at && now < retry_at) return;
    if (!power_off(display, "Idle timeout")) retry_at = now + 15000000;
}

// Sleep timer: the settings tile only stores a duration, the countdown itself
// restarts from the moment the value was last touched. Playback does not keep it
// alive - falling asleep to music is exactly the use case.
static void poll_sleep_timer(lv_display_t *display)
{
    static unsigned seen_generation;
    static int64_t armed_at;

    unsigned generation = media_settings_sleep_generation();
    int minutes = media_settings_sleep_minutes();
    if (generation != seen_generation) {
        seen_generation = generation;
        armed_at = esp_timer_get_time();
        if (minutes) ESP_LOGI(TAG, "sleep timer armed for %d min", minutes);
        return;
    }
    if (!minutes) return;
    if (esp_timer_get_time() - armed_at < (int64_t)minutes * 60000000) return;

    media_settings_clear_sleep();
    power_off(display, "Sleep timer");
}

// Crossing the 22:00 / 07:00 boundary has to change the panel level right away,
// otherwise the cap would only take effect the next time something set it.
static bool night_hours(void);

static void poll_night_mode(void)
{
    static int last_state = -1;
    int state = night_hours();
    if (state == last_state) return;
    last_state = state;
    if (screen_off) return;
    if (display_brightness_set(media_settings_brightness()) == ESP_OK)
        ESP_LOGI(TAG, "night mode %s, brightness %d%%", state ? "on" : "off",
                 media_settings_brightness());
}

// Plugging a charger in pops the ring for a few seconds. It stays out of the way
// of playback and voice, and a boot that already runs on USB power does not
// trigger it - only an actual insertion does.
static void poll_charger(void)
{
    static int64_t next_check;
    static bool last_usb, primed;
    int64_t now = esp_timer_get_time();

    if (charge_ui_active()) {
        if (screen_off) charge_ui_hide();
        else charge_ui_poll();
    }
    if (now < next_check) return;
    next_check = now + 1500000;

    board_status_t status = board_status_read();
    bool usb = status.usb_power;
    if (!primed) {
        primed = true;
        last_usb = usb;
        return;
    }
    if (usb && !last_usb && !screen_off && !media_ui_playback_active() && !assistant_ui_active())
        charge_ui_show();
    else if (!usb && last_usb)
        charge_ui_hide();
    last_usb = usb;
}

// A lithium pack must not be run flat, so three consecutive low readings while
// on battery power trigger a clean shutdown. On USB the guard stays idle, which
// is also what happens when the pack is missing entirely.
static void poll_battery_guard(lv_display_t *display)
{
    static int64_t next_check;
    static unsigned strikes;
    int64_t now = esp_timer_get_time();
    if (now < next_check) return;
    next_check = now + 30000000;

    board_status_t status = board_status_read();
    bool low = status.battery_present && !status.usb_power && status.percent >= 0 &&
               status.percent <= 4 && (status.millivolt == 0 || status.millivolt < 3500);
    if (!low) {
        strikes = 0;
        return;
    }
    if (++strikes < 3) {
        ESP_LOGW(TAG, "battery low: %d%% %dmV (strike %u)", status.percent, status.millivolt,
                 strikes);
        return;
    }
    strikes = 0;
    power_off(display, "Battery critical");
}

static void test_tone(void)
{
    if (!speaker) { home_ui_show_status("扬声器不可用"); return; }
    // Match the vendor standalone playback example's 16 kHz stereo I2S timing.
    esp_codec_dev_sample_info_t info = {.sample_rate = 16000, .channel = 2, .bits_per_sample = 16};
    int result = esp_codec_dev_open(speaker, &info);
    if (result == ESP_CODEC_DEV_OK) {
        result = esp_codec_dev_set_out_vol(speaker, 75);
        result |= esp_codec_dev_set_out_mute(speaker, false);
        int16_t samples[640];
        for (unsigned n = 0; n < 50 && result == ESP_CODEC_DEV_OK && !atomic_load(&screen_key_presses); ++n) {
            for (unsigned i = 0; i < 320; ++i) {
                unsigned p = n * 320 + i;
                float envelope = fminf(1.0f, fminf(p / 320.0f, (16000 - p) / 320.0f));
                int16_t value = (int16_t)(8000 * envelope * sinf(2 * 3.14159265f * 660 * p / 16000));
                samples[i * 2] = samples[i * 2 + 1] = value;
            }
            result = esp_codec_dev_write(speaker, samples, sizeof(samples));
        }
        esp_codec_dev_close(speaker);
    }
    ESP_LOGI(TAG, "tone result=%d; audible result requires listening", result);
    home_ui_show_status(result == ESP_CODEC_DEV_OK ? "声音测试：已完成" : "声音测试：失败");
}

static void display_benchmark(lv_display_t *display)
{
    // Precompute three phases: measure presentation/copy/DMA, excluding rendering.
    // Real video must additionally pass read + decode + audio synchronization tests.
    uint16_t *frames = heap_caps_malloc(3 * WIDTH * HEIGHT * 2, MALLOC_CAP_SPIRAM);
    if (!frames) { home_ui_show_status("图像内存不足"); return; }
    uint16_t *second_dma = heap_caps_malloc(WIDTH * LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!second_dma) { free(frames); home_ui_show_status("显示内存不足"); return; }
    home_ui_show_status("正在测试屏幕，请稍候…");
    lv_refr_now(display);
    for (unsigned phase = 0; phase < 3; ++phase) {
        for (unsigned y = 0; y < HEIGHT; ++y) {
            for (unsigned x = 0; x < WIDTH; ++x) {
                uint16_t color = (((x + phase * 8 + y / 4) / 24) & 1) ? 0xffff : 0x001f;
                frames[phase * WIDTH * HEIGHT + y * WIDTH + x] = (color >> 8) | (color << 8);
            }
        }
    }
    int64_t start = esp_timer_get_time(), tx_total = 0, tx_max = 0;
    unsigned missed = 0;
    for (unsigned n = 0; n < TEST_FRAMES; ++n) {
        if (atomic_load(&screen_key_presses)) {
            free(frames);
            free(second_dma);
            home_ui_show_status(NULL);
            return;
        }
        int64_t due = start + (int64_t)n * 1000000 / 24;
        int64_t remaining = due - esp_timer_get_time();
        if (remaining > 1000) vTaskDelay(pdMS_TO_TICKS(remaining / 1000));
        const uint16_t *frame = frames + (n % 3) * WIDTH * HEIGHT;
        int64_t tx_start = esp_timer_get_time();
        uint16_t *sending = draw_buffer, *preparing = second_dma;
        memcpy(sending, frame, WIDTH * LINES * 2);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, 0, WIDTH, LINES, sending));
        for (unsigned y = LINES; y < HEIGHT; y += LINES) {
            // Copy the next stripe while DMA owns the previous stripe's buffer.
            memcpy(preparing, frame + y * WIDTH, WIDTH * LINES * 2);
            panel_wait();
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y, WIDTH, y + LINES, preparing));
            uint16_t *finished = sending;
            sending = preparing;
            preparing = finished;
        }
        panel_wait();
        int64_t duration = esp_timer_get_time() - tx_start;
        tx_total += duration;
        if (duration > tx_max) tx_max = duration;
        if (esp_timer_get_time() > due + 1000000 / 24) missed++;
        if (duration >= 1000000 / 24) vTaskDelay(1);
    }
    int64_t remaining = start + (int64_t)TEST_FRAMES * 1000000 / 24 - esp_timer_get_time();
    if (remaining > 1000) vTaskDelay(pdMS_TO_TICKS(remaining / 1000));
    float fps = TEST_FRAMES * 1000000.0f / (esp_timer_get_time() - start);
    float mean_ms = tx_total / (1000.0f * TEST_FRAMES), max_ms = tx_max / 1000.0f;
    free(frames);
    free(second_dma);
    ESP_LOGI(TAG, "DISPLAY_ONLY frames=%u fps=%.3f mean_tx_ms=%.3f max_tx_ms=%.3f missed=%u TE=unconnected; not video decode or tearing validation",
             TEST_FRAMES, fps, mean_ms, max_ms, missed);
    char status[96];
    snprintf(status, sizeof(status), "屏幕 %.2f 帧/秒｜超时 %u｜%.1f 毫秒", fps, missed, mean_ms);
    home_ui_show_status(status);
    lv_obj_invalidate(lv_screen_active());
}

static esp_codec_dev_handle_t microphone;

static void home_action(int action)
{
    touch_count++;
    ESP_LOGI(TAG, "touch action=%d count=%u", (int)action, touch_count);
    if (action == 1) request_benchmark = true;
    else if (action == 2) request_tone = true;
    else if (action == TOOL_WEATHER || action == TOOL_METER) tools_ui_open(action);
    else if (action == 9) reader_ui_open();
    else if (action == 10) game_ui_open();
    else if (action == 11) files_ui_open(0, "/sdcard");
    else if (action == 12) recorder_ui_open(microphone);
    else if (action == 14) toy_ui_open_particles();
    else if (action == 15) toy_ui_open_scratch();
    else if (action == 16) battery_ui_open();
    else if (action == 17) transfer_ui_open();
}

static void send_snapshot(void)
{
    lv_draw_buf_t *snapshot = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    if (!snapshot) { ESP_LOGE(TAG, "snapshot allocation failed"); return; }
    char header[96];
    int length = snprintf(header, sizeof(header), "\nSNAPSHOT_BEGIN %u %u %u %u\n",
        snapshot->header.w, snapshot->header.h, snapshot->header.stride, (unsigned)snapshot->data_size);
    usb_serial_jtag_write_bytes(header, length, pdMS_TO_TICKS(1000));
    size_t offset = 0;
    while (offset < snapshot->data_size) {
        size_t chunk = snapshot->data_size - offset;
        if (chunk > 1024) chunk = 1024;
        int written = usb_serial_jtag_write_bytes(snapshot->data + offset, chunk, pdMS_TO_TICKS(2000));
        if (written <= 0) break;
        offset += written;
    }
    usb_serial_jtag_write_bytes("\nSNAPSHOT_END\n", 14, pdMS_TO_TICKS(1000));
    lv_draw_buf_destroy(snapshot);
}

// A full 480x480 RGB565 picture is 460800 bytes. On the vendor default of 40 MHz
// quad SPI the transfer alone needs ~23 ms while the panel scans a frame in
// roughly 16.6 ms, so every full-screen write straddles a scan boundary and the
// seam is visible. 80 MHz is the only useful step: the SPI clock is derived from
// an 80 MHz source, so 60 MHz silently rounds back down to 40 MHz. At 80 MHz the
// transfer drops to ~11.5 ms and the write finishes in about 18 ms including the
// PSRAM copy, against 27 ms before. DMA straight from PSRAM is not an option at
// this clock - the bus starves ("DMA TX underflow") - so frames stay striped
// through two internal buffers. Drop back to 40 MHz if the panel ever shows
// artefacts.
enum { LCD_PCLK_HZ = 80 * 1000 * 1000 };

// Same bring-up sequence the vendor BSP uses, kept here so the bus clock can be
// chosen by this project instead of by a fixed macro in a managed component.
static const co5300_lcd_init_cmd_t panel_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 600}, // Sleep out
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0}, // TE on: harmless without the TE pin
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xDF}, 4, 0},
    {0x36, (uint8_t[]){0xA0}, 1, 0},
    {0x29, (uint8_t[]){0x00}, 0, 600},
};

static esp_err_t display_init(esp_lcd_panel_io_handle_t *ret_io)
{
    const spi_bus_config_t buscfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BSP_LCD_PCLK, BSP_LCD_DATA0, BSP_LCD_DATA1, BSP_LCD_DATA2, BSP_LCD_DATA3,
        WIDTH * LINES * 2);
    esp_err_t err = spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;
    esp_lcd_panel_io_spi_config_t io_config = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_config.pclk_hz = LCD_PCLK_HZ;
    io_config.trans_queue_depth = 3;
    // Direct DMA out of PSRAM is not an option here: the panel bus starves below
    // 30 MB/s, so decoded frames are still copied into internal stripe buffers.
    co5300_vendor_config_t vendor_config = {
        .init_cmds = panel_init_cmds,
        .init_cmds_size = sizeof(panel_init_cmds) / sizeof(panel_init_cmds[0]),
        .flags = {.use_qspi_interface = 1},
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, ret_io);
    if (err != ESP_OK) return err;
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_config,
    };
    err = esp_lcd_new_panel_co5300(*ret_io, &panel_config, &panel);
    if (err != ESP_OK) return err;
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    return esp_lcd_panel_disp_on_off(panel, true);
}

// Night mode caps brightness while the room is dark. The RTC is only sampled
// once a minute because a read costs an I2C transaction and the boundary is a
// whole hour anyway.
#define NIGHT_BRIGHTNESS_CAP 30
static bool night_hours(void)
{
    static int hour = -1;
    static int64_t sampled_at;
    int64_t now = esp_timer_get_time();

    if (!media_settings_night_mode()) return false;
    if (hour < 0 || now - sampled_at > 60000000) {
        board_time_t clock;
        if (board_status_rtc_get(&clock)) {
            hour = clock.hour;
        } else {
            time_t epoch = time(NULL);
            struct tm parts;
            localtime_r(&epoch, &parts);
            hour = parts.tm_year + 1900 >= 2024 ? parts.tm_hour : -1;
        }
        sampled_at = now;
    }
    return hour >= 22 || (hour >= 0 && hour < 7);
}

esp_err_t display_brightness_set(int percent)
{
    if (!panel_io) return ESP_ERR_INVALID_STATE;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    // Night mode caps the panel after dark. Everything funnels through here
    // (sliders, video overlay, clock face), so one clamp covers every caller.
    // The requested value is still reported back, otherwise dragging the slider
    // at night would overwrite the daytime preference with the capped one.
    int applied = percent;
    if (applied > NIGHT_BRIGHTNESS_CAP && night_hours()) applied = NIGHT_BRIGHTNESS_CAP;
    panel_brightness = percent;
    // CO5300 write-display-brightness: 32-bit command word, one byte of level.
    uint32_t command = (uint32_t)((0x02u << 24) | (0x51u << 8));
    uint8_t level = (uint8_t)(applied * 255 / 100);
    return esp_lcd_panel_io_tx_param(panel_io, command, &level, 1);
}

int display_brightness_get(void)
{
    return panel_brightness;
}

static bool sd_card_uses_spi;

static esp_err_t mount_media_card(void)
{
    // DAT3 is also the SPI chip-select on this board. Keep it high for native SD.
    const gpio_num_t chip_select = GPIO_NUM_41;
    gpio_set_level(chip_select, 1);
    gpio_set_direction(chip_select, GPIO_MODE_OUTPUT);
    vTaskDelay(pdMS_TO_TICKS(100));
    // Private game files and the asset worker may hold several descriptors.
    // Match the BSP's one-bit bus, with a larger bounded file table.
    const sdmmc_host_t native_host=SDMMC_HOST_DEFAULT();
    const sdmmc_slot_config_t native_slot={.clk=BSP_SD_CLK,.cmd=BSP_SD_CMD,.d0=BSP_SD_D0,
        .d1=GPIO_NUM_NC,.d2=GPIO_NUM_NC,.d3=GPIO_NUM_NC,.d4=GPIO_NUM_NC,
        .d5=GPIO_NUM_NC,.d6=GPIO_NUM_NC,.d7=GPIO_NUM_NC,
        .cd=SDMMC_SLOT_NO_CD,.wp=SDMMC_SLOT_NO_WP,.width=1};
    const esp_vfs_fat_sdmmc_mount_config_t native_mount={.format_if_mount_failed=false,
        .max_files=12,.allocation_unit_size=16*1024};
    esp_err_t result = esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT,&native_host,&native_slot,&native_mount,&bsp_sdcard);
    if (result == ESP_OK) { sd_card_uses_spi = false; return result; }

    ESP_LOGW(TAG, "SDMMC mount %s; retrying in SPI mode", esp_err_to_name(result));
    const spi_bus_config_t bus = {
        .mosi_io_num = BSP_SD_CMD, .miso_io_num = BSP_SD_D0, .sclk_io_num = BSP_SD_CLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 16 * 1024,
    };
    result = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
    if (result != ESP_OK) return result;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = 20000;
    sdspi_device_config_t card = SDSPI_DEVICE_CONFIG_DEFAULT();
    card.host_id = SPI3_HOST;
    card.gpio_cs = chip_select;
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false, .max_files = 12,
    };
    result = esp_vfs_fat_sdspi_mount(BSP_SD_MOUNT_POINT, &host, &card, &config, &bsp_sdcard);
    if (result != ESP_OK) spi_bus_free(SPI3_HOST);
    else { sd_card_uses_spi = true; ESP_LOGI(TAG, "SD card mounted using SPI"); }
    return result;
}


// The ES8311's DAC feeds a fixed-gain class-D amplifier, so the top of the
// default curve (100 % = 0 dB) let an ordinary MP3 - mastered close to full
// scale - drive that amp into its rails. The result was the buzz that only
// appeared once the volume was turned up. Only the top of the curve is pulled
// down: 70 % still maps to the same -15 dB as before, and 100 % now leaves
// 6 dB of headroom instead of 0, which is what the amplifier needs.
static void apply_speaker_volume_curve(esp_codec_dev_handle_t dev)
{
    static esp_codec_dev_vol_map_t map[3] = {
        {.vol = 0,   .db_value = -50.0f},
        {.vol = 70,  .db_value = -15.0f},
        {.vol = 100, .db_value = -6.0f},
    };
    esp_codec_dev_vol_curve_t curve = {.vol_map = map, .count = 3};
    esp_err_t result = esp_codec_dev_set_vol_curve(dev, &curve);
    if (result == ESP_CODEC_DEV_OK) esp_codec_dev_set_out_vol(dev, media_settings_volume());
    ESP_LOGI(TAG, "speaker volume curve %s", esp_err_to_name(result));
}

// Opening the speaker codec can fail without printing anything, and a NULL
// handle here is what makes the music page say "音频暂不可用" later. Probe the
// ES8311 once, retry the board init a few times, and leave a log line behind so
// the next occurrence has a trace instead of a silent NULL.
static esp_codec_dev_handle_t start_speaker(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    // ES8311 answers at 0x30 in 8-bit form, which is 0x18 on the 7-bit bus.
    esp_err_t probe = i2c_master_probe(bus, 0x30 >> 1, 100);
    ESP_LOGI(TAG, "ES8311 probe addr=0x%02x %s", 0x30 >> 1, esp_err_to_name(probe));
    ESP_LOGI(TAG, "bsp_audio_init %s", esp_err_to_name(bsp_audio_init(NULL)));
    esp_codec_dev_handle_t dev = bsp_audio_codec_speaker_init();
    for (int attempt = 0; !dev && attempt < 3; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(120));
        dev = bsp_audio_codec_speaker_init();
        ESP_LOGW(TAG, "speaker init retry %d -> %s", attempt + 1, dev ? "ok" : "failed");
    }
    if (dev) apply_speaker_volume_curve(dev);
    return dev;
}

static void run_firmware(void)
{
    ESP_LOGI(TAG, "AMOLED Media %s starting", esp_app_get_description()->version);
    ESP_LOGI(TAG, "reset reason=%d; prior USB mode stage=%d", (int)esp_reset_reason(),
             usb_storage_mode_previous_stage());
    media_settings_init();
    const weather_city_t *legacy_city = media_settings_city();
    weather_places_init(legacy_city->code, legacy_city->latitude, legacy_city->longitude);
    transfer_done = xSemaphoreCreateBinary();
    assert(transfer_done);
    ESP_ERROR_CHECK(bsp_i2c_init());
    esp_err_t sd_result = mount_media_card();
    usb_storage_mode_init(&bsp_sdcard, sd_card_uses_spi, mount_media_card);
    ESP_LOGI(TAG, "SD mount: %s; format disabled", esp_err_to_name(sd_result));
    if (sd_result == ESP_OK) {
        sdmmc_card_print_info(stdout, bsp_sdcard);
    }
#ifdef AMOLED_SILENT_QA
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    gpio_set_direction(BSP_POWER_AMP_IO, GPIO_MODE_OUTPUT);
#else
    speaker = start_speaker();
#endif
    microphone = bsp_audio_codec_microphone_init();
    assistant_voice_init(speaker, microphone);
    tools_ui_init(microphone);
    ESP_LOGI(TAG, "codec_init speaker=%d microphone=%d", speaker != NULL, microphone != NULL);
    esp_lcd_panel_io_handle_t io;
    ESP_ERROR_CHECK(display_init(&io));
    panel_io = io;
    ESP_LOGI(TAG, "DISPLAY bus qspi pclk_hz=%d", LCD_PCLK_HZ);
    esp_lcd_panel_io_callbacks_t callbacks = {.on_color_trans_done = transfer_complete};
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &callbacks, NULL));
    ESP_ERROR_CHECK(display_brightness_set(media_settings_brightness()));
    draw_buffer = heap_caps_malloc(WIDTH * LINES * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    assert(draw_buffer);
    lv_init();
    lv_tick_set_cb(ticks);
    media_ui_init(speaker, sd_result == ESP_OK);
    lv_display_t *display = lv_display_create(WIDTH, HEIGHT);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, draw_buffer, NULL, WIDTH * LINES * 2, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    lv_display_add_event_cb(display, round_area, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_add_event_cb(display, suppress_video_refresh, LV_EVENT_REFR_REQUEST, NULL);
    media_ui_set_video_present(present_video);
    // Factory MADCTL 0xA0 needs the board's swap/mirror touch mapping.
    bsp_display_cfg_t touch_config = {
        .touch_flags = {.swap_xy = 1, .mirror_x = 0, .mirror_y = 1},
    };
    esp_err_t touch_result = bsp_touch_new(&touch_config, &touch);
    ESP_LOGI(TAG, "touch init: %s", esp_err_to_name(touch_result));
    if (touch_result == ESP_OK) {
        touch_input = lv_indev_create();
        lv_indev_set_type(touch_input, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(touch_input, read_touch);
    }
    // Power-on animation runs on the bare panel, before the home page exists:
    // no LVGL screen to tear down afterwards, and any failure just means the
    // device boots straight to the home page as it always did.
    boot_anim_init(anim_blit, anim_refresh);
    boot_anim_play(anim_resolve(media_settings_boot_anim_play(), false), BOOT_ANIM_CLIP_LIMIT_MS);
    present_video(NULL, NULL, NULL);   // release the DMA staging buffer
    home_ui_create(home_action);
    log_font_symbol_coverage();
    {
        board_status_t power = board_status_read();
        ESP_LOGI(TAG, "power: bat=%d %d%% %dmV usb=%d(%dmV) chg=%d done=%d",
                 power.battery_present, power.percent, power.millivolt, power.usb_power,
                 power.vbus_millivolt, power.charging, power.charge_done);
    }
    // A cold boot leaves the ESP32 time domain empty, but the external RTC may
    // still hold the last known time.
    if (time(NULL) < 1735689600) {
        board_time_t rtc_time;
        if (board_status_rtc_get(&rtc_time)) {
            struct tm parts = {
                .tm_year = rtc_time.year - 1900,
                .tm_mon = rtc_time.month - 1,
                .tm_mday = rtc_time.day,
                .tm_hour = rtc_time.hour,
                .tm_min = rtc_time.minute,
                .tm_sec = rtc_time.second,
            };
            struct timeval value = {.tv_sec = timegm(&parts) - 8 * 3600, .tv_usec = 0};
            if (settimeofday(&value, NULL) == 0)
                ESP_LOGI(TAG, "clock restored from RTC %04d-%02d-%02d %02d:%02d", rtc_time.year,
                         rtc_time.month, rtc_time.day, rtc_time.hour, rtc_time.minute);
        }
    }
    usb_serial_jtag_driver_config_t serial_config = {.rx_buffer_size = 8192, .tx_buffer_size = 2048};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&serial_config));
    usb_serial_jtag_vfs_use_driver();
    atomic_store(&last_activity_us, esp_timer_get_time());
    init_screen_key();
    ESP_LOGI(TAG, "READY: j=JPG p=PNG m=MP3 w=WAV v=AVI u=pause s=home A=assistant; full command table in README.md");
    int64_t next_heartbeat = 0;
    bool direct_video = false;
    int64_t next_wifi_open = 0;
    while (1) {
        int64_t network_now = esp_timer_get_time();
        if (assistant_wifi_state() == ASSISTANT_WIFI_OFF && network_now >= next_wifi_open) {
            if (assistant_wifi_open() != ESP_OK)
                next_wifi_open = network_now + 60000000;
        }
        assistant_wifi_poll();
        time_sync_poll(assistant_wifi_state() == ASSISTANT_WIFI_CONNECTED);

        unsigned presses = atomic_exchange(&screen_key_presses, 0);
        while (presses--) {
            atomic_store(&last_activity_us, esp_timer_get_time());
            toggle_screen(display);
        }
        if (atomic_exchange(&shutdown_request, false)) {
            ESP_LOGI(TAG, "side key held: shutting down");
            // power_off() only returns when the assistant is still winding down,
            // so keep the request queued and try again on the next pass.
            if (!power_off(display, "Side key long press")) atomic_store(&shutdown_request, true);
        }
        int wanted_volume = -1, wanted_brightness = -1;
        if (assistant_voice_take_setting(&wanted_volume, &wanted_brightness)) {
            if (wanted_volume >= 0) media_ui_set_volume(wanted_volume);
            if (wanted_brightness >= 0 && display_brightness_set(wanted_brightness) == ESP_OK)
                media_settings_set_brightness(wanted_brightness);
            ESP_LOGI(TAG, "assistant settings volume=%d brightness=%d", wanted_volume, wanted_brightness);
        }
        // The dimmed clock standby is key-only: a stray finger on the glass must
        // not bring the whole UI back. Every other dark-panel state (a clip or a
        // track playing with the panel off) keeps the old tap-to-wake behaviour.
        if (screen_off && !screen_aod &&
            esp_timer_get_time() - screen_off_at > 500000 && screen_touched()) {
            atomic_store(&last_activity_us, esp_timer_get_time());
            toggle_screen(display);
        }
        // The idle clock is only refreshed by touches and keys. Without this,
        // a long film would age the whole idle timeout in the background and
        // the timers would fire the instant the player closed. Music runs the
        // same way: a playlist should not age the timers either.
        if (ui_media_session())
            atomic_store(&last_activity_us, esp_timer_get_time());
        bool running = media_ui_video_running();
        if (running) lv_timer_pause(lv_display_get_refr_timer(display));
        else if (direct_video) lv_obj_invalidate(lv_screen_active());
        direct_video = running;
        // The clock overlay still needs a refresh pass while the screen is off.
        if (!screen_off || screen_aod) lv_timer_handler();
        media_ui_poll();
        tools_ui_poll();
        recorder_ui_poll();
        battery_ui_poll();
        transfer_ui_poll();
        if (!screen_off) home_ui_poll();
        if (!screen_off) clock_ui_poll();
        if (screen_aod) clock_aod_poll();
        poll_rtc_writeback(time_sync_take_success());
        assistant_ui_poll();
        poll_charger();
        poll_battery_guard(display);
        poll_night_mode();
        poll_sleep_timer(display);
        poll_idle_shutdown(display);
        poll_auto_screen_off(display);
        uint8_t command;
        if (!usb_storage_mode_active() && usb_serial_jtag_read_bytes(&command, 1, 0) > 0) {
            // Coordinate probe: `x,y\n. Uses the normal touch path and never
            // invokes an app or audio command while parsing its digits.
            if(command=='`') { diagnostic_read_point=true; diagnostic_point_size=0; continue; }
            if(diagnostic_read_point) {
                if(command=='\n') {
                    diagnostic_point[diagnostic_point_size]=0;
                    int x,y;char tail;
                    int fields=sscanf(diagnostic_point,"%d,%d%c",&x,&y,&tail);
                    if((fields==2 || (fields==3 && (tail=='L' || tail=='D'))) &&
                        x>=0 && x<480 && y>=0 && y<480 && !screen_off) {
                        diagnostic_x=x;diagnostic_y=y;diagnostic_touch='`';
                        diagnostic_long=fields==3 && tail=='L';
                        diagnostic_double=fields==3 && tail=='D';
                        diagnostic_touch_start=esp_timer_get_time();
                    }
                    diagnostic_read_point=false;
                } else if(diagnostic_point_size<sizeof(diagnostic_point)-1 &&
                          ((command>='0' && command<='9') || command==',' ||
                           command=='L' || command=='D')) {
                    diagnostic_point[diagnostic_point_size++]=command;
                } else diagnostic_read_point=false;
                continue;
            }
            if (command == '~') {
                atomic_fetch_add(&screen_key_presses, 1);
                continue;
            }
            if (command == '#') {
                charge_ui_show();
                continue;
            }
            if (screen_off && command != 'q') continue;
            if (assistant_ui_active() && command && strchr("btjpmwvgGU123Fs", command)) {
                if (command == 's') assistant_ui_close();
                continue;
            }
            // Media and the assistant both need the microphone and the screen.
            if (tools_ui_active() && command && strchr("btjpmwvgGUAF", command)) tools_ui_suspend();
            // Only one full-screen page owns the card at a time: anything that
            // opens a player, a tool or the USB receiver takes the hotspot down
            // first, otherwise the HTTP server keeps writing the card a decoder
            // is reading, and the radio stays on for nothing.
            if (command && transfer_ui_active() && strchr("Ajmvwp.123gGUkKxBF\"", command))
                transfer_ui_close();
            if (command == 'A') assistant_ui_open();
            // K/J are voice-service probes only while the assistant page is up.
            // Consume them there so J cannot also inject a synthetic tap.
            // Outside the assistant page they have no other action.
            if (assistant_ui_active() && (command == 'K' || command == 'J')) {
                assistant_ui_check_service(command == 'J');
                continue;
            }
            if (command == 'H') assistant_ui_test_transcript();
            if (command == '8') assistant_ui_preview_scene();
            // 'O' checks whichever HTTP service is up: the setup portal, or the
            // file server when the transfer page owns the radio.
            if (command == 'O') {
                if (file_server_active()) file_server_selftest();
                else assistant_portal_check_http();
            }
            if (command == 'b' && !media_ui_active()) request_benchmark = true;
            if (command == 't' && !media_ui_active()) request_tone = true;
            if (command == 'j') media_ui_demo(MEDIA_PHOTO);
            if (command == 'm') media_ui_demo(MEDIA_MUSIC);
            if (command == 'v') media_ui_demo(MEDIA_VIDEO);
            if (command == 'g') media_ui_demo_file("motion24.avi");
            if (command == 'G') media_ui_demo_file("sync10m.avi");
            if (command == 'U') media_ui_demo_file("tear12.avi");
            if (command == 'u') media_ui_video_toggle();
            // Utilities can be opened straight from the console while testing.
            if (command == 'k') tools_ui_open(TOOL_WEATHER);
            if (command == 'x') tools_ui_open(TOOL_METER);
            // B and T lost their synthetic-touch coordinate branches (see the
            // whitelist below) so they can open the two new full-screen pages
            // from the console instead.
            if (command == 'B') battery_ui_open();
            if (command == 'T') transfer_ui_open();
            // Console switches for the settings that only have an on-screen row.
            if (command == 'o') {
                media_settings_cycle_video_mode();
                ESP_LOGI(TAG, "VIDEO_SETTINGS mode=%d", media_settings_video_mode());
            }
            if (command == 'c') {
                media_settings_cycle_screen_minutes();
                ESP_LOGI(TAG, "SCREEN_SETTINGS screen_minutes=%d", media_settings_screen_minutes());
            }
            if (command >= '1' && command <= '3') media_ui_show(command-'0');
            // '?' prints the media index and '|' has no command at all; neither
            // has a coordinate branch, so neither belongs in the tap whitelist.
            if (strchr("LRCXSVWPDEIMNZYQ[]{}&()yzrifandel!;,^/@*<>=:$%_'J456790",command) && command) {
                diagnostic_touch=command;
                diagnostic_double=false;   // single tap, whatever the last probe was
                diagnostic_touch_start=esp_timer_get_time();
            }
            if (command == 'p') media_ui_demo_file("demo.png");
            if (command == 'w') media_ui_demo_file("demo.wav");
            // Open the downloaded sample track directly, without walking the
            // playlist, so the cover / spectrum / lyric views can be checked.
            // 'j' stays reserved for the JPG demo (see the READY line).
            if (command == '.') media_ui_demo_file("sample_song.mp3");
            // Touch toys. Both characters were free and are not in the
            // coordinate whitelist, so they never inject a synthetic touch.
            if (command == '|') toy_ui_open_particles();
            if (command == '\\') toy_ui_open_scratch();
            // Rehearse the two configured films without rebooting: quotes are
            // the only unclaimed key left in the command table.
            if (command == '"') {
                boot_anim_play(anim_resolve(media_settings_boot_anim_play(), false), BOOT_ANIM_CLIP_LIMIT_MS);
                present_video(NULL, NULL, NULL);
                boot_anim_play(anim_resolve(media_settings_shutdown_anim_play(), true), BOOT_ANIM_CLIP_LIMIT_MS);
                present_video(NULL, NULL, NULL);
            }
            if (command == 's') {
                // The hotspot is part of the transfer page, not a background
                // service: leaving the page must take it down with it.
                transfer_ui_close();
                battery_ui_close();
                media_ui_close();
                tools_ui_suspend();
                toy_ui_close();
                ui_nav_reset();   // global "back to home" discards stale entries
            }
            if (command == '+') media_ui_set_volume(media_settings_volume()+5);
            if (command == '-') media_ui_set_volume(media_settings_volume()-5);
            if (command == 'F') {
                media_ui_close();
                home_ui_show_status("正在接收素材，请稍候…");
                lv_refr_now(NULL);
                esp_err_t received=media_transfer_receive();
                if(received==ESP_OK) media_ui_rescan();
                home_ui_show_status(received==ESP_OK?"素材接收完成":"素材接收失败，请重试");
            }
            if (command == 'h' && !media_ui_video_running()) send_snapshot();
            if (command == '?') media_ui_log_files();
            if (command == 'q') {
                board_status_t power = board_status_read();
                ESP_LOGI(TAG, "POWER available=%d battery=%d percent=%d charging=%d usb=%d charge_state=%u full=%d",
                    power.available, power.battery_present, power.percent, power.charging, power.usb_power,
                    power.charge_state, power.charge_done);
                ESP_LOGI(TAG,"SETTINGS volume=%d brightness=%d",media_settings_volume(),media_settings_brightness());
                ESP_LOGI(TAG,"PHOTO_SETTINGS seconds=%d sequential=%d",
                         media_settings_photo_interval(), media_settings_photo_sequential());
                ESP_LOGI(TAG,"VIDEO_SETTINGS mode=%d", media_settings_video_mode());
                ESP_LOGI(TAG,"SCREEN_SETTINGS screen_minutes=%d city=%s", media_settings_screen_minutes(),
                         weather_place_current()->name);
                ESP_LOGI(TAG,"IDLE_SETTINGS minutes=%d idle_ms=%lld", media_settings_idle_minutes(),
                         (long long)((esp_timer_get_time() - atomic_load(&last_activity_us)) / 1000));
                ESP_LOGI(TAG,"DISPLAY brightness=%d",display_brightness_get());
                ESP_LOGI(TAG,"SCREEN state=%s", screen_off ? "off" : "on");
                ESP_LOGI(TAG,"TOOLS active=%d", tools_ui_active());
                uint64_t total, free_bytes;
                if (sd_result == ESP_OK && esp_vfs_fat_info("/sdcard", &total, &free_bytes) == ESP_OK)
                    ESP_LOGI(TAG,"SD space free_mib=%llu total_mib=%llu",free_bytes >> 20,total >> 20);
            }
        }
        if (request_benchmark) { request_benchmark = false; display_benchmark(display); }
        if (request_tone) {
            request_tone = false;
            if (sd_result == ESP_OK) media_ui_demo_file("demo.wav");
            else test_tone();
        }
        if (esp_timer_get_time() >= next_heartbeat) {
            ESP_LOGI(TAG, "alive internal_free=%u psram_free=%u touch=%u",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), touch_count);
            next_heartbeat = esp_timer_get_time() + 10000000;
        }
        vTaskDelay(pdMS_TO_TICKS(media_ui_video_running()?1:5));
    }
}


void app_main(void)
{
    run_firmware();
}
