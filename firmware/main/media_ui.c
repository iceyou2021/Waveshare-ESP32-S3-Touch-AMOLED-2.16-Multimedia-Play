#include "ui_fonts.h"
#include "ui_transition.h"
#include "ui_input.h"
#include "media_ui.h"
#include "files_ui.h"
#include "media_image.h"
#include "media_music_info.h"
#include "media_music_seek.h"
#include "media_video.h"
#include "media_settings.h"
#include "wallpaper.h"
#include "display_control.h"
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "audio_player.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"

enum {
    PATH_LENGTH = 512,       // scratch buffers used while walking the card
    FILE_BLOCK = 64,
    // One copy of each path lives in the index for as long as the app runs.
    // At 512 bytes an entry was 520 bytes, so doubling the index from 4096 to
    // 8192 already needed 6.2 MB of PSRAM at the moment of the realloc (old
    // and new blocks coexist) and the next doubling was impossible - a card
    // with 9000+ photos stopped around 8k files. 96 bytes fits the usual
    // /sdcard/... paths (32 Chinese characters) and brings an entry down to
    // 104 bytes, so even the 16384->32768 doubling needs only about 5 MB at
    // the realloc - within PSRAM. Paths longer than this are skipped with a
    // warning instead of being silently truncated into a dead entry.
    INDEX_PATH_LENGTH = 96,
};
typedef struct { int kind; uint32_t bytes; char path[INDEX_PATH_LENGTH]; } media_file_t;
static media_file_t *files;
static unsigned file_count, file_capacity;
static unsigned kind_counts[MEDIA_MUSIC + 1];
// The card walk owns a private index. Only media_ui_poll() publishes it, so
// the UI never observes a realloc or partially built list from the worker.
typedef struct { media_file_t *files; unsigned count, capacity; } media_scan_result_t;
static media_scan_result_t scan_result;
static atomic_int scan_state; // 0 idle, 1 running, 2 result ready
static atomic_bool scan_again;
// Folder that playback is limited to (plus its subfolders) when "播放范围" is set
// to 单文件夹. It is derived from the file being shown, not stored: "" plays the
// whole card and is what "全部" always uses.
static char playback_dir[PATH_LENGTH];
static uint32_t music_resume_ms;  // start offset applied by the next show_music()
static bool sd_ready, audio_ready;
static atomic_bool codec_open;
static esp_codec_dev_handle_t codec;
static SemaphoreHandle_t audio_mutex;
static atomic_int audio_event;
static atomic_bool music_invalid;
static atomic_uint audio_bytes_per_second;
static atomic_llong music_elapsed_us;
static atomic_llong music_start_us, music_skip_us;
static atomic_bool music_timing;
static int audio_channels = 2, spec_rate;
static lv_obj_t *overlay, *play_label;
static bool media_leaving, video_entering;
static lv_obj_t *delete_dialog;
// Long-press menu on a photo or clip, and the little confirmation it leaves
// behind. Both live inside `overlay`.
static lv_obj_t *anim_menu, *anim_toast;
// When the hold menu appeared. The finger that opened it is still down, and the
// release right after is reported as a click on whatever is under it - which is
// the first row, i.e. "set as wallpaper" on a picture.
static int64_t anim_menu_shown_at;
static lv_timer_t *anim_toast_timer;
static void anim_toast_forget(void);
static bool delete_resume_video;
static int current_kind, selected = -1;
static int pending_kind;
static media_image_t photo, music_cover;
static bool video_active, video_reported, video_started;
static lv_obj_t *video_image, *video_status, *video_pause_label, *video_controls;
static lv_obj_t *video_top, *video_bottom, *video_timeline, *video_slider, *video_time, *video_volume;
static lv_obj_t *video_volume_slider, *video_volume_text;
static lv_obj_t *video_brightness, *video_brightness_slider, *video_brightness_text;
static lv_draw_buf_t *video_top_pixels, *video_bottom_pixels, *video_timeline_pixels;
static lv_draw_buf_t *video_volume_pixels, *video_brightness_pixels;
static bool video_dragging, video_hud_dirty, video_preview;
static bool video_volume_dragging, video_volume_dirty;
static bool video_brightness_dragging, video_brightness_dirty;
static int64_t video_brightness_applied;
static unsigned video_volume_refreshes;
static bool video_previous_plain;
static int64_t video_hud_until, video_hud_refresh, video_hud_full_at, video_timeline_cost;
// Playback speed. The choice outlives a single clip (binge-watching the next
// episode should not reset it) but not a reboot, which is what a speed control
// is expected to do.
static const float video_rates[] = {0.5f, 1.0f, 1.5f, 2.0f};
static const char *const video_rate_labels[] = {"0.5x", "1.0x", "1.5x", "2.0x"};
static uint8_t video_rate_index = 1;
static lv_obj_t *video_rate_label;
// A buffered still clears the status line on its way in, so a note written just
// before the jump has to survive exactly one pass through that path.
static char video_status_note[40];

// Synced lyrics. The .lrc sits next to the track and is parsed into PSRAM once
// per song; playback position only decides which entry is highlighted.
#define LRC_MAX_LINES 200
#define LRC_MAX_BYTES 32768
static char *lrc_blob;          // line texts, NUL separated
static const char **lrc_text;   // 0 = no lyrics for this track
static uint32_t *lrc_time;      // milliseconds per line
static int lrc_count, lrc_shown = -1;
static lv_obj_t *lyric_now, *lyric_next, *lyric_prev, *lyric_hint;
static void lyric_unload(void);
static esp_err_t (*video_present)(const lv_image_dsc_t *image, const lv_image_dsc_t *previous,
                                  const media_video_hud_t *hud);
static media_video_info_t video_info;
static media_video_frame_t *displayed_frame, *pending_frame;
static media_video_frame_t *video_intro_frame;
static bool auto_play, photo_paused, music_started;
// The file the next advance will show, decided as soon as the current picture
// is up so its decode can run in the background. -1 means "draw it later".
static int photo_next_pick = -1;
static lv_obj_t *music_bar, *music_time, *music_play_icon, *playlist, *playlist_rows;
static unsigned playlist_page;
static uint32_t music_duration_ms;
static bool music_dragging, music_seek_pending;
static bool music_seek_indicator;
static lv_obj_t *photo_controls, *photo_pause_label;
// The two bars live in the always-present control layer but show and hide on
// their own (see photo_chrome_show).
static lv_obj_t *photo_top, *photo_bottom;
static int64_t photo_next_us, photo_controls_until;
// Picture-to-picture transition. The outgoing frame is animated out first, then
// the overlay is rebuilt and the new frame animates in, so the old pixels are
// only released once nothing draws them any more.
static lv_obj_t *photo_image;
static int photo_swap_target = -1;
static photo_effect_t photo_swap_effect = PHOTO_EFFECT_CUT;
static bool photo_swapping;
// Which side the next "滑动" transition enters from; the swipe gestures set it
// so the picture always arrives the way the finger was moving.
static bool photo_slide_from_right = true;
static int32_t photo_scale_base;
// Manual zoom. photo_scale_base already fits the picture to the screen, so this
// multiplies on top of it: 1.0 is the untouched view, 2.0 and 3.0 trade field of
// view for pixels. Only the picture is transformed, never the chrome above it.
static float photo_zoom = 1.0f;
// Decoded size, needed to work out how far the object may travel before an edge
// would come into view. LVGL keeps it in the image descriptor, which lives in
// the cache and can be rebuilt under us, so a copy is kept here.
static uint16_t photo_source_w, photo_source_h;
// Where the image object sits while zoomed. At 1.0 this is just the centred fit.
static lv_coord_t photo_pan_x, photo_pan_y;
// What the image object was last actually placed at, so a clamp that changes
// nothing does not turn into another full-screen repaint.
static lv_coord_t photo_pos_x, photo_pos_y;
static lv_obj_t *photo_zoom_badge;
static int64_t photo_zoom_until;
// A second decode of the same file, larger than the fitted one, swapped in while
// the picture is enlarged. The fitted frame is only ~480 px on its longest side,
// so without this a 3x zoom shows a magnified thumbnail rather than the photo:
// a 1080x1600 original arrives as 488x720 and 2 of every 3 pixels of detail are
// already gone. The detail frame is what makes the enlarged view sharp.
static media_image_t photo_detail;
static bool photo_detail_ready;
// Longest side of the copy in photo_detail. The whole point of decoding per zoom
// is that this matches what is drawn, because a scale of exactly 256 is the only
// one LVGL copies instead of resampling - and resampling a screenful costs 140 ms
// against 20 ms (measured), which is the difference between a pan and a slideshow.
static unsigned photo_detail_side;
// Set when the decoder could not deliver the size that was asked for (the pixel
// budget caps it). Asking again for the same zoom would only repeat the work.
static bool photo_detail_capped;
// Path of the picture on screen, so the detail decode can re-read the same file
// long after photo_begin() has returned.
static char photo_path[PATH_LENGTH];
// Scale and size of the fitted decode, kept so the picture can be handed back to
// it when the zoom returns to 1x - the cache owns that descriptor and nothing
// else remembers what it looked like.
static int32_t photo_fit_scale;
static uint16_t photo_fit_w, photo_fit_h;
static lv_image_dsc_t photo_fit_dsc;
// A 480x480 window rendered by the CPU when LVGL would otherwise have to
// resample. JPEG decoding cannot enlarge a 480x480 original, so a 2x/3x zoom of
// such a file has no 1:1 source to copy from; feeding LVGL a scale of 512/768
// turns every pan into a 140 ms per-pixel transform. Here the CPU samples the
// visible window only, and the image object stays at scale 256.
static lv_image_dsc_t photo_view_dsc;
static uint16_t *photo_view_pixels;
static const lv_image_dsc_t *photo_view_src;
static int32_t photo_view_scale;
static bool photo_view_active;
static int64_t photo_view_render_last_us;
static int64_t photo_view_render_max_us;
// Background decode of the enlarged copy: see photo_detail_request().
static TaskHandle_t photo_detail_task_handle;
static SemaphoreHandle_t photo_detail_lock;
static media_image_t photo_detail_result;
static char photo_detail_target_path[PATH_LENGTH];
static unsigned photo_detail_target_side;
static volatile bool photo_detail_busy;
static volatile bool photo_detail_done;
static volatile bool photo_detail_gave_up;
// Defined next to the zoom code, freed from the teardown paths above it.
static void photo_detail_drop(void);
static void photo_zoom_clamp(void);
static void photo_view_detach(void);
static void photo_drawn_size(int32_t *width, int32_t *height);
// Set once the finger has actually travelled during this press. Dragging around
// a zoomed picture must not also open the "set as animation" menu, which is the
// long-press action on the very same object.
static bool photo_pan_moved;
// Double tap is detected on the second PRESS, not on its CLICKED: the first tap
// of the pair toggles the control layer, and when the bars were hidden that
// shows a new object under the finger, which costs LVGL the second CLICKED
// altogether. The flag tells the release handler that its tap has already been
// spent on the zoom.
static bool photo_double_pending;
static int64_t photo_last_press_us;
static lv_point_t photo_last_press_point;
static const char *TAG = "library";

int media_ui_file_kind(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    if (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg") || !strcasecmp(ext, ".png")) return MEDIA_PHOTO;
    if (!strcasecmp(ext, ".avi")) return MEDIA_VIDEO;
    if (!strcasecmp(ext, ".mp3") || !strcasecmp(ext, ".wav")) return MEDIA_MUSIC;
    return 0;
}

static const char *path_basename(const char *path)
{
    const char *name = strrchr(path, '/');
    return name ? name + 1 : path;
}

static const char *file_name(int index)
{
    return path_basename(files[index].path);
}

// The index grows with the card instead of stopping at a fixed file count.
static bool reserve_file(void)
{
    if (file_count < file_capacity) return true;
    unsigned capacity = file_capacity ? file_capacity * 2 : FILE_BLOCK;
    media_file_t *grown = heap_caps_realloc(files, capacity * sizeof(*files), MALLOC_CAP_SPIRAM);
    if (!grown) {
        ESP_LOGW(TAG, "media index stopped at %u files: out of PSRAM", file_count);
        return false;
    }
    files = grown;
    file_capacity = capacity;
    return true;
}

static bool reserve_scan_file(media_scan_result_t *result)
{
    if (result->count < result->capacity) return true;
    unsigned capacity = result->capacity ? result->capacity * 2 : FILE_BLOCK;
    media_file_t *grown = heap_caps_realloc(result->files, capacity * sizeof(*result->files), MALLOC_CAP_SPIRAM);
    if (!grown) {
        ESP_LOGW(TAG, "background media index stopped at %u files: out of PSRAM", result->count);
        return false;
    }
    result->files = grown;
    result->capacity = capacity;
    return true;
}

// Scope is a path prefix, so a file in /sdcard/pictures/2026 counts as being
// inside /sdcard/pictures - a folder that has been lived in, not a flat list.
static bool recording_session;

static bool is_recording(const char *path)
{
    static const char prefix[] = "/sdcard/recordings/";
    return !strncasecmp(path, prefix, sizeof(prefix) - 1);
}

static bool in_audio_collection(const char *path)
{
    return is_recording(path) == recording_session;
}

static bool in_range(const char *path)
{
    if (media_ui_file_kind(path) == MEDIA_MUSIC && !in_audio_collection(path)) return false;
    size_t length = strlen(playback_dir);
    if (!length) return true;
    if (strncmp(path, playback_dir, length)) return false;
    return path[length] == '/' || path[length] == '\0';
}

// Whole-card counts. The player narrows its own walk, but the home cards, the
// grid and the playlist always describe the card, not the current folder.
static void recount_kinds(void)
{
    memset(kind_counts, 0, sizeof(kind_counts));
    if (!files) return;
    for (unsigned i = 0; i < file_count; ++i) {
        int kind = files[i].kind;
        if (kind < MEDIA_PHOTO || kind > MEDIA_MUSIC) continue;
        if (kind == MEDIA_MUSIC && is_recording(files[i].path)) continue;
        ++kind_counts[kind];
    }
}

// How many files of `kind` the player can reach right now; the denominator of
// the "3 / 7" counter has to match the list it is walking.
static unsigned range_count(int kind)
{
    unsigned count = 0;
    if (!files) return 0;
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == kind && in_range(files[i].path)) ++count;
    return count;
}

// "单文件夹" pins playback to the folder of the file the user just opened.
static void range_from_index(int index)
{
    playback_dir[0] = 0;
    if (!media_settings_folder_only() || !files || index < 0 || (unsigned)index >= file_count) return;
    snprintf(playback_dir, sizeof(playback_dir), "%s", files[index].path);
    char *slash = strrchr(playback_dir, '/');
    if (!slash || slash == playback_dir) playback_dir[0] = 0;
    else *slash = '\0';
}

static void scan_dir(char path[PATH_LENGTH], unsigned depth, media_scan_result_t *result)
{
    DIR *dir = opendir(path);
    if (!dir) return;
    size_t prefix = strlen(path);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.' || !strcasecmp(entry->d_name, "System Volume Information")) continue;
        // Installed app icons, scenes and sound effects belong to the app,
        // rather than the user's photo/music libraries. Recorder memos live in
        // their own folder and are reached from the recorder page, so they must
        // not show up in the music list either.
        if (!depth && (!strcasecmp(entry->d_name,"PXA") ||
                       !strcasecmp(entry->d_name,"PXA-Games"))) continue;
        int length = snprintf(path + prefix, PATH_LENGTH - prefix, "/%s", entry->d_name);
        if (length < 0 || (size_t)length >= PATH_LENGTH - prefix) continue;
        if (entry->d_type == DT_DIR) {
            if (depth < 12) scan_dir(path, depth + 1, result);
            continue;
        }
        int kind = media_ui_file_kind(entry->d_name);
        if (!kind) continue;
        struct stat info;
        if (stat(path, &info) || !S_ISREG(info.st_mode)) continue;
        size_t path_bytes = prefix + length + 1;
        if (path_bytes > INDEX_PATH_LENGTH) {
            ESP_LOGW(TAG, "scan skip long path (%u > %u): %s",
                     (unsigned)path_bytes, (unsigned)INDEX_PATH_LENGTH, path);
            continue;
        }
        if (!reserve_scan_file(result)) break;
        media_file_t *item = &result->files[result->count];
        memcpy(item->path, path, path_bytes);
        item->kind = kind;
        item->bytes = info.st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)info.st_size;
        ++result->count;
    }
    closedir(dir);
    path[prefix] = '\0';
}

static int compare_files(const void *a, const void *b)
{
    const media_file_t *x = a, *y = b;
    if (x->kind != y->kind) return x->kind - y->kind;
    if (x->kind == MEDIA_PHOTO) {
        int by_name = strcasecmp(path_basename(x->path), path_basename(y->path));
        if (by_name) return by_name;
    }
    return strcasecmp(x->path, y->path);
}

static void media_scan_task(void *arg)
{
    (void)arg;
    media_scan_result_t result = {0};
    char path[PATH_LENGTH] = "/sdcard";
    scan_dir(path, 0, &result);
    if (result.count > 1) qsort(result.files, result.count, sizeof(*result.files), compare_files);
    scan_result = result;
    atomic_store(&scan_state, 2);
    vTaskDelete(NULL);
}

static void media_scan_start(void)
{
    int expected = 0;
    if (!atomic_compare_exchange_strong(&scan_state, &expected, 1)) {
        if (expected == 1 || expected == 2) atomic_store(&scan_again, true);
        return;
    }
    BaseType_t created = xTaskCreatePinnedToCore(media_scan_task, "media_scan", 6144, NULL, 1, NULL, 0);
    if (created != pdPASS) {
        atomic_store(&scan_state, 0);
        ESP_LOGW(TAG, "could not start background media scan");
    }
}

static bool scan_result_add(const media_file_t *item)
{
    for (unsigned i = 0; i < scan_result.count; ++i)
        if (!strcmp(scan_result.files[i].path, item->path)) return true;
    if (!reserve_scan_file(&scan_result)) return false;
    scan_result.files[scan_result.count++] = *item;
    return true;
}

static esp_err_t audio_mute_locked(AUDIO_PLAYER_MUTE_SETTING state)
{
    int result = codec_open ? esp_codec_dev_set_out_mute(codec, state == AUDIO_PLAYER_MUTE) : ESP_CODEC_DEV_OK;
    return result == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

static esp_err_t audio_mute_timed(AUDIO_PLAYER_MUTE_SETTING state, uint32_t timeout_ms)
{
    TickType_t wait = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
    if (xSemaphoreTake(audio_mutex, wait) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t result = audio_mute_locked(state);
    xSemaphoreGive(audio_mutex);
    return result;
}

static esp_err_t audio_mute(AUDIO_PLAYER_MUTE_SETTING state)
{
    return audio_mute_timed(state, 0);
}

static esp_err_t audio_clock_locked(uint32_t rate, uint32_t bits, i2s_slot_mode_t channels,
                                    esp_codec_dev_sample_info_t *out_info)
{
    if (codec_open) esp_codec_dev_close(codec);
    codec_open = false;
    esp_codec_dev_sample_info_t info = {
        .sample_rate = rate, .bits_per_sample = bits,
        .channel = channels == I2S_SLOT_MODE_MONO ? 1 : 2,
    };
    int result = esp_codec_dev_open(codec, &info);
    if (result == ESP_CODEC_DEV_OK) {
        codec_open = true;
        atomic_store(&audio_bytes_per_second, rate * 2 * info.channel);
        audio_channels = info.channel;
        spec_rate = (int)rate;
        esp_codec_dev_set_out_vol(codec, media_settings_volume());
        esp_codec_dev_set_out_mute(codec, false);
    }
    *out_info = info;
    return result == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

static esp_err_t audio_clock_timed(uint32_t rate, uint32_t bits, i2s_slot_mode_t channels,
                                   uint32_t timeout_ms)
{
    if (bits != 16 || rate < 8000 || rate > 48000) return ESP_ERR_NOT_SUPPORTED;
    TickType_t wait = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
    if (xSemaphoreTake(audio_mutex, wait) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_codec_dev_sample_info_t info;
    esp_err_t result = audio_clock_locked(rate, bits, channels, &info);
    xSemaphoreGive(audio_mutex);
    ESP_LOGI(TAG, "audio format %u Hz %u bits %d channels result=%d",
             (unsigned)rate, (unsigned)bits, info.channel, result);
    return result;
}

static esp_err_t audio_clock(uint32_t rate, uint32_t bits, i2s_slot_mode_t channels)
{
    return audio_clock_timed(rate, bits, channels, 0);
}

// ---- Spectrum -------------------------------------------------------------
// The audio callback only copies mono frames into a ring buffer; the FFT and
// the drawing happen on the UI task so a slow frame can never starve the codec.
#define SPEC_FFT 512
#define SPEC_RING 1024
#define SPEC_BANDS 28
static int16_t *spec_ring;
static atomic_uint spec_write;
static float spec_level[SPEC_BANDS];
static lv_obj_t *spec_area;
static int64_t spec_next;

// Cover art, the analyser and the lyrics share exactly one stage. Only one of
// them is shown, so the bars never have to fight the artwork for space; a tap
// on the stage cycles 封面 -> 频谱 -> 歌词 and back.
enum { STAGE_X = 24, STAGE_Y = 120, STAGE_W = 432, STAGE_H = 176 };
enum { VIEW_COVER = 0, VIEW_SPECTRUM = 1, VIEW_LYRICS = 2 };
static int music_view = VIEW_COVER;
static lv_obj_t *music_stage, *cover_view, *spectrum_view, *lyric_view;
static lv_obj_t *view_dots[3], *view_badge;

static void spec_push(const int16_t *data, size_t samples, int channels)
{
    if (!spec_ring || channels < 1) return;
    unsigned index = atomic_load(&spec_write);
    for (size_t i = 0; i + (size_t)channels <= samples; i += (size_t)channels)
        spec_ring[(index++) & (SPEC_RING - 1)] = data[i];
    atomic_store(&spec_write, index);
}

static void spec_fft(float *re, float *im, int n)
{
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const float angle = -6.28318530718f / (float)len;
        const float wr = cosf(angle), wi = sinf(angle);
        for (int i = 0; i < n; i += len) {
            float cr = 1.0f, ci = 0.0f;
            for (int k = 0; k < len / 2; ++k) {
                const int a = i + k, b = a + len / 2;
                const float vr = re[b] * cr - im[b] * ci;
                const float vi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - vr;
                im[b] = im[a] - vi;
                re[a] += vr;
                im[a] += vi;
                const float next = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = next;
            }
        }
    }
}

static void spec_update(void)
{
    if (!spec_ring || !spec_rate) return;
    static float *re, *im;
    if (!re) {
        re = heap_caps_malloc(sizeof(float) * SPEC_FFT, MALLOC_CAP_SPIRAM);
        im = heap_caps_malloc(sizeof(float) * SPEC_FFT, MALLOC_CAP_SPIRAM);
        if (!re || !im) {
            free(re);
            free(im);
            re = im = NULL;
            return;
        }
    }
    unsigned end = atomic_load(&spec_write);
    for (int i = 0; i < SPEC_FFT; ++i) {
        int16_t sample = spec_ring[(end - SPEC_FFT + i) & (SPEC_RING - 1)];
        // Hann window keeps neighbouring tones from smearing into each other.
        float envelope = 0.5f - 0.5f * cosf(6.28318530718f * (float)i / (SPEC_FFT - 1));
        re[i] = (float)sample / 32768.0f * envelope;
        im[i] = 0.0f;
    }
    spec_fft(re, im, SPEC_FFT);

    for (int band = 0; band < SPEC_BANDS; ++band) {
        // Logarithmic spacing: 60 Hz .. 12 kHz.
        float low = 60.0f * powf(200.0f, (float)band / SPEC_BANDS);
        float high = 60.0f * powf(200.0f, (float)(band + 1) / SPEC_BANDS);
        int from = (int)(low * SPEC_FFT / (float)spec_rate);
        int to = (int)(high * SPEC_FFT / (float)spec_rate);
        if (from < 1) from = 1;
        if (to <= from) to = from + 1;
        if (to > SPEC_FFT / 2) to = SPEC_FFT / 2;
        float peak = 0.0f;
        for (int bin = from; bin < to; ++bin) {
            // The Hann window halves coherent gain, so 4/N turns a bin back
            // into a 0..1 amplitude. Without this every band clips at full
            // height and the analyser looks like a flat staircase.
            float amplitude = sqrtf(re[bin] * re[bin] + im[bin] * im[bin]) *
                              4.0f / (float)SPEC_FFT;
            if (amplitude > peak) peak = amplitude;
        }
        // -54 dB .. 0 dB across the bar height keeps quiet passages moving.
        float db = 20.0f * log10f(peak + 1e-5f);
        float level = (db + 54.0f) / 54.0f;
        if (level < 0.0f) level = 0.0f;
        if (level > 1.0f) level = 1.0f;
        // Fast attack, slow release reads like a real analyser.
        spec_level[band] = level > spec_level[band] ? level : spec_level[band] * 0.80f;
    }
}

static void spec_draw(lv_event_t *event)
{
    if (!spec_area) return;
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_area_t area = {0};
    lv_obj_get_coords(spec_area, &area);
    int width = lv_area_get_width(&area), height = lv_area_get_height(&area);
    const int slot = width / SPEC_BANDS, bar = slot > 3 ? slot - 3 : slot;

    for (int band = 0; band < SPEC_BANDS; ++band) {
        int bar_height = (int)(spec_level[band] * (float)height);
        if (bar_height < 2) bar_height = 2;
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        // Low frequencies lean cyan, highs lean magenta.
        uint8_t mix = (uint8_t)(band * 255 / (SPEC_BANDS - 1));
        dsc.bg_color = lv_color_mix(lv_color_hex(0xff4f9a), lv_color_hex(0x53e0ff), mix);
        dsc.bg_opa = LV_OPA_COVER;
        dsc.radius = 3;
        lv_area_t bar_area = {
            .x1 = area.x1 + band * slot,
            .x2 = area.x1 + band * slot + bar - 1,
            .y1 = area.y2 - bar_height + 1,
            .y2 = area.y2,
        };
        lv_draw_rect(layer, &dsc, &bar_area);
    }
}

static void spec_poll(bool playing)
{
    if (!spec_area) return;
    int64_t now = esp_timer_get_time();
    if (now < spec_next) return;
    // Matches the ~15 fps driver tick in the poll loop; a smaller value here
    // would just alias against it and make the bars judder.
    spec_next = now + 65000;
    // The FFT is only worth its CPU when the analyser is actually on screen.
    if (music_view != VIEW_SPECTRUM || !spectrum_view ||
        lv_obj_has_flag(spectrum_view, LV_OBJ_FLAG_HIDDEN)) return;
    if (playing) spec_update();
    else for (int i = 0; i < SPEC_BANDS; ++i) spec_level[i] *= 0.82f;
    lv_obj_invalidate(spec_area);
}

static esp_err_t audio_write(const void *data, size_t size, size_t *written, uint32_t timeout_ms)
{
    unsigned rate = atomic_load(&audio_bytes_per_second);
    size_t skip_bytes = 0;
    if (atomic_load(&music_timing) && rate) {
        int64_t skip = atomic_load(&music_skip_us);
        if (skip > 0) {
            uint64_t frames = ((uint64_t)skip * rate + 3999999) / 4000000;
            skip_bytes = frames >= size / 4 ? size : (size_t)frames * 4;
            int64_t skipped_us = (uint64_t)skip_bytes * 1000000 / rate;
            int64_t remaining = skip > skipped_us ? skip - skipped_us : 0;
            atomic_store(&music_skip_us, remaining);
            if (!remaining) ESP_LOGI(TAG, "music seek reached");
            if (skip_bytes == size) {
                *written = size;
                static unsigned discard_count;
                if (++discard_count % 8 == 0) vTaskDelay(1);
                return ESP_OK;
            }
        }
    }
    TickType_t wait = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : pdMS_TO_TICKS(1000);
    if (xSemaphoreTake(audio_mutex, wait) != pdTRUE) {
        *written = 0;
        return ESP_ERR_TIMEOUT;
    }
    int result = esp_codec_dev_write(codec, (uint8_t *)data + skip_bytes, size - skip_bytes);
    xSemaphoreGive(audio_mutex);
    *written = result == ESP_CODEC_DEV_OK ? size : 0;
    if (*written && rate && atomic_load(&music_timing)) {
        atomic_fetch_add(&music_elapsed_us, (uint64_t)(*written - skip_bytes) * 1000000 / rate);
        if (spec_ring)
            spec_push((const int16_t *)((const uint8_t *)data + skip_bytes),
                      (size - skip_bytes) / sizeof(int16_t), audio_channels);
    }
    return result == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
}

static void player_event(audio_player_cb_ctx_t *event)
{
    int previous = atomic_exchange(&audio_event, event->audio_event);
    if (event->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_UNKNOWN_FILE_TYPE)
        atomic_store(&music_invalid, true);
    else if (event->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_PLAYING ||
             event->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_COMPLETED_PLAYING_NEXT)
        atomic_store(&music_invalid, false);
    if (event->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_COMPLETED_PLAYING_NEXT ||
        (event->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_PLAYING &&
         previous != AUDIO_PLAYER_CALLBACK_EVENT_PAUSE))
        atomic_store(&music_elapsed_us, atomic_load(&music_start_us));
    ESP_LOGI(TAG, "audio event=%d", event->audio_event);
}

void media_ui_set_volume(int value)
{
    ESP_LOGI(TAG, "set volume=%d", value);
    media_settings_set_volume(value);
    int volume = media_settings_volume();
    // The level can also be changed from the settings page or over the console,
    // so an on-screen volume bar has to follow it even without a drag.
    if (video_volume_slider && !media_leaving && !delete_dialog) {
        lv_slider_set_value(video_volume_slider, volume, LV_ANIM_OFF);
        video_volume_dirty = true;
    }
    if (video_volume_text) lv_label_set_text_fmt(video_volume_text, "%d%%", volume);
    if (!audio_mutex || !codec) return;
    xSemaphoreTake(audio_mutex,portMAX_DELAY);
    if (codec_open) esp_codec_dev_set_out_vol(codec,media_settings_volume());
    xSemaphoreGive(audio_mutex);
    ESP_LOGI(TAG,"volume=%d",media_settings_volume());
}

static void volume_changed(lv_event_t *event)
{
    lv_obj_t *slider=lv_event_get_target(event);
    int value=lv_slider_get_value(slider);
    lv_obj_t *label=lv_event_get_user_data(event);
    lv_label_set_text_fmt(label,"音量 %d%%",value);
    if(lv_event_get_code(event)==LV_EVENT_RELEASED) media_ui_set_volume(value);
}

void media_ui_volume_slider(lv_obj_t *parent,int x,int y,int width)
{
    lv_obj_t *group=lv_obj_create(parent);
    lv_obj_remove_style_all(group);
    lv_obj_set_pos(group,x,y);
    lv_obj_set_size(group,width,72);
    lv_obj_set_style_radius(group,16,0);
    lv_obj_set_style_bg_color(group,lv_color_hex(0x182332),0);
    lv_obj_set_style_bg_opa(group,LV_OPA_90,0);
    lv_obj_remove_flag(group,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *label=lv_label_create(group);
    lv_label_set_text_fmt(label,"音量 %d%%",media_settings_volume());
    lv_obj_set_pos(label,18,5);
    lv_obj_t *slider=lv_slider_create(group);
    lv_obj_set_pos(slider,24,49);
    lv_obj_set_size(slider,width-48,7);
    lv_slider_set_range(slider,0,100);
    lv_slider_set_value(slider,media_settings_volume(),LV_ANIM_OFF);
    lv_obj_set_style_bg_color(slider,lv_color_hex(0x304459),LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider,lv_color_hex(0x68cfb1),LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider,lv_color_hex(0xedf3fa),LV_PART_KNOB);
    lv_obj_remove_flag(slider,LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(slider,volume_changed,LV_EVENT_VALUE_CHANGED,label);
    lv_obj_add_event_cb(slider,volume_changed,LV_EVENT_RELEASED,label);
}

static bool ensure_audio_player(void)
{
    if (audio_ready) return true;
    if (!codec || !audio_mutex) return false;
    audio_player_config_t config = {.mute_fn = audio_mute, .clk_set_fn = audio_clock,
        .write_fn = audio_write, .priority = 4, .coreID = 1, .force_stereo = true};
    audio_ready = audio_player_new(config) == ESP_OK;
    if (audio_ready) audio_player_callback_register(player_event, NULL);
    return audio_ready;
}

static void clear_video(bool deferred)
{
    // Delete the LVGL image before releasing its retained pixel buffer.
    if (deferred) media_video_stop_deferred();
    else media_video_stop();
    if (video_active && video_present) video_present(NULL, NULL, NULL);
    if (video_top_pixels) lv_draw_buf_destroy(video_top_pixels);
    if (video_bottom_pixels) lv_draw_buf_destroy(video_bottom_pixels);
    if (video_timeline_pixels) lv_draw_buf_destroy(video_timeline_pixels);
    if (video_volume_pixels) lv_draw_buf_destroy(video_volume_pixels);
    if (video_brightness_pixels) lv_draw_buf_destroy(video_brightness_pixels);
    video_top_pixels = video_bottom_pixels = video_timeline_pixels = NULL;
    video_volume_pixels = video_brightness_pixels = NULL;
    video_active = false;
    video_started = false;
    video_entering = false;
    displayed_frame = pending_frame = video_intro_frame = NULL;
    video_image = video_status = video_pause_label = video_controls = NULL;
    video_top = video_bottom = video_timeline = video_slider = video_time = NULL;
    video_volume = NULL;
    video_volume_slider = video_volume_text = NULL;
    video_brightness = video_brightness_slider = video_brightness_text = NULL;
    video_dragging = video_hud_dirty = video_preview = false;
    video_volume_dragging = video_volume_dirty = false;
    video_brightness_dragging = video_brightness_dirty = false;
    video_brightness_applied = 0;
    video_volume_refreshes = 0;
    video_previous_plain = false;
    video_rate_label = NULL;
    video_status_note[0] = 0;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, int y, int width)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int x, int y, int width,
                              lv_event_cb_t callback, intptr_t action)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, width, 48);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x20344d), 0);
    lv_obj_set_style_text_font(button, &ui_font_16, 0);
    ui_input_attach(button);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, (void *)action);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return button;
}

enum { ACCENT_MUSIC = 0x65ddba, ACCENT_VIDEO = 0xffa33d, ACCENT_PHOTO = 0xb1a7ff };

static lv_obj_t *make_layer(lv_obj_t *parent, int x, int y, int width, int height, uint32_t color, lv_opa_t opacity)
{
    lv_obj_t *layer = lv_obj_create(parent);
    lv_obj_remove_style_all(layer);
    lv_obj_set_pos(layer, x, y);
    lv_obj_set_size(layer, width, height);
    lv_obj_set_style_bg_color(layer, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(layer, opacity, 0);
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    return layer;
}

static lv_obj_t *label_at(lv_obj_t *parent, const char *text, int x, int y, const lv_font_t *font)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, text);
    return label;
}

static lv_obj_t *icon_button(lv_obj_t *parent, const char *icon, int x, int y, int size,
                             uint32_t background, uint32_t foreground, lv_event_cb_t callback, intptr_t action)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, size, size);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(background), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x536075), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(button, 4);
    ui_input_attach(button);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, (void *)action);
    lv_obj_t *label = label_at(button, icon, 0, 0, size >= 48 ? &ui_font_24 : &ui_font_20);
    lv_obj_set_style_text_color(label, lv_color_hex(foreground), 0);
    lv_obj_center(label);
    return button;
}

static void back_clicked(lv_event_t *event);
static void delete_clicked(lv_event_t *event);
static void grid_destroy(void);
static void grid_open(int kind);
static void grid_load_next(void);
static void grid_entry_clicked(lv_event_t *event);
static bool return_to_grid;
static lv_obj_t *grid;

// The grid used to drop straight back to the home page. Remember the player it
// replaced so its back button restores that photo/video instead. A path (not an
// array index) survives a rescan reordering; a missing file falls back to home.
static char grid_return_path[PATH_LENGTH];
static int grid_return_kind;
static bool grid_return_auto_play, grid_return_photo_paused;

static void grid_remember_current(void)
{
    grid_return_kind = current_kind;
    grid_return_auto_play = auto_play;
    grid_return_photo_paused = photo_paused;
    if (selected >= 0 && (unsigned)selected < file_count &&
        (current_kind == MEDIA_PHOTO || current_kind == MEDIA_VIDEO))
        snprintf(grid_return_path, sizeof(grid_return_path), "%s", files[selected].path);
    else grid_return_path[0] = 0;
}

static int grid_return_index(void)
{
    if (!grid_return_path[0] || !files) return -1;
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == grid_return_kind &&
            !strcmp(files[i].path, grid_return_path)) return (int)i;
    return -1;
}

static void player_heading(lv_obj_t *parent, const char *title, uint32_t accent, const char *right)
{
    lv_obj_set_ext_click_area(
        icon_button(parent, LV_SYMBOL_LEFT, 27, 16, 38, 0x252b33, 0xf0f3f8, back_clicked, 0), 12);
    lv_obj_t *mark = make_layer(parent, 74, 23, 5, 24, accent, LV_OPA_COVER);
    lv_obj_set_style_radius(mark, 2, 0);
    lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);
    label_at(parent, title, 89, 16, &ui_font_24);
    icon_button(parent, LV_SYMBOL_TRASH, 297, 15, 42, 0x252b33, 0xf0f3f8, delete_clicked, 0);
    if (right) {
        lv_obj_t *label = label_at(parent, right, 0, 0, &ui_font_20);
        lv_obj_align(label, LV_ALIGN_TOP_RIGHT, -32, 21);
    }
}

// Pill in the middle of the player header; the nine-cell browser is reachable
// from the controls a tap brings up, not from opening the album or videos.
static void grid_entry(lv_obj_t *parent, int y, lv_event_cb_t callback)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, 186, y);
    lv_obj_set_size(button, 108, 38);
    lv_obj_set_style_radius(button, 19, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x252b33), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x536075), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(button, 4);
    ui_input_attach(button);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = label_at(button, LV_SYMBOL_IMAGE, 12, 10, &ui_font_16);
    lv_obj_set_style_text_color(icon, lv_color_hex(0xcbd6e4), 0);
    lv_obj_t *text = label_at(button, "九宫格", 34, 10, &ui_font_16);
    lv_obj_set_style_text_color(text, lv_color_hex(0xf0f3f8), 0);
}

static unsigned media_ordinal(int index)
{
    unsigned ordinal = 0;
    for (int i = 0; i <= index; ++i)
        if (files[i].kind == files[index].kind && in_range(files[i].path)) ++ordinal;
    return ordinal;
}

static void display_name(int index, char *out, size_t capacity)
{
    const char *name = file_name(index);
    const char *extension = strrchr(name, '.');
    snprintf(out, capacity, "%.*s", extension ? (int)(extension - name) : (int)strlen(name), name);
}

static void style_filename(lv_obj_t *label, const lv_font_t *ascii_font)
{
    const unsigned char *text = (const unsigned char *)lv_label_get_text(label);
    while (*text && *text < 0x80) ++text;
    const lv_font_t *font = *text ? &ui_font_chat : ascii_font;
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_height(label, lv_font_get_line_height(font));
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
}

static void track_count(int index, char *out, size_t capacity)
{
    snprintf(out, capacity, "%u / %u", media_ordinal(index), range_count(files[index].kind));
}

static void label_time(lv_obj_t *label, uint32_t ms)
{
    unsigned seconds = ms / 1000;
    lv_label_set_text_fmt(label, "%u:%02u", seconds / 60, seconds % 60);
}

static void progress_style(lv_obj_t *bar, uint32_t accent)
{
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x48505c), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, lv_color_hex(accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, lv_color_hex(accent), LV_PART_KNOB);
}

static void clear_music_ui(void)
{
    media_image_free(&music_cover);
    music_bar = music_time = music_play_icon = playlist = playlist_rows = NULL;
    music_dragging = music_seek_pending = false;
    music_seek_indicator = false;
    // The labels die with the overlay, so drop the dangling pointers first and
    // release the parsed lyrics only after they are gone.
    lyric_now = lyric_next = lyric_prev = lyric_hint = NULL;
    lyric_unload();
    music_stage = cover_view = spectrum_view = lyric_view = NULL;
    view_badge = NULL;
    for (int i = 0; i < 3; ++i) view_dots[i] = NULL;
    spec_area = NULL;
    // The 2 KB ring stays allocated on purpose. spec_push() runs in the audio
    // write callback, outside the codec lock, so freeing the ring here could pull
    // it out from under a write that is already in flight and corrupt the heap.
    // It is reused verbatim the next time the analyser is opened.
    for (int i = 0; i < SPEC_BANDS; ++i) spec_level[i] = 0;
}

// Decoded photos survive a few slide changes. CONFIG_LV_CACHE_DEF_SIZE is 0,
// so lv_image_cache_drop() cannot help here: every swipe really did re-read the
// file from the card and run the JPEG/PNG decoder again. The cache owns the
// pixels and `photo` only borrows them while the image is on screen.
//
// Six slots because the prefetch worker below keeps the *next* frame here as
// well: with three slots a prefetch evicted the picture that was on screen, so
// paging backwards re-decoded it and the win cancelled itself out.
enum { PHOTO_CACHE_SLOTS = 6, PHOTO_CACHE_LIMIT = 3 * 1024 * 1024 };
typedef struct {
    char path[PATH_LENGTH];
    media_image_t image;
    uint32_t used;
    bool pinned;
} photo_cache_t;
static photo_cache_t photo_cache[PHOTO_CACHE_SLOTS];
static uint32_t photo_cache_clock;
static bool photo_borrowed;
// The prefetch worker inserts from its own task, so every table access is
// serialised. Functions whose name ends in _locked assume the caller holds it.
static SemaphoreHandle_t photo_cache_lock;

static void photo_cache_lock_take(void)
{
    if (photo_cache_lock) xSemaphoreTake(photo_cache_lock, portMAX_DELAY);
}

static void photo_cache_lock_give(void)
{
    if (photo_cache_lock) xSemaphoreGive(photo_cache_lock);
}

static size_t photo_cache_bytes(void)
{
    size_t total = 0;
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i)
        total += photo_cache[i].image.descriptor.data_size;
    return total;
}

static void photo_cache_evict_one(void)
{
    int victim = -1;
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i) {
        if (!photo_cache[i].image.pixels || photo_cache[i].pinned) continue;
        if (victim < 0 || photo_cache[i].used < photo_cache[victim].used) victim = i;
    }
    if (victim < 0) return;
    media_image_free(&photo_cache[victim].image);
    photo_cache[victim].path[0] = 0;
}

static void photo_cache_clear(void)
{
    photo_cache_lock_take();
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i) {
        media_image_free(&photo_cache[i].image);
        photo_cache[i].path[0] = 0;
        photo_cache[i].pinned = false;
    }
    photo_cache_lock_give();
}

static void photo_cache_unpin_all(void)
{
    photo_cache_lock_take();
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i) photo_cache[i].pinned = false;
    photo_cache_lock_give();
}

// A close-up decode wants up to 3.2 MB in one piece; the prefetched neighbours
// are the cheapest thing to hand back, and the next swipe re-fetches them.
static void photo_cache_drop_unpinned(void)
{
    photo_cache_lock_take();
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i) {
        if (!photo_cache[i].image.pixels || photo_cache[i].pinned) continue;
        media_image_free(&photo_cache[i].image);
        photo_cache[i].path[0] = 0;
    }
    photo_cache_lock_give();
}

static void photo_release(void)
{
    if (photo_borrowed) memset(&photo, 0, sizeof(photo));
    else media_image_free(&photo);
    photo_borrowed = false;
}

static photo_cache_t *photo_cache_find(const char *path)
{
    photo_cache_lock_take();
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i)
        if (photo_cache[i].image.pixels && !strcmp(photo_cache[i].path, path)) {
            photo_cache[i].used = ++photo_cache_clock;
            photo_cache[i].pinned = true;
            photo_cache_lock_give();
            return &photo_cache[i];
        }
    photo_cache_lock_give();
    return NULL;
}

// Look without claiming: the prefetch worker only needs to know whether the
// file is already there, and pinning it would make it unevictable for nothing.
static bool photo_cache_contains(const char *path)
{
    bool found = false;
    photo_cache_lock_take();
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i)
        if (photo_cache[i].image.pixels && !strcmp(photo_cache[i].path, path)) {
            found = true;
            break;
        }
    photo_cache_lock_give();
    return found;
}

// Takes ownership of *image on success; returns NULL if there is no room.
// `pin` is false for the prefetched frame: it has to stay evictable, otherwise
// six unwatched neighbours would lock the whole cache.
static photo_cache_t *photo_cache_insert(const char *path, media_image_t *image, bool pin)
{
    photo_cache_lock_take();
    int slot = -1;
    for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i)
        if (!photo_cache[i].image.pixels) { slot = i; break; }
    if (slot < 0) {
        photo_cache_evict_one();
        for (int i = 0; i < PHOTO_CACHE_SLOTS; ++i)
            if (!photo_cache[i].image.pixels) { slot = i; break; }
    }
    while (slot >= 0 &&
           photo_cache_bytes() + image->descriptor.data_size > PHOTO_CACHE_LIMIT) {
        size_t before = photo_cache_bytes();
        photo_cache_evict_one();
        if (photo_cache_bytes() == before) break;   // only pinned entries left
    }
    if (slot < 0) {
        photo_cache_lock_give();
        return NULL;
    }
    photo_cache_t *entry = &photo_cache[slot];
    entry->image = *image;
    memset(image, 0, sizeof(*image));
    snprintf(entry->path, sizeof(entry->path), "%s", path);
    entry->used = ++photo_cache_clock;
    entry->pinned = pin;
    photo_cache_lock_give();
    return entry;
}

// A card holding thousands of photos is exactly where paging felt slow: the
// next file was never in the cache, so every swipe paid for a card read plus a
// JPEG decode before anything could be drawn. One low-priority worker decodes
// the neighbour while the current picture is being looked at, which turns that
// swipe into a cache hit. Same task/notify shape as the detail decoder below.
static TaskHandle_t photo_prefetch_handle;
static SemaphoreHandle_t photo_prefetch_lock;
static char photo_prefetch_path[PATH_LENGTH];
static volatile bool photo_prefetch_want;
static volatile uint32_t photo_prefetch_gen;
static atomic_uint photo_prefetch_done_gen;
static char photo_load_pending[PATH_LENGTH];
static uint32_t photo_load_gen;
static lv_obj_t *photo_error_label;
static int photo_error_next_index = -1;
static int64_t photo_error_until_us;
static unsigned photo_load_failures;

static void photo_prefetch_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // A newer request may have replaced the target while the last decode
        // was running, so drain until there is nothing left to do.
        for (;;) {
            char path[PATH_LENGTH];
            uint32_t gen;
            xSemaphoreTake(photo_prefetch_lock, portMAX_DELAY);
            if (!photo_prefetch_want) {
                xSemaphoreGive(photo_prefetch_lock);
                break;
            }
            photo_prefetch_want = false;
            snprintf(path, sizeof(path), "%s", photo_prefetch_path);
            gen = photo_prefetch_gen;
            xSemaphoreGive(photo_prefetch_lock);
            if (!path[0] || photo_cache_contains(path)) {
                if (path[0] && gen == photo_prefetch_gen) atomic_store(&photo_prefetch_done_gen, gen);
                continue;
            }
            media_image_t image;
            memset(&image, 0, sizeof(image));
            esp_err_t result = media_image_load(path, &image);
            if (result != ESP_OK) {
                if (gen == photo_prefetch_gen) atomic_store(&photo_prefetch_done_gen, gen);
                continue;
            }
            if (gen != photo_prefetch_gen) {
                // The viewer moved on; keep the PSRAM for whatever it shows now.
                media_image_free(&image);
                continue;
            }
            bool inserted = photo_cache_insert(path, &image, false) != NULL;
            if (!inserted) media_image_free(&image);
            else {
                const char *slash = strrchr(path, '/');
                ESP_LOGI(TAG, "photo prefetched %s", slash ? slash + 1 : path);
            }
            if (gen == photo_prefetch_gen) atomic_store(&photo_prefetch_done_gen, gen);
        }
    }
}

// Drop whatever the worker is holding. A decode that already finished for the
// old target is discarded by the generation check above.
static void photo_prefetch_forget(void)
{
    ++photo_prefetch_gen;
    photo_load_pending[0] = 0;
    photo_error_label = NULL;
    photo_error_next_index = -1;
    photo_error_until_us = 0;
    photo_load_failures = 0;
    if (!photo_prefetch_lock) return;
    xSemaphoreTake(photo_prefetch_lock, portMAX_DELAY);
    photo_prefetch_want = false;
    photo_prefetch_path[0] = 0;
    xSemaphoreGive(photo_prefetch_lock);
}

static void photo_prefetch_start(const char *path)
{
    if (!path || !path[0]) return;
    if (!photo_prefetch_lock) photo_prefetch_lock = xSemaphoreCreateMutex();
    if (!photo_prefetch_lock) return;
    if (!photo_prefetch_handle &&
        xTaskCreatePinnedToCore(photo_prefetch_task, "photo_prefetch", 6144, NULL, 1,
                                &photo_prefetch_handle, 1) != pdPASS) {
        photo_prefetch_handle = NULL;
        return;
    }
    xSemaphoreTake(photo_prefetch_lock, portMAX_DELAY);
    // Asking again for the picture that is already queued or being decoded must
    // not bump the generation: the worker would then discard a nearly finished
    // decode and the viewer would re-decode the very same file on the UI thread,
    // which is exactly the stall the prefetch exists to avoid.
    if (photo_prefetch_path[0] && strcmp(photo_prefetch_path, path) == 0) {
        xSemaphoreGive(photo_prefetch_lock);
        return;
    }
    snprintf(photo_prefetch_path, sizeof(photo_prefetch_path), "%s", path);
    ++photo_prefetch_gen;
    photo_prefetch_want = true;
    xSemaphoreGive(photo_prefetch_lock);
    xTaskNotifyGive(photo_prefetch_handle);
}

static void create_overlay(const char *title)
{
    atomic_store(&music_timing, false);
    if (audio_ready) audio_player_stop();
    if (overlay) lv_obj_delete(overlay);
    photo_error_label = NULL;
    photo_error_next_index = -1;
    photo_error_until_us = 0;
    // No prefetch reset here: the swap that is about to draw this picture has
    // already asked for it, and cancelling in the middle of the fade-out threw
    // that decode away. Leaving the viewer (`close_media`) or switching to a
    // clip / track drops it instead.
    // Any pending picture transition dies with the old overlay.
    photo_image = NULL;
    photo_swapping = false;
    photo_swap_target = -1;
    photo_swap_effect = PHOTO_EFFECT_CUT;
    photo_zoom = 1.0f;
    photo_zoom_badge = NULL;
    photo_zoom_until = 0;
    photo_double_pending = false;
    photo_last_press_us = 0;
    anim_menu = NULL;
    anim_toast_forget();   // both are children of that overlay
    media_leaving = false;
    delete_dialog = NULL;
    // The outgoing screen is gone, so its decoded pixels may now be evicted.
    photo_cache_unpin_all();
    lv_image_cache_drop(NULL);
    clear_video(false);
    photo_release();
    clear_music_ui();
    play_label = NULL;
    photo_controls = photo_pause_label = NULL;
    photo_top = photo_bottom = NULL;
    overlay = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, 480, 480);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x10151e), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(overlay, lv_color_hex(0xf0f3f8), 0);
    lv_obj_set_style_text_font(overlay, &ui_font_16, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (title) {
        lv_obj_t *heading = make_label(overlay, title, 24, 280);
        lv_obj_set_style_text_font(heading, &ui_font_24, 0);
    }
}

// Remember where the current track was left so reopening the player continues
// from there. The whole path is stored, and a missing file simply falls back to
// the normal entry behaviour.
static void music_resume_save(void)
{
    if (current_kind != MEDIA_MUSIC || !files || (unsigned)selected >= file_count ||
        is_recording(files[selected].path)) return;
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READWRITE, &handle) != ESP_OK) return;
    uint32_t position = (uint32_t)(atomic_load(&music_elapsed_us) / 1000);
    if (nvs_set_str(handle, "resume_track", files[selected].path) == ESP_OK &&
        nvs_set_u32(handle, "resume_pos", position) == ESP_OK)
        nvs_commit(handle);
    nvs_close(handle);
    ESP_LOGD(TAG, "resume save %s pos=%u", files[selected].path, (unsigned)position);
}

static int music_resume_load(uint32_t *position)
{
    nvs_handle_t handle;
    if (!files) return -1;
    esp_err_t opened = nvs_open("media", NVS_READONLY, &handle);
    if (opened != ESP_OK) {
        ESP_LOGW(TAG, "resume: nvs_open %s", esp_err_to_name(opened));
        return -1;
    }
    char path[PATH_LENGTH];
    size_t size = sizeof(path);
    uint32_t saved = 0;
    esp_err_t err = nvs_get_str(handle, "resume_track", path, &size);
    if (err == ESP_OK) nvs_get_u32(handle, "resume_pos", &saved);
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "resume: no entry (%s)", esp_err_to_name(err));
        return -1;
    }
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == MEDIA_MUSIC && !is_recording(files[i].path) &&
            strcmp(files[i].path, path) == 0) {
            if (position) *position = saved;
            return (int)i;
        }
    ESP_LOGW(TAG, "resume: %s not in library (count=%u)", path, file_count);
    return -1;
}

// The file manager may delete or rename the track that is stored in NVS.
// Flash writes stay on the main loop (see the weather cache), so callers only
// post a request here and resume_path_apply() performs it in media_ui_poll().
static char resume_old_path[PATH_LENGTH];
static char resume_new_path[PATH_LENGTH];
static volatile bool resume_path_pending;

void media_ui_resume_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !*old_path) return;
    snprintf(resume_old_path, sizeof(resume_old_path), "%s", old_path);
    if (new_path && *new_path) snprintf(resume_new_path, sizeof(resume_new_path), "%s", new_path);
    else resume_new_path[0] = 0;
    resume_path_pending = true;
}

static void resume_path_apply(void)
{
    if (!resume_path_pending) return;
    resume_path_pending = false;
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READWRITE, &handle) != ESP_OK) return;
    char current[PATH_LENGTH];
    size_t size = sizeof(current);
    if (nvs_get_str(handle, "resume_track", current, &size) == ESP_OK &&
        !strcmp(current, resume_old_path)) {
        if (resume_new_path[0]) {
            nvs_set_str(handle, "resume_track", resume_new_path);
            ESP_LOGI(TAG, "resume path renamed to %s", resume_new_path);
        } else {
            nvs_erase_key(handle, "resume_track");
            nvs_erase_key(handle, "resume_pos");
            ESP_LOGI(TAG, "resume cleared for deleted track");
        }
        nvs_commit(handle);
    }
    nvs_close(handle);
}

static void close_media(bool deferred)
{
    music_resume_save();
    atomic_store(&music_timing, false);
    auto_play=false;
    if (audio_ready) audio_player_stop();
    anim_menu = NULL;
    anim_toast_forget();
    if (overlay) lv_obj_delete(overlay);
    overlay = play_label = NULL;
    media_leaving = false;
    pending_kind = 0;
    delete_dialog = NULL;
    lv_image_cache_drop(NULL);
    clear_video(deferred);
    photo_release();
    // The zoom viewport is 460 KB that only an enlarged photo ever needs, and it
    // had no release path at all: once a photo was zoomed it stayed resident for
    // the rest of the session, starving the video pipeline of PSRAM.
    photo_view_detach();
    if (photo_view_pixels) {
        heap_caps_free(photo_view_pixels);
        photo_view_pixels = NULL;
        photo_view_dsc.data = NULL;
    }
    photo_prefetch_forget();   // nothing on screen is left to prefetch for
    photo_cache_clear();   // leaving the player returns the PSRAM to the system
    clear_music_ui();
    photo_controls = photo_pause_label = NULL;
    photo_top = photo_bottom = NULL;
    photo_zoom = 1.0f;
    photo_zoom_badge = NULL;
    photo_zoom_until = 0;
    photo_double_pending = false;
    photo_last_press_us = 0;
    // The enlarged copy is several megabytes and belongs to the picture that is
    // being left behind.
    photo_detail_drop();
    photo_path[0] = 0;
    photo_fit_w = photo_fit_h = 0;
    grid_destroy();
    return_to_grid = false;
    music_view = VIEW_COVER;   // next visit starts on the cover again
}

void media_ui_close(void) { close_media(false); }

bool media_ui_screen_off(void)
{
    if (grid) {
        grid_destroy();
        return false;
    }
    if (overlay && current_kind == MEDIA_MUSIC && !media_leaving) {
        if (delete_dialog) lv_obj_delete(delete_dialog);
        delete_dialog = NULL;
        return true;
    }
    close_media(true);
    return false;
}

void media_ui_cancel_pending(void) { pending_kind = 0; }

bool media_ui_prepare_assistant(void)
{
    if (!audio_mutex || !codec) return false;
    media_ui_close();
    if (audio_ready) {
        if (audio_player_delete() != ESP_OK) return false;
        audio_ready = false;
    }
    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    if (codec_open) {
        esp_codec_dev_close(codec);
        codec_open = false;
    }
    xSemaphoreGive(audio_mutex);
    return true;
}

static void video_show_still(void);
static void video_show_controls(void);

static void finish_exit(lv_anim_t *animation)
{
    bool panel_fade = current_kind == MEDIA_PHOTO || current_kind == MEDIA_VIDEO;
    int kind = current_kind;
    bool back_to_grid = return_to_grid;
    // A track picked from the grid becomes the player the grid now returns to.
    // Snapshot it before close_media() tears the state down.
    if (back_to_grid) grid_remember_current();
    close_media(true);
    if (back_to_grid) {
        grid_open(kind);
        return;
    }
    if (panel_fade) ui_transition_panel_in(lv_screen_active(), NULL);
    else ui_transition_in(lv_screen_active());
}

static void back_clicked(lv_event_t *event)
{
    if (media_leaving) return;
    photo_error_next_index = -1;
    photo_error_until_us = 0;
    if (photo_load_pending[0]) photo_prefetch_forget();
    media_leaving = true;
    if (video_active) {
        media_video_quiesce();
        video_show_still();
    }
    if (current_kind == MEDIA_PHOTO || current_kind == MEDIA_VIDEO)
        ui_transition_panel_out(overlay, finish_exit);
    else ui_transition_out(overlay, finish_exit);
}

static void show_photo(int index);
static void show_music(int index);
static void show_video(int index);
static bool video_hud_visible(void);
static void video_jump(uint32_t frame, bool paused);
static void video_seek_step(int step);
static void video_frame_step(int step);
static void video_level_swipe(lv_indev_t *input, int direction);
static void anim_toast_show(const char *text);

static const char *media_title(int kind)
{
    return kind == MEDIA_PHOTO ? "相册" : kind == MEDIA_MUSIC ? "音乐" : "视频";
}

static void show_library_message(int kind, const char *message)
{
    create_overlay(media_title(kind));
    lv_obj_set_ext_click_area(make_button(overlay, "首页", 28, 18, 80, back_clicked, 0), 12);
    make_label(overlay, message, 190, 400);
}

// ---------------------------------------------------------------------------
// Nine-cell thumbnail browser
// ---------------------------------------------------------------------------
enum { GRID_PAGE = 9, GRID_CELL = 132, GRID_GAP = 10, GRID_X = 32, GRID_Y = 62 };

static lv_obj_t *grid_counter, *grid_hint;
static lv_obj_t *grid_slot[GRID_PAGE], *grid_slot_icon[GRID_PAGE], *grid_slot_image[GRID_PAGE];
static lv_image_dsc_t grid_image[GRID_PAGE];
static uint16_t *grid_pixels[GRID_PAGE];
static int grid_items[GRID_PAGE];
static int grid_kind;
static unsigned grid_page_no;
static int grid_next_slot;
static uint32_t grid_generation;
static atomic_bool thumb_worker_busy;
static atomic_bool grid_thumb_done;
typedef struct {
    char path[PATH_LENGTH];
    uint32_t bytes, generation;
    int kind, index, slot;
} thumb_work_t;
static thumb_work_t thumb_work;
static thumb_work_t grid_thumb_result;
static bool grid_thumb_result_ok;
static int grid_pending_action, grid_pending_index;

// The browser can be narrowed to one folder of the card, so a card holding
// pictures/1, pictures/2 and videos can be browsed one folder at a time.
// `grid_dir` is a path prefix without the trailing slash ("" = whole card);
// the folder list is rebuilt from the index every time the grid opens, so it
// follows renames, deletions and freshly copied files.
#define GRID_FOLDER_LIMIT 32
#define GRID_FOLDER_CHARS 128
typedef struct {
    char path[GRID_FOLDER_CHARS];   // /sdcard/pictures/1
    char label[GRID_FOLDER_CHARS];  // pictures/1
    unsigned count;
} grid_folder_t;
static grid_folder_t grid_folders[GRID_FOLDER_LIMIT];
static unsigned grid_folder_count;
// One filter per kind: narrowing the photo grid to pictures/1 must not carry
// over to the video grid, where that folder holds nothing and the browser
// would come up empty.
static char grid_dirs[MEDIA_MUSIC + 1][GRID_FOLDER_CHARS];
#define grid_dir (grid_dirs[grid_kind])
static lv_obj_t *grid_folder_label, *grid_folder_menu;

static bool grid_in_dir(const char *path)
{
    size_t length = strlen(grid_dir);
    if (!length) return true;
    if (strncmp(path, grid_dir, length)) return false;
    return path[length] == '/' || path[length] == '\0';
}

static unsigned grid_count(void)
{
    unsigned count = 0;
    if (!files) return 0;
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == grid_kind && grid_in_dir(files[i].path)) ++count;
    return count;
}

static unsigned grid_pages(void)
{
    return (grid_count() + GRID_PAGE - 1) / GRID_PAGE;
}

static void grid_destroy(void)
{
    ++grid_generation;
    if (grid) lv_obj_delete(grid);
    grid = grid_counter = grid_hint = NULL;
    grid_folder_label = grid_folder_menu = NULL;
    for (unsigned i = 0; i < GRID_PAGE; ++i) {
        grid_slot[i] = grid_slot_icon[i] = grid_slot_image[i] = NULL;
        grid_items[i] = -1;
        if (grid_pixels[i]) { heap_caps_free(grid_pixels[i]); grid_pixels[i] = NULL; }
        memset(&grid_image[i], 0, sizeof(grid_image[i]));
    }
    grid_next_slot = GRID_PAGE;
}

// ---------------------------------------------------------------------------
// Thumbnail cache
//
// Decoding nine images - or nine video first frames - takes well over a second,
// and the result never changes for a given file. Each 132x132 RGB565 tile is
// therefore written to the card under /.thumbs and read straight back on the
// next visit, which turns that second into a few hundred milliseconds.
// ---------------------------------------------------------------------------
#define THUMB_DIR "/sdcard/.thumbs"
#define THUMB_MAGIC 0x544d4231u
// Bump this whenever the decoder changes what a tile looks like. Tiles are
// keyed by path and source size only, so without a version a card that has been
// through an older build keeps serving its old (and possibly wrong) pictures.
#define THUMB_VERSION 4
#define THUMB_LIMIT 320  // ~11 MB of cache before the oldest tiles are dropped
#define THUMB_PRUNE 64

typedef struct {
    uint32_t magic;
    uint32_t bytes;   // source size, so a replaced file invalidates its tile
    uint16_t cell;
    uint16_t version;
    uint32_t reserved[2];
} thumb_header_t;

static unsigned grid_cache_hits, grid_cache_miss;
static bool thumb_pruned;

static void thumb_path(const char *path, uint32_t bytes, char *out, size_t size)
{
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) hash = (hash ^ *p) * 16777619u;
    snprintf(out, size, THUMB_DIR "/%08x%08x.tmb", (unsigned)hash, (unsigned)bytes);
}

static bool thumb_load(const char *path, uint32_t bytes, uint16_t *dst)
{
    char file[64];
    thumb_path(path, bytes, file, sizeof(file));
    FILE *fp = fopen(file, "rb");
    if (!fp) return false;
    thumb_header_t head;
    bool ok = fread(&head, sizeof(head), 1, fp) == 1 && head.magic == THUMB_MAGIC &&
              head.version == THUMB_VERSION && head.cell == GRID_CELL && head.bytes == bytes &&
              fread(dst, GRID_CELL * GRID_CELL * sizeof(uint16_t), 1, fp) == 1;
    fclose(fp);
    return ok;
}

static void thumb_save(const char *path, uint32_t bytes, const uint16_t *src)
{
    char file[64];
    thumb_path(path, bytes, file, sizeof(file));
    FILE *fp = fopen(file, "wb");
    if (!fp) {
        // The directory appears on first use; a card that was pulled or mounted
        // read-only simply skips caching.
        mkdir(THUMB_DIR, 0777);
        fp = fopen(file, "wb");
        if (!fp) return;
    }
    thumb_header_t head = {.magic = THUMB_MAGIC, .bytes = bytes, .cell = GRID_CELL,
                           .version = THUMB_VERSION};
    bool ok = fwrite(&head, sizeof(head), 1, fp) == 1 &&
              fwrite(src, GRID_CELL * GRID_CELL * sizeof(uint16_t), 1, fp) == 1;
    if (fclose(fp) != 0) ok = false;
    if (!ok) remove(file);
}

typedef struct {
    char name[32];
    time_t stamp;
} thumb_entry_t;

static int thumb_age_cmp(const void *a, const void *b)
{
    const thumb_entry_t *x = a, *y = b;
    if (x->stamp != y->stamp) return x->stamp < y->stamp ? -1 : 1;
    return strcmp(x->name, y->name);
}

static unsigned thumb_count(void)
{
    DIR *dir = opendir(THUMB_DIR);
    if (!dir) return 0;
    unsigned count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) if (entry->d_name[0] != '.') ++count;
    closedir(dir);
    return count;
}

// A tile is ~35 KB, so a big library would quietly grow the folder forever.
// Once there are too many, drop the least recently written ones.
static void thumb_prune(void)
{
    unsigned count = thumb_count();
    if (count <= THUMB_LIMIT) return;
    DIR *dir = opendir(THUMB_DIR);
    if (!dir) return;
    thumb_entry_t *list = heap_caps_malloc(sizeof(thumb_entry_t) * count, MALLOC_CAP_SPIRAM);
    if (!list) { closedir(dir); return; }
    unsigned used = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) && used < count) {
        if (entry->d_name[0] == '.') continue;
        char file[sizeof(THUMB_DIR) + 260];
        snprintf(file, sizeof(file), THUMB_DIR "/%s", entry->d_name);
        struct stat info;
        if (stat(file, &info)) continue;
        strlcpy(list[used].name, entry->d_name, sizeof(list[used].name));
        list[used].stamp = info.st_mtime;
        ++used;
    }
    closedir(dir);
    qsort(list, used, sizeof(list[used]), thumb_age_cmp);
    unsigned drop = used > THUMB_PRUNE ? THUMB_PRUNE : used;
    for (unsigned i = 0; i < drop; ++i) {
        char file[sizeof(THUMB_DIR) + 260];
        snprintf(file, sizeof(file), THUMB_DIR "/%s", list[i].name);
        remove(file);
    }
    heap_caps_free(list);
    ESP_LOGI(TAG, "thumb cache pruned %u of %u tiles", drop, used);
}

// Nearest-neighbour fit into a square tile, letterboxed like the full-screen view.
static void grid_blit(uint16_t *dst, const uint16_t *src, unsigned sw, unsigned sh)
{
    memset(dst, 0, GRID_CELL * GRID_CELL * sizeof(uint16_t));
    if (!sw || !sh) return;
    unsigned scale = sw > sh ? GRID_CELL * 256 / sw : GRID_CELL * 256 / sh;
    unsigned dw = sw * scale / 256, dh = sh * scale / 256;
    if (!dw) dw = 1;
    if (!dh) dh = 1;
    unsigned ox = (GRID_CELL - dw) / 2, oy = (GRID_CELL - dh) / 2;
    for (unsigned y = 0; y < dh; ++y) {
        const uint16_t *row = src + (uint64_t)(y * sh / dh) * sw;
        uint16_t *out = dst + (oy + y) * GRID_CELL + ox;
        for (unsigned x = 0; x < dw; ++x) out[x] = row[x * sw / dw];
    }
}

static bool grid_photo_thumb(const char *path, uint16_t *dst)
{
    media_image_t image;
    if (media_image_load(path, &image) != ESP_OK) return false;
    bool ok = false;
    const lv_image_header_t *header = &image.descriptor.header;
    if (header->cf == LV_COLOR_FORMAT_RGB565) {
        grid_blit(dst, (const uint16_t *)image.pixels, header->w, header->h);
        ok = true;
    } else if (header->cf == LV_COLOR_FORMAT_ARGB8888) {
        unsigned w = header->w, h = header->h;
        uint16_t *rgb = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
        if (rgb) {
            const uint8_t *source = image.pixels;
            for (unsigned i = 0; i < w * h; ++i) {
                uint8_t b = source[i * 4], g = source[i * 4 + 1], r = source[i * 4 + 2];
                rgb[i] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
            }
            grid_blit(dst, rgb, w, h);
            free(rgb);
            ok = true;
        }
    }
    media_image_free(&image);
    return ok;
}

static esp_err_t grid_audio_config(uint32_t rate) { return ESP_OK; }
static esp_err_t grid_audio_write(const void *data, size_t bytes) { return ESP_OK; }
static void grid_audio_mute(bool mute) {}

static bool grid_video_thumb(const char *path, uint16_t *dst)
{
    // The first decoded frame is the cheapest still available for an AVI.
    media_video_audio_t audio = {.configure = grid_audio_config, .write = grid_audio_write,
                                 .mute = grid_audio_mute};
    media_video_info_t info;
    if (media_video_open(path, audio, &info) != ESP_OK) return false;
    bool ok = false;
    int64_t deadline = esp_timer_get_time() + 2500000;
    while (esp_timer_get_time() < deadline) {
        media_video_frame_t *frame = media_video_peek();
        if (frame) {
            media_video_prepare_image(frame);
            grid_blit(dst, (const uint16_t *)frame->image.data, frame->image.header.w,
                      frame->image.header.h);
            ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    media_video_stop();
    return ok;
}

// Indexed paths are already capped at INDEX_PATH_LENGTH. A 512-byte scratch
// path here made a large card's batch list exceed the board's 8 MB PSRAM.
typedef struct { char path[INDEX_PATH_LENGTH]; uint32_t bytes; int kind; } thumb_batch_item_t;
static atomic_uint thumb_batch_done, thumb_batch_total;
static atomic_uint thumb_batch_processed;
static atomic_bool thumb_batch_running, thumb_batch_paused, thumb_batch_cancel, thumb_batch_scanning;
static lv_obj_t *thumb_tool, *thumb_tool_status, *thumb_tool_counts, *thumb_tool_progress, *thumb_tool_pause_label;
static bool thumb_tool_closing, thumb_batch_waiting_index, thumb_batch_started;
static const char *thumb_batch_error;
#define THUMB_BATCH_STATE "/sdcard/.thumb_batch_state"
#define THUMB_BATCH_MAGIC 0x54425331u
typedef struct {
    uint32_t magic, version;
    uint64_t signature;
    uint32_t total, cursor, generated;
} thumb_batch_state_t;
static uint64_t thumb_batch_signature_value;

static uint64_t thumb_batch_signature(void)
{
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned i = 0; i < file_count; ++i) {
        if (files[i].kind != MEDIA_PHOTO && files[i].kind != MEDIA_VIDEO) continue;
        for (const unsigned char *p = (const unsigned char *)files[i].path; *p; ++p)
            hash = (hash ^ *p) * 1099511628211ULL;
        hash = (hash ^ files[i].bytes) * 1099511628211ULL;
        hash = (hash ^ files[i].kind) * 1099511628211ULL;
    }
    return hash;
}

static bool thumb_batch_state_read(thumb_batch_state_t *state)
{
    FILE *fp = fopen(THUMB_BATCH_STATE, "rb");
    if (!fp) return false;
    bool ok = fread(state, sizeof(*state), 1, fp) == 1;
    fclose(fp);
    return ok && state->magic == THUMB_BATCH_MAGIC && state->version == THUMB_VERSION &&
           state->signature == thumb_batch_signature() && state->cursor <= state->total &&
           state->generated <= state->cursor;
}

static void thumb_batch_state_write(const thumb_batch_item_t *items, bool write_items)
{
    thumb_batch_state_t state = {
        .magic = THUMB_BATCH_MAGIC, .version = THUMB_VERSION,
        .signature = thumb_batch_signature_value,
        .total = atomic_load(&thumb_batch_total),
        .cursor = atomic_load(&thumb_batch_processed),
        .generated = atomic_load(&thumb_batch_done),
    };
    FILE *fp = fopen(THUMB_BATCH_STATE, write_items ? "wb" : "r+b");
    if (!fp) return;
    bool ok = fwrite(&state, sizeof(state), 1, fp) == 1;
    if (write_items && state.total)
        ok = ok && fwrite(items, sizeof(*items), state.total, fp) == state.total;
    if (fclose(fp) != 0) ok = false;
    if (!ok && write_items) remove(THUMB_BATCH_STATE);
}

static void thumb_batch_task(void *arg)
{
    thumb_batch_item_t *items = arg;
    unsigned missing = atomic_load(&thumb_batch_total);
    bool state_ready = !atomic_load(&thumb_batch_scanning);
    uint16_t *pixels = heap_caps_malloc(GRID_CELL * GRID_CELL * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (atomic_load(&thumb_batch_scanning)) {
        unsigned source_count = missing;
        missing = 0;
        for (unsigned i = 0; i < source_count && !atomic_load(&thumb_batch_cancel); ++i) {
            while (atomic_load(&thumb_batch_paused) && !atomic_load(&thumb_batch_cancel))
                vTaskDelay(pdMS_TO_TICKS(100));
            if (atomic_load(&thumb_batch_cancel)) break;
            bool cached = pixels && thumb_load(items[i].path, items[i].bytes, pixels);
            if (!cached) items[missing++] = items[i];
            atomic_store(&thumb_batch_processed, i + 1);
        }
        atomic_store(&thumb_batch_total, missing);
        atomic_store(&thumb_batch_processed, 0);
        atomic_store(&thumb_batch_scanning, false);
        if (!atomic_load(&thumb_batch_cancel)) {
            thumb_batch_state_write(items, true);
            state_ready = true;
        }
    }
    for (unsigned i = atomic_load(&thumb_batch_processed); i < missing && !atomic_load(&thumb_batch_cancel); ++i) {
        while (atomic_load(&thumb_batch_paused) && !atomic_load(&thumb_batch_cancel))
            vTaskDelay(pdMS_TO_TICKS(100));
        if (atomic_load(&thumb_batch_cancel)) break;
        bool ok = pixels && (items[i].kind == MEDIA_PHOTO ? grid_photo_thumb(items[i].path, pixels)
                                                          : grid_video_thumb(items[i].path, pixels));
        if (ok) {
            thumb_save(items[i].path, items[i].bytes, pixels);
            atomic_fetch_add(&thumb_batch_done, 1);
        }
        atomic_store(&thumb_batch_processed, i + 1);
        if (state_ready && (i & 63u) == 63u) thumb_batch_state_write(items, false);
    }
    if (state_ready) thumb_batch_state_write(items, false);
    if (pixels) heap_caps_free(pixels);
    heap_caps_free(items);
    atomic_store(&thumb_batch_running, false);
    vTaskDelete(NULL);
}

static bool thumb_batch_start(void)
{
    if (!sd_ready) { thumb_batch_error = "存储卡不可用"; return false; }
    if (atomic_load(&thumb_batch_running) || atomic_load(&thumb_worker_busy) ||
        media_ui_playback_active()) { thumb_batch_error = "媒体任务正在使用存储卡"; return false; }
    thumb_batch_error = NULL;
    if (atomic_load(&scan_state) != 0) {
        thumb_batch_waiting_index = true;
        thumb_batch_started = true;
        if (thumb_tool_status) lv_label_set_text(thumb_tool_status, "正在扫描媒体文件，扫描完成后开始统计…");
        if (thumb_tool_counts) lv_label_set_text(thumb_tool_counts, "待生成总数：等待扫描    已生成数量：0");
        return true;
    }
    thumb_batch_signature_value = thumb_batch_signature();
    thumb_batch_state_t saved;
    if (thumb_batch_state_read(&saved)) {
        atomic_store(&thumb_batch_total, saved.total);
        atomic_store(&thumb_batch_processed, saved.cursor);
        atomic_store(&thumb_batch_done, saved.generated);
        atomic_store(&thumb_batch_scanning, false);
        thumb_batch_started = true;
        if (saved.cursor == saved.total) return true;
        thumb_batch_item_t *resume = heap_caps_malloc(saved.total * sizeof(*resume), MALLOC_CAP_SPIRAM);
        if (!resume) { thumb_batch_error = "内存不足，无法恢复缩略图任务"; return false; }
        FILE *fp = fopen(THUMB_BATCH_STATE, "rb");
        bool loaded = fp && fseek(fp, sizeof(saved), SEEK_SET) == 0 &&
                      fread(resume, sizeof(*resume), saved.total, fp) == saved.total;
        if (fp) fclose(fp);
        if (!loaded) {
            heap_caps_free(resume);
            remove(THUMB_BATCH_STATE);
            thumb_batch_error = "保存的缩略图任务损坏，请重新开始";
            return false;
        }
        atomic_store(&thumb_batch_paused, false);
        atomic_store(&thumb_batch_cancel, false);
        atomic_store(&thumb_batch_running, true);
        if (xTaskCreatePinnedToCore(thumb_batch_task, "thumb_batch", 8192, resume, 1, NULL, 0) == pdPASS)
            return true;
        atomic_store(&thumb_batch_running, false);
        heap_caps_free(resume);
        thumb_batch_error = "后台任务启动失败";
        return false;
    }
    unsigned total = 0;
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == MEDIA_PHOTO || files[i].kind == MEDIA_VIDEO) ++total;
    if (!total) { thumb_batch_error = "媒体索引中没有图片或视频"; return false; }
    thumb_batch_item_t *items = heap_caps_malloc(total * sizeof(*items), MALLOC_CAP_SPIRAM);
    if (!items) {
        ESP_LOGW(TAG, "thumbnail batch index alloc failed: files=%u bytes=%u free_psram=%u",
                 total, (unsigned)(total * sizeof(*items)),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        thumb_batch_error = "内存不足，缩略图任务无法启动";
        return false;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < file_count; ++i) {
        if (files[i].kind != MEDIA_PHOTO && files[i].kind != MEDIA_VIDEO) continue;
        snprintf(items[n].path, sizeof(items[n].path), "%s", files[i].path);
        items[n].bytes = files[i].bytes;
        items[n].kind = files[i].kind;
        ++n;
    }
    atomic_store(&thumb_batch_total, total);
    atomic_store(&thumb_batch_done, 0);
    atomic_store(&thumb_batch_processed, 0);
    atomic_store(&thumb_batch_scanning, true);
    atomic_store(&thumb_batch_paused, false);
    atomic_store(&thumb_batch_cancel, false);
    atomic_store(&thumb_batch_running, true);
    thumb_batch_started = true;
    if (xTaskCreatePinnedToCore(thumb_batch_task, "thumb_batch", 8192, items, 1, NULL, 0) != pdPASS) {
        atomic_store(&thumb_batch_running, false);
        atomic_store(&thumb_batch_scanning, false);
        heap_caps_free(items);
        thumb_batch_error = "后台任务启动失败";
        return false;
    }
    return true;
}

static void thumb_tool_update(void)
{
    if (!thumb_tool) return;
    unsigned total = atomic_load(&thumb_batch_total), done = atomic_load(&thumb_batch_done);
    unsigned processed = atomic_load(&thumb_batch_processed);
    bool scanning = atomic_load(&thumb_batch_scanning) || thumb_batch_waiting_index;
    if (total)
        lv_bar_set_value(thumb_tool_progress, (int)((uint64_t)processed * 100 / total), LV_ANIM_OFF);
    if (thumb_tool_counts) {
        if (thumb_batch_waiting_index) lv_label_set_text_fmt(thumb_tool_counts, "待生成总数：等待扫描    已生成数量：%u", done);
        else if (scanning) lv_label_set_text_fmt(thumb_tool_counts, "待生成总数：统计中    已生成数量：%u", done);
        else lv_label_set_text_fmt(thumb_tool_counts, "待生成总数：%u    已生成数量：%u", total, done);
    }
    if (thumb_tool_closing) {
        if (!atomic_load(&thumb_batch_running)) {
            lv_obj_delete(thumb_tool);
            thumb_tool = thumb_tool_status = thumb_tool_counts = thumb_tool_progress = thumb_tool_pause_label = NULL;
            thumb_tool_closing = false;
        } else lv_label_set_text(thumb_tool_status, "正在完成当前缩略图，然后退出…");
        return;
    }
    if (atomic_load(&thumb_batch_running)) {
        if (atomic_load(&thumb_batch_cancel)) lv_label_set_text(thumb_tool_status, "正在停止…");
        else if (thumb_batch_waiting_index) lv_label_set_text(thumb_tool_status, "正在扫描媒体文件…");
        else if (scanning) lv_label_set_text_fmt(thumb_tool_status, "统计缓存中 %u / %u", processed, total);
        else if (atomic_load(&thumb_batch_paused)) lv_label_set_text(thumb_tool_status, "已暂停");
        else lv_label_set_text(thumb_tool_status, "正在生成缩略图");
        if (thumb_tool_pause_label)
            lv_label_set_text(thumb_tool_pause_label, atomic_load(&thumb_batch_paused) ? "继续" : "暂停");
    } else if (thumb_batch_error) lv_label_set_text(thumb_tool_status, thumb_batch_error);
    else if (thumb_batch_waiting_index) lv_label_set_text(thumb_tool_status, "正在扫描媒体文件…");
    else if (thumb_batch_started && total == 0) lv_label_set_text(thumb_tool_status, "没有待生成的缩略图");
    else if (total && processed >= total) lv_label_set_text_fmt(thumb_tool_status, "生成完成，失败 %u 张", total - done);
    else if (thumb_batch_started && total) lv_label_set_text_fmt(thumb_tool_status, "已保存进度，点击开始继续（%u / %u）", processed, total);
    else lv_label_set_text(thumb_tool_status, "生成图片和视频缩略图，可随时暂停或退出");
}

static void thumb_tool_start_clicked(lv_event_t *event)
{
    thumb_batch_start();
}

static void thumb_tool_pause_clicked(lv_event_t *event)
{
    if (!atomic_load(&thumb_batch_running)) return;
    atomic_store(&thumb_batch_paused, !atomic_load(&thumb_batch_paused));
    thumb_tool_update();
}

static void thumb_tool_exit_clicked(lv_event_t *event)
{
    thumb_batch_waiting_index = false;
    if (atomic_load(&thumb_batch_running)) {
        thumb_tool_closing = true;
        atomic_store(&thumb_batch_cancel, true);
    } else {
        lv_obj_delete(thumb_tool);
        thumb_tool = thumb_tool_status = thumb_tool_counts = thumb_tool_progress = thumb_tool_pause_label = NULL;
    }
}

void media_ui_thumbnail_tool_open(void)
{
    if (thumb_tool) return;
    thumb_tool_closing = false;
    thumb_batch_waiting_index = false;
    thumb_batch_started = false;
    thumb_batch_error = NULL;
    thumb_batch_state_t saved;
    if (atomic_load(&scan_state) == 0 && thumb_batch_state_read(&saved)) {
        atomic_store(&thumb_batch_total, saved.total);
        atomic_store(&thumb_batch_processed, saved.cursor);
        atomic_store(&thumb_batch_done, saved.generated);
        atomic_store(&thumb_batch_scanning, false);
        thumb_batch_started = true;
    } else {
        atomic_store(&thumb_batch_total, 0);
        atomic_store(&thumb_batch_processed, 0);
        atomic_store(&thumb_batch_done, 0);
    }
    thumb_tool = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(thumb_tool);
    lv_obj_set_size(thumb_tool, 480, 480);
    lv_obj_set_style_bg_color(thumb_tool, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(thumb_tool, LV_OPA_COVER, 0);
    lv_obj_remove_flag(thumb_tool, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *title = make_label(thumb_tool, "缩略图生成", 36, 420);
    lv_obj_set_style_text_font(title, &ui_font_chat, 0);
    thumb_tool_status = make_label(thumb_tool, "生成图片和视频缩略图，可随时暂停或退出", 130, 420);
    lv_obj_set_style_text_font(thumb_tool_status, &ui_font_chat, 0);
    thumb_tool_counts = make_label(thumb_tool, "待生成总数：待统计    已生成数量：0", 172, 420);
    lv_obj_set_style_text_font(thumb_tool_counts, &ui_font_chat, 0);
    thumb_tool_progress = lv_bar_create(thumb_tool);
    lv_obj_set_pos(thumb_tool_progress, 50, 220);
    lv_obj_set_size(thumb_tool_progress, 380, 14);
    lv_bar_set_range(thumb_tool_progress, 0, 100);
    lv_bar_set_value(thumb_tool_progress, 0, LV_ANIM_OFF);
    lv_obj_t *start = make_button(thumb_tool, "开始", 42, 275, 118, thumb_tool_start_clicked, 0);
    lv_obj_set_style_text_font(start, &ui_font_chat, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(start, 0), &ui_font_chat, 0);
    lv_obj_t *pause = make_button(thumb_tool, "暂停", 181, 275, 118, thumb_tool_pause_clicked, 0);
    lv_obj_set_style_text_font(pause, &ui_font_chat, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(pause, 0), &ui_font_chat, 0);
    thumb_tool_pause_label = lv_obj_get_child(pause, 0);
    lv_obj_t *exit = make_button(thumb_tool, "退出", 320, 275, 118, thumb_tool_exit_clicked, 0);
    lv_obj_set_style_text_font(exit, &ui_font_chat, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(exit, 0), &ui_font_chat, 0);
    ui_transition_in(thumb_tool);
    thumb_tool_update();
}

bool media_ui_thumbnail_busy(void)
{
    return atomic_load(&thumb_batch_running) || thumb_batch_waiting_index;
}

static void grid_back(lv_event_t *event);
static void grid_page_step(lv_event_t *event);
static void grid_cell_clicked(lv_event_t *event);

static void grid_render(void)
{
    ++grid_generation;
    grid_cache_hits = grid_cache_miss = 0;
    for (unsigned i = 0; i < GRID_PAGE; ++i) {
        if (grid_slot[i]) lv_obj_delete(grid_slot[i]);
        grid_slot[i] = grid_slot_icon[i] = grid_slot_image[i] = NULL;
        grid_items[i] = -1;
        if (grid_pixels[i]) { heap_caps_free(grid_pixels[i]); grid_pixels[i] = NULL; }
        memset(&grid_image[i], 0, sizeof(grid_image[i]));
    }
    unsigned first = grid_page_no * GRID_PAGE, ordinal = 0, slot = 0;
    for (unsigned i = 0; i < file_count && slot < GRID_PAGE; ++i) {
        if (files[i].kind != grid_kind || !grid_in_dir(files[i].path)) continue;
        if (ordinal++ < first) continue;
        lv_obj_t *cell = make_layer(grid, GRID_X + (int)(slot % 3) * (GRID_CELL + GRID_GAP),
                                    GRID_Y + (int)(slot / 3) * (GRID_CELL + GRID_GAP),
                                    GRID_CELL, GRID_CELL, 0x182332, LV_OPA_COVER);
        lv_obj_set_style_radius(cell, 14, 0);
        lv_obj_set_style_clip_corner(cell, true, 0);
        lv_obj_set_style_border_width(cell, 1, 0);
        lv_obj_set_style_border_color(cell, lv_color_hex(0x28384d), 0);
        ui_input_attach(cell);
        lv_obj_add_event_cb(cell, grid_cell_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *icon = label_at(cell, grid_kind == MEDIA_PHOTO ? LV_SYMBOL_IMAGE : LV_SYMBOL_VIDEO,
                                  0, 0, &ui_font_28);
        lv_obj_set_style_text_color(icon, lv_color_hex(0x46566a), 0);
        lv_obj_center(icon);
        lv_obj_t *strip = make_layer(cell, 0, GRID_CELL - 28, GRID_CELL, 28, 0x0b1017, LV_OPA_80);
        lv_obj_remove_flag(strip, LV_OBJ_FLAG_CLICKABLE);
        char name[PATH_LENGTH];
        display_name(i, name, sizeof(name));
        lv_obj_t *text = label_at(strip, name, 6, 4, &ui_font_12);
        lv_obj_set_width(text, GRID_CELL - 12);
        style_filename(text, &ui_font_12);
        grid_slot[slot] = cell;
        grid_slot_icon[slot] = icon;
        grid_items[slot] = (int)i;
        ++slot;
    }
    grid_next_slot = 0;
    // The header shows the page number plus the folder currently being
    // browsed; the folder button sits between the title and the page counter.
    unsigned pages = grid_pages();
    if (!pages) pages = 1;
    if (grid_counter) {
        lv_label_set_text_fmt(grid_counter, "%u / %u", grid_page_no + 1, pages);
        lv_obj_align(grid_counter, LV_ALIGN_TOP_RIGHT, -112, 21);
    }
    if (!slot) {
        lv_obj_t *empty = label_at(grid, "暂无文件", 0, 0, &ui_font_20);
        lv_obj_set_style_text_color(empty, lv_color_hex(0x93a4ba), 0);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 40);
    }
    if (grid_hint) {
        if (grid_next_slot < GRID_PAGE) lv_obj_remove_flag(grid_hint, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(grid_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

static void grid_thumb_task(void *arg)
{
    (void)arg;
    thumb_work_t work = thumb_work;
    uint16_t *pixels = heap_caps_malloc(GRID_CELL * GRID_CELL * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    bool ok = pixels && thumb_load(work.path, work.bytes, pixels);
    if (!ok && pixels) {
        ok = work.kind == MEDIA_PHOTO ? grid_photo_thumb(work.path, pixels)
                                      : grid_video_thumb(work.path, pixels);
        if (ok) thumb_save(work.path, work.bytes, pixels);
    }
    if (pixels) heap_caps_free(pixels);
    grid_thumb_result = work;
    grid_thumb_result_ok = ok;
    atomic_store(&grid_thumb_done, true);
    atomic_store(&thumb_worker_busy, false);
    vTaskDelete(NULL);
}

static void grid_thumb_show_result(void)
{
    thumb_work_t result = grid_thumb_result;
    if (result.generation == grid_generation && grid && result.slot == grid_next_slot &&
        grid_items[result.slot] == result.index && result.index >= 0 &&
        (unsigned)result.index < file_count && grid_thumb_result_ok) {
        if (!grid_pixels[result.slot])
            grid_pixels[result.slot] = heap_caps_malloc(GRID_CELL * GRID_CELL * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (grid_pixels[result.slot] && thumb_load(result.path, result.bytes, grid_pixels[result.slot])) {
            ++grid_cache_hits;
            grid_image[result.slot] = (lv_image_dsc_t){
                .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                           .w = GRID_CELL, .h = GRID_CELL, .stride = GRID_CELL * 2},
                .data_size = GRID_CELL * GRID_CELL * sizeof(uint16_t),
                .data = (const uint8_t *)grid_pixels[result.slot]};
            if (!grid_slot_image[result.slot]) {
                grid_slot_image[result.slot] = lv_image_create(grid_slot[result.slot]);
                lv_obj_center(grid_slot_image[result.slot]);
            }
            lv_image_set_src(grid_slot_image[result.slot], &grid_image[result.slot]);
            if (grid_slot_icon[result.slot]) lv_obj_add_flag(grid_slot_icon[result.slot], LV_OBJ_FLAG_HIDDEN);
        } else ++grid_cache_miss;
    }
    if (result.generation == grid_generation && grid && result.slot == grid_next_slot) ++grid_next_slot;
    if (grid && grid_next_slot >= GRID_PAGE) {
        if (grid_hint) lv_obj_add_flag(grid_hint, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGI(TAG, "thumb page %u ready: %u cached, %u decoded", grid_page_no + 1,
                 grid_cache_hits, grid_cache_miss);
    }
}

static void grid_load_next(void)
{
    if (!grid) return;
    if (atomic_exchange(&grid_thumb_done, false)) grid_thumb_show_result();
    if (grid_pending_action) return;
    if (atomic_load(&thumb_worker_busy) || grid_next_slot < 0 || grid_next_slot >= GRID_PAGE) return;
    int slot = grid_next_slot;
    int index = grid_items[slot];
    if (index < 0 || (unsigned)index >= file_count) { grid_next_slot = GRID_PAGE; return; }
    thumb_work = (thumb_work_t){.bytes = files[index].bytes, .generation = grid_generation,
                                .kind = grid_kind, .index = index, .slot = slot};
    snprintf(thumb_work.path, sizeof(thumb_work.path), "%s", files[index].path);
    atomic_store(&thumb_worker_busy, true);
    atomic_store(&grid_thumb_done, false);
    if (xTaskCreatePinnedToCore(grid_thumb_task, "grid_thumb", 8192, NULL, 1, NULL, 0) != pdPASS) {
        atomic_store(&thumb_worker_busy, false);
        ++grid_next_slot;
    }
}

static void grid_gesture(lv_event_t *event)
{
    lv_indev_t *input = lv_indev_active();
    if (!input) return;
    lv_dir_t direction = lv_indev_get_gesture_dir(input);
    if (direction != LV_DIR_LEFT && direction != LV_DIR_RIGHT) return;
    lv_indev_wait_release(input);
    unsigned pages = grid_pages();
    int page = (int)grid_page_no + (direction == LV_DIR_LEFT ? 1 : -1);
    if (page < 0 || (unsigned)page >= pages) return;
    grid_page_no = page;
    grid_render();
}

// Drop the mount point so the picker reads like the card does, and give the
// root a name instead of an empty string.
static const char *grid_folder_text(const char *dir)
{
    if (!strcmp(dir, "/sdcard")) return "根目录";
    if (!strncmp(dir, "/sdcard/", 8)) return dir + 8;
    return dir;
}

static void grid_folder_refresh(void)
{
    if (!grid_folder_label) return;
    lv_label_set_text(grid_folder_label, grid_dir[0] ? grid_folder_text(grid_dir) : "全部文件");
    // Folder names come from the card, so they can be Chinese: the chat font
    // covers the whole CJK block, while ui_font_16 only has the glyphs that
    // appear in the source.
    lv_obj_set_style_text_font(grid_folder_label, &ui_font_chat, 0);
    lv_obj_set_width(grid_folder_label, 150);
    lv_obj_set_height(grid_folder_label, 22);
    lv_label_set_long_mode(grid_folder_label, LV_LABEL_LONG_DOT);
    lv_obj_center(grid_folder_label);
}

// Index paths are up to PATH_LENGTH bytes while the picker only needs the
// folder part, and -Wformat-truncation rejects a plain snprintf here.
static void copy_short(char *out, size_t size, const char *text)
{
    size_t length = strlen(text);
    if (length >= size) length = size - 1;
    memcpy(out, text, length);
    out[length] = '\0';
}

static void grid_folders_build(void)
{
    grid_folder_count = 0;
    if (files) for (unsigned i = 0; i < file_count; ++i) {
        if (files[i].kind != grid_kind) continue;
        char dir[GRID_FOLDER_CHARS];
        if (strlen(files[i].path) >= sizeof(dir)) continue;   // deeper than the picker shows
        copy_short(dir, sizeof(dir), files[i].path);
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) continue;
        *slash = '\0';
        unsigned slot = 0;
        while (slot < grid_folder_count && strcmp(grid_folders[slot].path, dir)) ++slot;
        if (slot < grid_folder_count) { ++grid_folders[slot].count; continue; }
        if (grid_folder_count >= GRID_FOLDER_LIMIT) continue;
        grid_folder_t *item = &grid_folders[grid_folder_count++];
        copy_short(item->path, sizeof(item->path), dir);
        copy_short(item->label, sizeof(item->label), grid_folder_text(dir));
        item->count = 1;
    }
    // Alphabetical, so the rows do not reshuffle with the scan order.
    for (unsigned i = 1; i < grid_folder_count; ++i) {
        grid_folder_t item = grid_folders[i];
        unsigned j = i;
        while (j && strcasecmp(grid_folders[j - 1].label, item.label) > 0) {
            grid_folders[j] = grid_folders[j - 1];
            --j;
        }
        grid_folders[j] = item;
    }
    if (!grid_dir[0]) return;
    for (unsigned i = 0; i < grid_folder_count; ++i)
        if (!strcmp(grid_folders[i].path, grid_dir)) return;
    grid_dir[0] = 0;   // that folder is gone; show the whole card again
}

#define GRID_MENU_W 380
#define GRID_MENU_H 408
#define GRID_ROW_H 46

static void grid_folder_menu_close(void)
{
    if (!grid_folder_menu) return;
    lv_obj_delete(grid_folder_menu);
    grid_folder_menu = NULL;
}

static void grid_folder_menu_dismiss(lv_event_t *event)
{
    (void)event;
    grid_folder_menu_close();
}

static void grid_folder_pick(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index == 0) grid_dir[0] = 0;
    else if ((unsigned)(index - 1) < grid_folder_count)
        copy_short(grid_dir, sizeof(grid_dir), grid_folders[index - 1].path);
    grid_folder_menu_close();
    grid_page_no = 0;
    grid_folder_refresh();
    grid_render();
    ESP_LOGI(TAG, "grid folder = %s", grid_dir[0] ? grid_dir : "(all folders)");
}

static void grid_folder_row(lv_obj_t *parent, int y, const char *text, unsigned count,
                            bool current, int index)
{
    lv_obj_t *row = lv_button_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_pos(row, 12, y);
    lv_obj_set_size(row, GRID_MENU_W - 24, GRID_ROW_H - 6);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(current ? 0x27455c : 0x1a2634), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x2f4260), LV_STATE_PRESSED);
    lv_obj_add_event_cb(row, grid_folder_pick, LV_EVENT_CLICKED, (void *)(intptr_t)index);
    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, text);
    lv_obj_set_style_text_font(name, &ui_font_chat, 0);
    lv_obj_set_style_text_color(name, lv_color_hex(current ? 0x9fe0ff : 0xcfdceb), 0);
    lv_obj_set_pos(name, 12, 10);
    lv_obj_set_width(name, GRID_MENU_W - 24 - 74);
    lv_obj_set_height(name, 24);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_t *number = lv_label_create(row);
    lv_label_set_text_fmt(number, "%u", count);
    lv_obj_set_style_text_font(number, &ui_font_16, 0);
    lv_obj_set_style_text_color(number, lv_color_hex(0x7f93a9), 0);
    lv_obj_align(number, LV_ALIGN_RIGHT_MID, -14, 0);
}

static void grid_folder_open(lv_event_t *event)
{
    (void)event;
    if (grid_folder_menu) { grid_folder_menu_close(); return; }
    if (!grid) return;
    grid_folders_build();
    lv_obj_t *mask = lv_obj_create(grid);
    lv_obj_remove_style_all(mask);
    lv_obj_set_pos(mask, 0, 0);
    lv_obj_set_size(mask, 480, 480);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x05080d), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_70, 0);
    lv_obj_remove_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(mask, grid_folder_menu_dismiss, LV_EVENT_CLICKED, NULL);
    grid_folder_menu = mask;

    lv_obj_t *panel = lv_obj_create(mask);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, GRID_MENU_W, GRID_MENU_H);
    lv_obj_center(panel);
    lv_obj_set_style_radius(panel, 20, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x121c29), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2a3d55), 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "选择文件夹");
    lv_obj_set_style_text_font(title, &ui_font_chat, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xedf3fa), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    lv_obj_t *body = lv_obj_create(panel);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, 46);
    lv_obj_set_size(body, GRID_MENU_W, GRID_MENU_H - 54);
    lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(body, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(body, lv_color_hex(0x3a4f68), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(body, LV_OPA_COVER, LV_PART_SCROLLBAR);

    int y = 0;
    grid_folder_row(body, y, "全部文件", media_ui_count(grid_kind), !grid_dir[0], 0);
    y += GRID_ROW_H;
    for (unsigned i = 0; i < grid_folder_count; ++i) {
        grid_folder_row(body, y, grid_folders[i].label, grid_folders[i].count,
                        grid_dir[0] && !strcmp(grid_folders[i].path, grid_dir), (int)i + 1);
        y += GRID_ROW_H;
    }
    ESP_LOGI(TAG, "grid folder menu: %u folders, current=%s",
             grid_folder_count, grid_dir[0] ? grid_dir : "(all folders)");
}

static void grid_open(int kind)
{
    grid_destroy();
    if (!files || !media_ui_count(kind)) {
        show_library_message(kind, !sd_ready || !files ? "存储卡不可用" :
                             "暂无对应文件，请将素材放入存储卡根目录");
        return;
    }
    grid_kind = kind;
    grid_page_no = 0;
    grid_folders_build();   // also drops a folder that no longer exists
    ESP_LOGI(TAG, "grid open kind=%d dir=%s files=%u folders=%u", kind,
             grid_dir[0] ? grid_dir : "(all folders)", grid_count(), grid_folder_count);
    grid = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, 480, 480);
    lv_obj_set_style_bg_color(grid, lv_color_hex(0x10151e), 0);
    lv_obj_set_style_bg_opa(grid, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(grid, lv_color_hex(0xf0f3f8), 0);
    lv_obj_set_style_text_font(grid, &ui_font_16, 0);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(grid, grid_gesture, LV_EVENT_GESTURE, NULL);
    lv_obj_set_ext_click_area(
        icon_button(grid, LV_SYMBOL_LEFT, 14, 10, 44, 0x252b33, 0xf0f3f8, grid_back, 0), 12);
    label_at(grid, media_title(kind), 70, 16, &ui_font_24);
    grid_counter = label_at(grid, "", 0, 0, &ui_font_16);
    lv_obj_align(grid_counter, LV_ALIGN_TOP_RIGHT, -112, 21);
    // Folder picker: tapping the pill lists every folder of this kind on the
    // card, so one folder can be browsed on its own.
    lv_obj_t *folder_button = lv_button_create(grid);
    lv_obj_remove_style_all(folder_button);
    lv_obj_set_pos(folder_button, 126, 12);
    lv_obj_set_size(folder_button, 172, 34);
    lv_obj_set_style_radius(folder_button, 10, 0);
    lv_obj_set_style_bg_color(folder_button, lv_color_hex(0x252b33), 0);
    lv_obj_set_style_bg_opa(folder_button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(folder_button, lv_color_hex(0x33404f), LV_STATE_PRESSED);
    ui_input_attach(folder_button);
    lv_obj_add_event_cb(folder_button, grid_folder_open, LV_EVENT_CLICKED, NULL);
    grid_folder_label = lv_label_create(folder_button);
    grid_folder_refresh();
    icon_button(grid, LV_SYMBOL_LEFT, 372, 12, 38, 0x252b33, 0xf0f3f8, grid_page_step, -1);
    icon_button(grid, LV_SYMBOL_RIGHT, 418, 12, 38, 0x252b33, 0xf0f3f8, grid_page_step, 1);
    grid_render();
    if (!thumb_pruned) {
        thumb_pruned = true;
        if (access(THUMB_BATCH_STATE, F_OK) != 0) thumb_prune();
    }
    ui_transition_in(grid);
}

// Hand over from the running player to the thumbnail browser. The player is
// torn down first so only one of the two ever owns the storage card.
static void grid_entry_clicked(lv_event_t *event){
    if (media_leaving || !overlay) return;
    int kind = current_kind;
    grid_remember_current();
    media_ui_close();
    grid_open(kind);
}

static void grid_back(lv_event_t *event)
{
    if (atomic_load(&thumb_worker_busy)) {
        grid_pending_action = 2;
        if (grid_hint) {
            lv_label_set_text(grid_hint, "正在完成当前缩略图…");
            lv_obj_remove_flag(grid_hint, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    int kind = grid_return_kind;
    int index = grid_return_index();
    grid_destroy();
    grid_return_path[0] = 0;
    if (index >= 0) {
        // Restore the player, not the home page. The next back press leaves the
        // media app normally instead of bouncing back into the grid.
        return_to_grid = false;
        auto_play = grid_return_auto_play;
        photo_paused = grid_return_photo_paused;
        music_resume_ms = 0;
        ESP_LOGI(TAG, "grid back -> %s %s", kind == MEDIA_PHOTO ? "photo" : "video",
                 file_name(index));
        if (kind == MEDIA_PHOTO) show_photo(index);
        else show_video(index);
        return;
    }
    // Remembered file was deleted or the card changed: keep the old fallback.
    ui_transition_in(lv_screen_active());
}

static void grid_page_step(lv_event_t *event)
{
    int direction = (int)(intptr_t)lv_event_get_user_data(event);
    int page = (int)grid_page_no + direction;
    if (page < 0 || (unsigned)page >= grid_pages()) return;
    grid_page_no = page;
    grid_render();
}

static void grid_cell_clicked(lv_event_t *event)
{
    int index = (intptr_t)lv_event_get_user_data(event);
    if (index < 0 || (unsigned)index >= file_count) return;
    if (atomic_load(&thumb_worker_busy)) {
        grid_pending_action = 1;
        grid_pending_index = index;
        if (grid_hint) {
            lv_label_set_text(grid_hint, "正在完成当前缩略图…");
            lv_obj_remove_flag(grid_hint, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    int kind = grid_kind;
    grid_destroy();
    return_to_grid = true;
    ESP_LOGI(TAG, "grid pick kind=%d index=%d %s", kind, index, file_name(index));
    if (kind == MEDIA_PHOTO) show_photo(index);
    else show_video(index);
}

static void grid_finish_pending_action(void)
{
    if (atomic_load(&thumb_worker_busy) || !grid_pending_action) return;
    int action = grid_pending_action;
    int index = grid_pending_index;
    grid_pending_action = 0;
    if (action == 1 && index >= 0 && (unsigned)index < file_count) {
        int kind = grid_kind;
        grid_destroy();
        return_to_grid = true;
        ESP_LOGI(TAG, "grid pick kind=%d index=%d %s", kind, index, file_name(index));
        if (kind == MEDIA_PHOTO) show_photo(index);
        else show_video(index);
    } else if (action == 2) {
        int kind = grid_return_kind;
        int back_index = grid_return_index();
        grid_destroy();
        grid_return_path[0] = 0;
        if (back_index >= 0) {
            return_to_grid = false;
            auto_play = grid_return_auto_play;
            photo_paused = grid_return_photo_paused;
            music_resume_ms = 0;
            ESP_LOGI(TAG, "grid back -> %s %s", kind == MEDIA_PHOTO ? "photo" : "video",
                     file_name(back_index));
            if (kind == MEDIA_PHOTO) show_photo(back_index);
            else show_video(back_index);
        } else ui_transition_in(lv_screen_active());
    }
}

static int neighbour(int direction)
{
    int next = selected;
    for (unsigned i = 0; i < file_count; ++i) {
        next = (next + direction + file_count) % file_count;
        if (files[next].kind == current_kind && in_range(files[next].path)) return next;
    }
    return selected;
}

static int random_file(int kind);

// Warm the cache with the picture the next advance lands on. Sequential order
// can simply walk the index; 随机 used to draw its target at the moment of the
// swipe, which left nothing to prefetch - so the pick is made here instead and
// the swipe reuses it. Either way the decode happens while the current picture
// is still on screen.
static int photo_pick_next(void)
{
    if (!overlay || current_kind != MEDIA_PHOTO) return -1;
    int next = media_settings_photo_sequential() ? neighbour(1) : random_file(MEDIA_PHOTO);
    if (next < 0 || next == selected) return -1;
    photo_prefetch_start(files[next].path);
    return next;
}

// A pick can go stale: the card may be swapped, a file deleted, or the folder
// range changed by opening another picture.
static bool photo_pick_valid(void)
{
    if (photo_next_pick < 0 || (unsigned)photo_next_pick >= file_count) return false;
    int index = photo_next_pick;
    return files[index].kind == MEDIA_PHOTO && in_range(files[index].path) && index != selected;
}

static int random_file(int kind)
{
    // Counted inside the range, not on the whole card: picking from the larger
    // number would often land outside and fall back to the first file.
    unsigned count=range_count(kind);
    if (!count) return -1;
    bool exclude=count>1 && selected>=0 && files[selected].kind==kind && in_range(files[selected].path);
    unsigned pick=esp_random() % (count-(exclude?1:0));
    for(unsigned i=0;i<file_count;++i) {
        if(files[i].kind!=kind || !in_range(files[i].path) || (exclude && (int)i==selected)) continue;
        if(!pick--) return i;
    }
    for(unsigned i=0;i<file_count;++i)
        if(files[i].kind==kind && in_range(files[i].path)) return i;
    return -1;
}

static int64_t photo_delay_us(void)
{
    return (int64_t)media_settings_photo_interval() * 1000000;
}

// Automatic advance after a clip ends: repeat keeps the same file, random picks
// another one, sequential walks the list. Manual swipes keep using neighbour().
static int video_autoplay_next(void)
{
    video_mode_t mode = media_settings_video_mode();
    int next = selected;
    if (mode == VIDEO_RANDOM) {
        int pick = random_file(MEDIA_VIDEO);
        if (pick >= 0) next = pick;
    } else if (mode != VIDEO_REPEAT) {
        int following = neighbour(1);
        if (following >= 0) next = following;
    }
    ESP_LOGI(TAG, "autoplay mode=%d next=%d %s", mode, next, next >= 0 ? file_name(next) : "-");
    return next;
}

static void media_gesture(lv_event_t *event)
{
    if (media_leaving || delete_dialog || current_kind == MEDIA_MUSIC || video_dragging ||
        video_volume_dragging || video_brightness_dragging || photo_swapping) return;
    // A zoomed picture is being examined, so the swipe belongs to panning it,
    // not to paging. Double tap back to 1x to browse again.
    if (current_kind == MEDIA_PHOTO && photo_zoom > 1.0f) return;
    lv_indev_t *input=lv_indev_active();
    if(!input) return;
    lv_dir_t direction=lv_indev_get_gesture_dir(input);
    // Inside a clip the vertical axis belongs to the picture, not to paging: a
    // swipe up or down raises / lowers the brightness on the left half and the
    // volume on the right half, and brings the controls up so the bar follows.
    if (current_kind == MEDIA_VIDEO && (direction == LV_DIR_TOP || direction == LV_DIR_BOTTOM)) {
        lv_indev_wait_release(input);
        video_level_swipe(input, direction == LV_DIR_TOP ? 1 : -1);
        return;
    }
    if(direction!=LV_DIR_LEFT && direction!=LV_DIR_RIGHT) return;
    lv_indev_wait_release(input);
    // With the control layer up the same swipe is a scrub gesture: switching
    // clips by accident while dragging the timeline was far too easy. Swiping
    // right pushes the playhead forward, matching the direction the timeline
    // would move under the finger. Paused, the swipe is worth far less distance,
    // so it walks a single frame instead.
    if (current_kind == MEDIA_VIDEO && video_hud_visible()) {
        if (media_video_paused()) video_frame_step(direction == LV_DIR_RIGHT ? 1 : -1);
        else video_seek_step(direction == LV_DIR_RIGHT ? 1 : -1);
        return;
    }
    int next;
    if (current_kind == MEDIA_VIDEO && media_settings_video_mode() == VIDEO_RANDOM) {
        next = random_file(MEDIA_VIDEO);
    } else if (current_kind == MEDIA_PHOTO && !media_settings_photo_sequential()) {
        // 图片切换顺序 = 随机 has to cover the swipe as well, otherwise a manual
        // swipe would still march through the filenames. The pick was made - and
        // already decoded - when the current picture came up; drawing a new
        // random number here would throw that work away.
        next = photo_pick_valid() ? photo_next_pick : random_file(MEDIA_PHOTO);
    } else {
        next = neighbour(direction==LV_DIR_LEFT?1:-1);
    }
    if (next < 0) return;
    ESP_LOGI(TAG,"swipe kind=%d direction=%d selected=%d next=%d",current_kind,direction,selected,next);
    photo_slide_from_right = (direction == LV_DIR_LEFT);
    if(current_kind==MEDIA_PHOTO) {
        // The panel takes 160 ms to fade out; that is free time for the decoder,
        // so the new picture is ready the moment the fade ends.
        photo_prefetch_start(files[next].path);
        show_photo(next);
    }
    else if(current_kind==MEDIA_VIDEO) show_video(next);
}

static void photo_toggle(lv_event_t *event)
{
    photo_paused=!photo_paused;
    lv_label_set_text(photo_pause_label, photo_paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    photo_next_us=esp_timer_get_time()+photo_delay_us();
}

// --- long press: use this file as the power-on / power-off film --------------

#define ANIM_MENU_W 320
// Four choices plus cancel for a picture, two plus cancel for a clip. The
// height is derived from the row count instead of being a constant, so the
// video menu does not grow a dead band at the bottom.
#define ANIM_MENU_TOP 42
#define ANIM_MENU_ROW 50
#define ANIM_MENU_BTN 44

static void anim_menu_close(void)
{
    if (!anim_menu) return;
    lv_obj_delete(anim_menu);
    anim_menu = NULL;
}

static void anim_toast_hide(lv_timer_t *timer)
{
    (void)timer;
    // One-shot: LVGL drops the timer after this run, so forget it here.
    anim_toast_timer = NULL;
    if (anim_toast) lv_obj_add_flag(anim_toast, LV_OBJ_FLAG_HIDDEN);
}

// The toast lives inside the overlay, so its timer has to die with the overlay.
// A timer that outlives the label fires on freed memory: closing the player
// within 1.8 s of setting an animation used to reboot the board.
static void anim_toast_forget(void)
{
    if (anim_toast_timer) {
        lv_timer_delete(anim_toast_timer);
        anim_toast_timer = NULL;
    }
    anim_toast = NULL;
}

static void anim_toast_show(const char *text)
{
    if (!overlay) return;
    if (anim_toast_timer) {
        lv_timer_delete(anim_toast_timer);
        anim_toast_timer = NULL;
    }
    if (!anim_toast) {
        anim_toast = lv_label_create(overlay);
        lv_obj_set_style_bg_color(anim_toast, lv_color_hex(0x1b2838), 0);
        lv_obj_set_style_bg_opa(anim_toast, LV_OPA_90, 0);
        lv_obj_set_style_radius(anim_toast, 14, 0);
        lv_obj_set_style_pad_all(anim_toast, 12, 0);
        lv_obj_set_style_text_font(anim_toast, &ui_font_16, 0);
        lv_obj_set_style_text_color(anim_toast, lv_color_hex(0xedf3fa), 0);
    }
    lv_label_set_text(anim_toast, text);
    lv_obj_center(anim_toast);
    lv_obj_remove_flag(anim_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(anim_toast);
    anim_toast_timer = lv_timer_create(anim_toast_hide, 1800, NULL);
    if (anim_toast_timer) lv_timer_set_repeat_count(anim_toast_timer, 1);
}

static void anim_menu_choice(lv_event_t *event)
{
    // Ignore the release of the press that opened the menu.
    if (esp_timer_get_time() - anim_menu_shown_at < 400000) return;
    int mode = (intptr_t)lv_event_get_user_data(event);
    if (mode == 0) { anim_menu_close(); return; }
    // Clearing the wallpaper does not depend on which picture is on screen.
    if (mode == 4) {
        media_settings_set_wallpaper("");
        wallpaper_reload();
        anim_menu_close();
        anim_toast_show("已恢复默认背景");
        return;
    }
    if (selected < 0 || (unsigned)selected >= file_count) { anim_menu_close(); return; }
    const char *path = files[selected].path;
    if (mode == 3) {
        // The path is what gets stored; the decode happens here and now so a
        // corrupt file is reported on the spot instead of at the next boot.
        media_settings_set_wallpaper(path);
        bool ok = wallpaper_reload();
        anim_menu_close();
        anim_toast_show(ok ? "已设为壁纸" : "无法读取这张图片");
        return;
    }
    if (mode == 1) media_settings_set_boot_anim(path);
    else media_settings_set_shutdown_anim(path);
    ESP_LOGI(TAG, "%s animation = %s", mode == 1 ? "boot" : "shutdown", path);
    anim_menu_close();
    anim_toast_show(mode == 1 ? "已设为开机动画" : "已设为关机动画");
}

static void anim_menu_button(lv_obj_t *parent, const char *text, int y, int mode, uint32_t color)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, 16, y);
    lv_obj_set_size(button, ANIM_MENU_W - 32, ANIM_MENU_BTN);
    lv_obj_set_style_radius(button, 14, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x22314a), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x2f4260), LV_STATE_PRESSED);
    lv_obj_add_event_cb(button, anim_menu_choice, LV_EVENT_CLICKED, (void *)(intptr_t)mode);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &ui_font_20, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_center(label);
}

static void anim_menu_open(void)
{
    if (anim_menu || !overlay) return;
    // A picture offers all four: the still makes the better wallpaper, but
    // nothing stops it from being the boot or shutdown frame too. 0.9.17 hid
    // the two animation rows on pictures, which read as "the option is gone".
    const bool photo = current_kind == MEDIA_PHOTO;
    const int rows = photo ? 5 : 3;
    anim_menu = lv_obj_create(overlay);
    lv_obj_remove_style_all(anim_menu);
    lv_obj_set_size(anim_menu, ANIM_MENU_W, ANIM_MENU_TOP + rows * ANIM_MENU_ROW + 10);
    lv_obj_center(anim_menu);
    lv_obj_set_style_radius(anim_menu, 22, 0);
    lv_obj_set_style_bg_color(anim_menu, lv_color_hex(0x121c29), 0);
    lv_obj_set_style_bg_opa(anim_menu, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(anim_menu, 1, 0);
    lv_obj_set_style_border_color(anim_menu, lv_color_hex(0x2a3d55), 0);
    lv_obj_remove_flag(anim_menu, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(anim_menu);
    lv_label_set_text(title, photo ? "图片操作" : "设为动画");
    lv_obj_set_style_text_font(title, &ui_font_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xedf3fa), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    int y = ANIM_MENU_TOP;
    if (photo) {
        anim_menu_button(anim_menu, "设为壁纸", y, 3, 0x63cbe2);
        y += ANIM_MENU_ROW;
    }
    anim_menu_button(anim_menu, "设为开机动画", y, 1, 0x7fc6ff);
    y += ANIM_MENU_ROW;
    anim_menu_button(anim_menu, "设为关机动画", y, 2, 0x68cfb1);
    y += ANIM_MENU_ROW;
    if (photo) {
        anim_menu_button(anim_menu, "恢复默认背景", y, 4, 0xe0a06a);
        y += ANIM_MENU_ROW;
    }
    anim_menu_button(anim_menu, "取消", y, 0, 0x8d9db3);
    anim_menu_shown_at = esp_timer_get_time();
    if (selected >= 0 && (unsigned)selected < file_count)
        ESP_LOGI(TAG, "menu open for %s", files[selected].path);
}

// The bars are hidden on their own instead of with the whole control layer. The
// layer has to stay: it is the full-screen touch target, and hiding a
// transparent full-screen object invalidates every pixel. At 2x that repaint
// takes over 200 ms, which is long enough to swallow the second tap of a double
// tap - the reason the zoom used to refuse to go past 2x from the probe. Two
// independent strips invalidate 156 rows instead.
static void photo_chrome_show(bool show)
{
    lv_obj_t *parts[] = { photo_top, photo_bottom };
    for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        if (!parts[i] || !lv_obj_is_valid(parts[i])) continue;
        if (show) lv_obj_remove_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static bool photo_chrome_visible(void)
{
    return photo_bottom && lv_obj_is_valid(photo_bottom) &&
           !lv_obj_has_flag(photo_bottom, LV_OBJ_FLAG_HIDDEN);
}

static void anim_menu_long_pressed(lv_event_t *event)
{
    (void)event;
    // Dragging around a zoomed picture is not a hold on it. Without this a slow
    // pan ends up opening the "set as animation" menu halfway through.
    if (current_kind == MEDIA_PHOTO && photo_pan_moved) return;
    anim_menu_open();
}

// The clip writes straight to the panel, so the menu can only be drawn on a
// frozen picture: pause first and hand the last frame back to LVGL.
static void video_long_pressed(lv_event_t *event)
{
    (void)event;
    if (!video_started || video_reported || delete_dialog || anim_menu) return;
    if (!media_video_paused()) media_ui_video_toggle();
    video_show_still();
    anim_menu_open();
}

// --- enlarged decoding ------------------------------------------------------
// The fitted decode is about 480 px on its longest side, which is plenty for a
// 480 px panel but is not what a zoom should be looking at: a 1080x1600 photo
// arrives as 488x720, so 2 of every 3 pixels are already gone and enlarging it
// only magnifies the loss. The picture is therefore decoded a second time at
// the size the zoom actually draws, and that copy is what the transform
// samples. The swap keeps the drawn size identical, so nothing moves.

// The worker: waits for a request, decodes, and leaves the frame for the UI
// thread to pick up. It owns nothing on screen, so it never touches LVGL.
static void photo_detail_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        media_image_t image;
        memset(&image, 0, sizeof(image));
        char path[PATH_LENGTH];
        unsigned target;
        xSemaphoreTake(photo_detail_lock, portMAX_DELAY);
        snprintf(path, sizeof(path), "%s", photo_detail_target_path);
        target = photo_detail_target_side;
        xSemaphoreGive(photo_detail_lock);
        esp_err_t result = media_image_load_detail(path, &image, target);
        xSemaphoreTake(photo_detail_lock, portMAX_DELAY);
        // An unclaimed result from an earlier request is this task's to reclaim.
        if (photo_detail_done) {
            media_image_free(&photo_detail_result);
            photo_detail_done = false;
        }
        if (result == ESP_OK) {
            photo_detail_result = image;
            photo_detail_done = true;
        } else {
            ESP_LOGW(TAG, "detail decode failed for %s (%s)", path, esp_err_to_name(result));
            // No better source is coming, so the viewer may as well smooth what
            // it has - the UI thread decides that, it cannot touch LVGL here.
            photo_detail_gave_up = true;
        }
        photo_detail_busy = false;
        xSemaphoreGive(photo_detail_lock);
    }
}

static void photo_detail_drop(void)
{
    // The viewport may still be sampling this buffer; let go before it is freed.
    photo_view_detach();
    if (photo_detail_ready) {
        media_image_free(&photo_detail);
        photo_detail_ready = false;
    }
    photo_detail_side = 0;
    photo_detail_capped = false;
    // A decode that already finished but was never adopted is just as unwanted,
    // and it is the larger of the two buffers.
    if (photo_detail_lock) {
        xSemaphoreTake(photo_detail_lock, portMAX_DELAY);
        if (photo_detail_done) {
            media_image_free(&photo_detail_result);
            photo_detail_done = false;
        }
        xSemaphoreGive(photo_detail_lock);
    }
}

// Drop the viewport's claim on a source buffer without touching the object.
// Callers that are about to install a new source do this first, so a decode
// result can be freed without leaving the image pointing at it.
static void photo_view_detach(void)
{
    photo_view_active = false;
    photo_view_src = NULL;
    photo_view_scale = 256;
}

static bool photo_view_alloc(void)
{
    if (photo_view_pixels) return true;
    photo_view_pixels = heap_caps_aligned_alloc(16, 480 * 480 * 2, MALLOC_CAP_SPIRAM);
    if (!photo_view_pixels) return false;
    memset(&photo_view_dsc, 0, sizeof(photo_view_dsc));
    photo_view_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    photo_view_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    photo_view_dsc.header.w = 480;
    photo_view_dsc.header.h = 480;
    photo_view_dsc.header.stride = 480 * 2;
    photo_view_dsc.data = (const uint8_t *)photo_view_pixels;
    photo_view_dsc.data_size = 480 * 480 * 2;
    return true;
}

// Sample only the 480x480 window that is actually on screen. The x indices do
// not change from row to row, so they are computed once per pan. At a 1:1 scale
// this is a straight copy; at 2x/3x it is a nearest-neighbour read of the fitted
// (or capped detail) frame - still far cheaper than LVGL transforming a
// 960x960/1440x1440 object every time the finger moves.
static void photo_view_render(void)
{
    if (!photo_view_active || !photo_view_pixels || !photo_view_src) return;
    int64_t started = esp_timer_get_time();
    const lv_image_dsc_t *src = photo_view_src;
    if (src->header.cf != LV_COLOR_FORMAT_RGB565 || !src->data) return;
    const uint16_t *pixels = (const uint16_t *)src->data;
    int32_t sw = src->header.w, sh = src->header.h;
    int32_t stride = src->header.stride / 2;
    int32_t scale = photo_view_scale < 256 ? 256 : photo_view_scale;
    // The clamp guarantees the window is inside the picture, so the per-pixel
    // bounds checks can be hoisted into the index tables. Dropping a branch from
    // a 230k-pixel loop is worth a few milliseconds on every pan frame.
    // Bilinear sampling here measured 112 ms a frame - ten times the 11 ms this
    // nearest-neighbour pass takes - so smoothing is left to the enlarged
    // decode, which is drawn 1:1 and needs none.
    static int32_t xmap[480];
    for (int x = 0; x < 480; ++x) {
        int32_t sx = (x - photo_pan_x) * 256 / scale;
        xmap[x] = sx < 0 ? 0 : (sx >= sw ? sw - 1 : sx);
    }
    uint16_t *dst = photo_view_pixels;
    for (int y = 0; y < 480; ++y) {
        int32_t sy = (y - photo_pan_y) * 256 / scale;
        if (sy < 0) sy = 0;
        else if (sy >= sh) sy = sh - 1;
        const uint16_t *row = pixels + (size_t)sy * stride;
        for (int x = 0; x < 480; ++x) dst[x] = row[xmap[x]];
        dst += 480;
    }
    int64_t spent = esp_timer_get_time() - started;
    photo_view_render_last_us = spent;
    if (spent > photo_view_render_max_us) photo_view_render_max_us = spent;
}

// Keep the image object at 1:1 whenever the current source would need a
// resampling scale. Callers pass the source and the scale they intended; this
// function owns the switch between that source and the viewport copy.
static void photo_view_update(const lv_image_dsc_t *src, int32_t scale)
{
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    if (!src || scale == 256) {
        if (photo_view_active) {
            photo_view_active = false;
            photo_view_src = NULL;
            lv_image_set_scale(photo_image, 256);
            lv_obj_set_pos(photo_image, photo_pan_x, photo_pan_y);
            photo_pos_x = photo_pan_x;
            photo_pos_y = photo_pan_y;
            lv_obj_invalidate(photo_image);
        }
        return;
    }
    if (!photo_view_alloc()) return;
    photo_view_active = true;
    photo_view_src = src;
    photo_view_scale = scale;
    lv_image_set_src(photo_image, &photo_view_dsc);
    lv_image_set_scale(photo_image, 256);
    lv_image_set_antialias(photo_image, false);
    lv_obj_set_pos(photo_image, 0, 0);
    photo_pos_x = photo_pos_y = 0;
    photo_view_render();
    lv_obj_invalidate(photo_image);
}

static void photo_drawn_size(int32_t *width, int32_t *height)
{
    if (photo_view_active && photo_view_src) {
        *width = (int32_t)(((int64_t)photo_view_src->header.w * photo_view_scale + 128) / 256);
        *height = (int32_t)(((int64_t)photo_view_src->header.h * photo_view_scale + 128) / 256);
        return;
    }
    int32_t scale = (photo_image && lv_obj_is_valid(photo_image)) ? lv_image_get_scale(photo_image) : 256;
    *width = (int32_t)(((int64_t)photo_source_w * scale + 128) / 256);
    *height = (int32_t)(((int64_t)photo_source_h * scale + 128) / 256);
}

// The longest side this zoom wants drawn, in pixels: the fitted view draws the
// photo one panel wide at most, and every zoom step multiplies that. It is both
// the size the detail decode asks for and the size that makes a 1:1 copy.
static unsigned photo_zoom_target(float zoom)
{
    if (!photo_fit_w || !photo_fit_h || !photo_fit_scale) return 0;
    unsigned longest = photo_fit_w > photo_fit_h ? photo_fit_w : photo_fit_h;
    unsigned wanted = (unsigned)((float)longest * (float)photo_fit_scale * zoom / 256.0f + 0.5f);
    // With the fitted copy, the viewport and the encoded file resident, PSRAM's
    // largest contiguous block is about 2.1 MB. A 3x ask of ~1438 px wants 2.9
    // MB and is refused, which used to strand the viewer on a stretched 2x copy
    // with visible jaggies. Capping the target at what the decoder can actually
    // hold keeps every zoom step on the sharp 1:1 path. The 12.5% fit tolerance
    // still covers the 8-pixel grid the JPEG decoder rounds down to.
    const unsigned detail_cap = 1264;
    return wanted > detail_cap ? detail_cap : wanted;
}

// True when the copy on screen was decoded for about this zoom, which is the
// case where it is drawn 1:1. Both directions matter: a copy made for a larger
// zoom would have to be shrunk, and a shrunk image goes down the same slow
// per-pixel path.
static bool photo_detail_fits(float zoom)
{
    unsigned wanted = photo_zoom_target(zoom);
    if (!photo_detail_ready || !wanted) return false;
    return (uint64_t)photo_detail_side * 8 >= (uint64_t)wanted * 7 &&
           (uint64_t)photo_detail_side * 8 <= (uint64_t)wanted * 9;
}

// What the image object's scale has to be for `zoom`. A copy decoded for this
// zoom is drawn exactly as it is, because 256 is the only scale at which LVGL
// copies pixels instead of resampling them - and resampling a screenful measured
// 140 ms against 20 ms, which is the whole reason for decoding per zoom.
static int32_t photo_scale_for(float zoom)
{
    if (photo_detail_fits(zoom)) return 256;
    return (int32_t)((float)photo_scale_base * zoom + 0.5f);
}


// Antialiasing is for upscaling, and it is expensive: sampling bilinearly out of
// a large source thrashses PSRAM, and one full-screen pass was measured at 260 ms
// against 10 ms without it. Since the enlarged view is drawn from a decode that
// matches it pixel for pixel, the transform is a 1:1 copy there and AA would buy
// nothing at all - so it is reserved for a picture that cannot get a better
// source (a format the detail decode cannot handle).
static void photo_update_aa(void)
{
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    float scale = (float)lv_image_get_scale(photo_image) / 256.0f;
    // While a larger decode is on its way the picture is upscaled for less than
    // a second, and smoothing that costs a 260 ms frame - a pause the finger can
    // feel, against blockiness nobody has time to notice. AA is therefore only
    // for the case where no better source is coming at all.
    bool upscaling = scale > 1.02f && !photo_detail_busy && !photo_detail_ready;
    if (lv_image_get_antialias(photo_image) == upscaling) return;
    lv_image_set_antialias(photo_image, upscaling);
}

// Hand the picture back to the fitted decode. Its descriptor is kept by value
// here because the cache owns the original and nothing else remembers it.
static void photo_use_fitted(void)
{
    photo_view_detach();
    photo_detail_drop();
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    if (!photo_fit_w || !photo_fit_h) return;
    lv_image_set_src(photo_image, &photo_fit_dsc);
    lv_obj_update_layout(photo_image);
    photo_source_w = photo_fit_w;
    photo_source_h = photo_fit_h;
    photo_scale_base = photo_fit_scale;
}

// Decode the current file large enough for `zoom` and switch the image over.
// The decode is 1.4 megapixels and takes about a second on this chip, so it is
// not done here: it runs on its own task and photo_detail_poll() adopts the
// result. Until it arrives the fitted copy stays on screen, which costs detail
// but keeps the picture following the finger.
static void photo_detail_request(void)
{
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    if (!photo_fit_w || !photo_fit_h || !photo_path[0]) return;
    unsigned target = photo_zoom_target(photo_zoom);
    if (!target) return;
    if (photo_detail_busy) return;
    // A copy made for a smaller zoom is not good enough: drawn at 3x it is
    // stretched by the per-pixel transform, which is exactly the cost this
    // mechanism exists to remove. The one case worth skipping is a decode that
    // already came back capped by the pixel budget - asking again cannot help.
    if (photo_detail_ready) {
        // "Capped" means the decoder could not deliver what was asked for -
        // either the original is not that large (a 480x480 file) or the pixel
        // budget drew the line. Asking for a bigger target cannot conjure up
        // detail in either case, and for a square original it just burns a
        // second 46 ms decode and another buffer.
        if (photo_detail_capped) return;
        if ((uint64_t)photo_detail_side * 8 >= (uint64_t)target * 7) return;
        // Stepping up needs room for the new frame while the old one is still
        // held. At 3x that is over 4 MB of decoded pixels and the decoder gave
        // up with ESP_ERR_NO_MEM, leaving the viewport to stretch the 2x copy
        // nearest-neighbour - which is exactly the jaggies. The old copy is no
        // longer useful once a larger one is asked for: freeze the visible
        // window by re-sampling it from the fitted frame, then free it before
        // the worker starts. The decode lands in about a second and the 1:1
        // copy takes over from there.
        photo_detail_drop();
        photo_source_w = photo_fit_w;
        photo_source_h = photo_fit_h;
        photo_scale_base = photo_fit_scale;
        photo_view_update(&photo_fit_dsc,
                          (int32_t)((float)photo_fit_scale * photo_zoom + 0.5f));
        lv_obj_invalidate(photo_image);
        ESP_LOGI(TAG, "detail recycled old copy before target=%u spare=%u largest=%u",
                 target, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
    if (!photo_detail_lock) photo_detail_lock = xSemaphoreCreateMutex();
    if (!photo_detail_lock) return;
    // Make room before the worker asks the allocator for a multi-megabyte frame.
    photo_cache_drop_unpinned();
    if (!photo_detail_task_handle &&
        xTaskCreatePinnedToCore(photo_detail_task, "photo_detail", 8192, NULL, 2,
                                &photo_detail_task_handle, 1) != pdPASS) {
        photo_detail_task_handle = NULL;
        return;
    }
    // Taking the mutex keeps the queue state honest if a decode is finishing
    // right now; the fields are read, not modified, by the worker until done.
    xSemaphoreTake(photo_detail_lock, portMAX_DELAY);
    snprintf(photo_detail_target_path, sizeof(photo_detail_target_path), "%s", photo_path);
    photo_detail_target_side = target;
    photo_detail_busy = true;
    photo_detail_gave_up = false;
    xSemaphoreGive(photo_detail_lock);
    xTaskNotifyGive(photo_detail_task_handle);
    ESP_LOGI(TAG, "detail requested target=%u (shown=%u)", target, photo_detail_side);
}

// Take the decoded copy and put it behind the picture at the same drawn size, so
// only the detail changes. Called from the UI thread when the worker is done.
static void photo_detail_adopt(void)
{
    media_image_t image;
    memset(&image, 0, sizeof(image));
    xSemaphoreTake(photo_detail_lock, portMAX_DELAY);
    bool arrived = photo_detail_done;
    if (arrived) {
        image = photo_detail_result;
        memset(&photo_detail_result, 0, sizeof(photo_detail_result));
        photo_detail_done = false;
    }
    xSemaphoreGive(photo_detail_lock);
    if (!arrived) return;

    // The picture may have changed or come back to 1x while the decode ran.
    if (!photo_image || !lv_obj_is_valid(photo_image) || photo_zoom <= 1.0f ||
        strcmp(photo_detail_target_path, photo_path) != 0) {
        media_image_free(&image);
        return;
    }
    int32_t old_w, old_h;
    photo_drawn_size(&old_w, &old_h);
    // The viewport may be sampling the old detail buffer; let go before it is
    // freed, otherwise the next refresh would read from a freed decode.
    photo_view_detach();
    photo_detail_drop();
    photo_detail = image;
    photo_detail_ready = true;
    photo_detail_side = image.descriptor.header.w > image.descriptor.header.h
                            ? image.descriptor.header.w : image.descriptor.header.h;
    // The decoder works on an 8-pixel grid, so what arrives can be a little under
    // what was asked for. Remember that, otherwise the "still too small" test
    // below would ask for the same size again on every frame.
    photo_detail_capped = (uint64_t)photo_detail_side * 8 <
                          (uint64_t)photo_detail_target_side * 7;
    lv_image_set_src(photo_image, &photo_detail.descriptor);
    lv_obj_update_layout(photo_image);
    photo_source_w = photo_detail.descriptor.header.w;
    photo_source_h = photo_detail.descriptor.header.h;
    // Drawn size stays at the fitted one, so the base scale is now relative to
    // the larger source - and zoom multiplies on top of it as before. The fitted
    // drawn width is (source * scale) / 256, which divided back by the new source
    // width is just source * scale / new source.
    if (photo_source_w)
        photo_scale_base = (int32_t)(((int64_t)photo_fit_w * photo_fit_scale + photo_source_w / 2) /
                                     photo_source_w);
    int32_t intended = photo_scale_for(photo_zoom);
    lv_image_set_scale(photo_image, (uint32_t)intended);
    photo_view_update(&photo_detail.descriptor, intended);
    photo_update_aa();
    // The copy is drawn at its own size now, so the same rule as a zoom step
    // applies: give back half of the growth, which keeps the middle of the
    // picture on the middle of the screen instead of letting it drift.
    int32_t new_w, new_h;
    photo_drawn_size(&new_w, &new_h);
    photo_pan_x -= (new_w - old_w) / 2;
    photo_pan_y -= (new_h - old_h) / 2;
    photo_zoom_clamp();
    if (overlay) lv_obj_invalidate(overlay);
    ESP_LOGI(TAG, "detail %ux%u base=%d drawn=%dx%d zoom=%.1f scale=%d view=%d",
             photo_source_w, photo_source_h, (int)photo_scale_base,
             (int)new_w, (int)new_h, photo_zoom, (int)intended, (int)photo_view_active);
    // The zoom may have stepped again while this decode ran.
    if (photo_zoom > 1.0f && !photo_detail_fits(photo_zoom)) photo_detail_request();
}

// Called from the UI loop: take a finished decode, if there is one.
static void photo_detail_poll(void)
{
    if (!photo_detail_lock) return;
    if (photo_detail_done) photo_detail_adopt();
    if (photo_detail_gave_up) {
        photo_detail_gave_up = false;
        photo_update_aa();
    }
}

// The object keeps its decoded size: lv_image_set_scale grows the drawing around
// the object centre, so pushing the object itself is what lets a zoomed picture
// follow the finger. Travel is clamped to the range where the drawing still
// covers the screen, and that range collapses to nothing at 1.0, which is what
// snaps the picture back to its centred fit.
// Placement and clamping are both done from the drawn size, because the image
// pivot sits at the top-left corner of the source (see photo_begin). Working the
// other way around - centring the object and letting LVGL scale around its
// middle - mixes two coordinate systems: the antialiased transform samples from
// the object corner but offsets by the pivot, which shifts the picture by
// pivot * (1 - scale).
static void photo_zoom_clamp(void)
{
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    int32_t drawn_w, drawn_h;
    photo_drawn_size(&drawn_w, &drawn_h);
    if (!drawn_w || !drawn_h) return;
    int32_t base_x = (480 - drawn_w) / 2;
    int32_t base_y = (480 - drawn_h) / 2;
    // Nothing to travel when the drawing is smaller than the panel, and that
    // collapses the range onto the centred position - which is what 1x is.
    int32_t limit_x = drawn_w > 480 ? (drawn_w - 480) / 2 : 0;
    int32_t limit_y = drawn_h > 480 ? (drawn_h - 480) / 2 : 0;
    if (photo_pan_x < base_x - limit_x) photo_pan_x = base_x - limit_x;
    if (photo_pan_x > base_x + limit_x) photo_pan_x = base_x + limit_x;
    if (photo_pan_y < base_y - limit_y) photo_pan_y = base_y - limit_y;
    if (photo_pan_y > base_y + limit_y) photo_pan_y = base_y + limit_y;
    // In viewport mode the object never moves: the visible window is resampled
    // into the buffer instead, which keeps LVGL on its 1:1 copy path.
    if (photo_view_active) {
        photo_view_render();
        lv_obj_invalidate(photo_image);
        photo_pos_x = photo_pos_y = 0;
        static int64_t last_view_log;
        int64_t now = esp_timer_get_time();
        if (now - last_view_log > 250000) {
            last_view_log = now;
            ESP_LOGI(TAG, "view render last=%lld max=%lld us",
                     (long long)photo_view_render_last_us, (long long)photo_view_render_max_us);
        }
        return;
    }
    // Repositioning a full-screen picture costs a repaint of the whole panel, so
    // it is skipped when the clamped value is what is already there. A press
    // with a still finger samples here at 60 Hz and would otherwise repaint the
    // viewer on every sample.
    if (photo_pan_x != photo_pos_x || photo_pan_y != photo_pos_y) {
        photo_pos_x = photo_pan_x;
        photo_pos_y = photo_pan_y;
        lv_obj_set_pos(photo_image, photo_pan_x, photo_pan_y);
    }
}

static void photo_zoom_apply(float zoom)
{
    if (!photo_image || !lv_obj_is_valid(photo_image)) return;
    // Keep whatever is being looked at in place: with a top-left pivot the
    // drawing grows towards the bottom right, so half of the size change has to
    // come off the position too. The size is taken before the source is swapped,
    // because the swap itself does not change what is drawn.
    int32_t old_w, old_h;
    photo_drawn_size(&old_w, &old_h);
    photo_zoom = zoom;
    // Enlarging is the only time the extra detail is worth its megabytes. The
    // decode runs in the background, so the fitted copy is what is drawn here;
    // photo_detail_poll() swaps the sharp one in when it is ready.
    if (zoom <= 1.0f) {
        photo_use_fitted();
    } else {
        photo_detail_request();
    }
    int32_t intended = photo_scale_for(zoom);
    if (zoom > 1.0f) {
        const lv_image_dsc_t *src = photo_view_active ? photo_view_src
                                    : (const lv_image_dsc_t *)lv_image_get_src(photo_image);
        lv_image_set_scale(photo_image, (uint32_t)intended);
        photo_view_update(src, intended);
    } else {
        lv_image_set_scale(photo_image, (uint32_t)intended);
    }
    photo_update_aa();
    int32_t new_w, new_h;
    photo_drawn_size(&new_w, &new_h);
    photo_pan_x -= (new_w - old_w) / 2;
    photo_pan_y -= (new_h - old_h) / 2;
    photo_zoom_clamp();
    // Shrinking leaves the area the picture used to cover outside the new
    // invalidated region, and this panel keeps whatever was written there. One
    // full-layer invalidation is cheap next to looking at a stale zoom.
    if (overlay) lv_obj_invalidate(overlay);
    ESP_LOGI(TAG, "zoom %.2f scale=%d pos=%d,%d drawn=%dx%d aa=%d src=%ux%u fit=%ux%u@%d view=%d",
             photo_zoom, (int)intended,
             (int)photo_pan_x, (int)photo_pan_y, (int)new_w, (int)new_h,
             (int)lv_image_get_antialias(photo_image),
             photo_source_w, photo_source_h, photo_fit_w, photo_fit_h, (int)photo_fit_scale,
             (int)photo_view_active);
}

// Double tap walks 1x -> 2x -> 3x -> 1x. Three steps is as far as this panel is
// worth: the pictures that live here are mostly 480 square, and past 3x the
// interpolation is all that is left to look at.
static void photo_zoom_cycle(void)
{
    float next = 1.0f;
    if (photo_zoom < 1.5f) next = 2.0f;
    else if (photo_zoom < 2.5f) next = 3.0f;
    photo_zoom_apply(next);
    // Zooming is an inspection, and the bars cover 156 of the 480 rows - a fifth
    // of the picture being looked at. They are put away instead of being shown:
    // the factor badge sits below the top bar area and is enough of a hint.
    if (photo_controls) {
        photo_chrome_show(false);
        photo_controls_until = 0;
    }
    if (photo_zoom_badge) {
        // ASCII "x": the 20 pt face is a subset built from the source text and
        // does not carry the multiplication sign that the 16 pt face does.
        lv_label_set_text_fmt(photo_zoom_badge, "%.1fx", photo_zoom);
        lv_obj_remove_flag(photo_zoom_badge, LV_OBJ_FLAG_HIDDEN);
    }
    photo_zoom_until = esp_timer_get_time() + 2000000;
    // Enlarging is an inspection, not browsing: hold the slideshow, otherwise
    // the picture slides away in the middle of being read.
    photo_next_us = esp_timer_get_time() + photo_delay_us();
    ESP_LOGI(TAG, "photo zoom %.1fx", photo_zoom);
}

// A tap pair is recognised when the finger comes down the second time, and the
// zoom happens right there. Waiting for the second CLICKED does not work: the
// first tap of the pair toggles the control layer, so when the bars were hidden
// the second press lands on a freshly shown object and LVGL drops the click.
static void photo_press_detect(lv_event_t *event)
{
    (void)event;
    lv_indev_t *input = lv_indev_active();
    if (!input) return;
    lv_point_t point;
    lv_indev_get_point(input, &point);
    int64_t now = esp_timer_get_time();
    // 420 ms with a 70 px tolerance: a real double tap is about 250 ms apart and
    // the serial probe injects its pair 180 ms apart.
    if (photo_last_press_us && now - photo_last_press_us < 420000 &&
        LV_ABS(point.x - photo_last_press_point.x) < 70 &&
        LV_ABS(point.y - photo_last_press_point.y) < 70) {
        photo_last_press_us = 0;
        photo_double_pending = true;
        photo_zoom_cycle();
        return;
    }
    // A tap whose CLICKED never arrived must not swallow the next one.
    photo_double_pending = false;
    photo_last_press_us = now;
    photo_last_press_point = point;
}

// Drag to look around a zoomed picture. At 1x there is nothing outside the frame,
// so the gesture is left alone and still pages to the next file.
static void photo_pan_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) photo_pan_moved = false;
    if (photo_zoom <= 1.0f) return;
    lv_indev_t *input = lv_indev_active();
    if (!input) return;
    static lv_point_t from;
    static lv_coord_t origin_x, origin_y;
    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(input, &from);
        origin_x = photo_pan_x;
        origin_y = photo_pan_y;
    } else if (code == LV_EVENT_PRESSING) {
        lv_point_t now;
        lv_indev_get_point(input, &now);
        if (!photo_pan_moved &&
            (LV_ABS(now.x - from.x) > 12 || LV_ABS(now.y - from.y) > 12)) {
            photo_pan_moved = true;
            // Moving means this press is a drag, not the first half of a tap
            // pair, so the next press must not be paired with it.
            photo_last_press_us = 0;
        }
        photo_pan_x = origin_x + (lv_coord_t)(now.x - from.x);
        photo_pan_y = origin_y + (lv_coord_t)(now.y - from.y);
        photo_zoom_clamp();
        // Throttled by hand: a log per sample would flood the port at 60 Hz.
        static int64_t last_log;
        int64_t stamp = esp_timer_get_time();
        if (stamp - last_log > 250000) {
            last_log = stamp;
            ESP_LOGI(TAG, "photo pan %d,%d", (int)photo_pan_x, (int)photo_pan_y);
        }
    }
}

static void photo_surface_clicked(lv_event_t *event)
{
    // A long press is followed by a CLICKED event on release; the menu is
    // already up, so don't let that tap also toggle the control layers.
    if(anim_menu) return;
    if(!photo_controls) return;
    // The second tap of a double already zoomed on PRESS (see photo_press_detect).
    // Its release must not also toggle the bars.
    if (photo_double_pending) {
        photo_double_pending = false;
        return;
    }
    // Neither the picture nor the control layer scrolls, so LVGL cannot tell a
    // drag from a tap: it reports a click on release either way. Panning a
    // zoomed picture must not toggle the bars as well, otherwise a swipe puts
    // them up and the next swipe takes them down again.
    if(current_kind == MEDIA_PHOTO && photo_pan_moved) {
        photo_pan_moved = false;
        return;
    }
    ESP_LOGI(TAG,"photo controls hidden=%d",!photo_chrome_visible());
    if(!photo_chrome_visible()) {
        photo_chrome_show(true);
        photo_controls_until=esp_timer_get_time()+4000000;
    } else photo_chrome_show(false);
    photo_next_us=esp_timer_get_time()+photo_delay_us();
}

// --- picture transitions ----------------------------------------------------
// The swap itself is carried by the panel brightness, not by pixel writes. A
// full-screen blit costs ~18 ms on this panel (no LCD_TE on the board), so any
// animation that repaints 480x480 every frame tears against the scan. The panel
// brightness command moves no pixels at all: fade out to black, rebuild the
// viewer while the screen is dark, then brighten. "淡化" is exactly that and is
// therefore completely tear free; "滑动" adds one pixel effect which runs *while
// the panel is coming back up*, so the dark half hides the blits and the picture
// arrives out of the dark.
//
// A scaled push-in was tried and dropped: lv_image_set_scale makes LVGL
// re-render the whole 480x480 source through the software transform path, which
// measured 8 fps with anti-aliasing and 11 fps without. Stepping that badly is
// worse than having no effect at all.

enum { PHOTO_ANIM_SLIDE = 1 };

static struct {
    int kind;
    int32_t shift_from, shift_to;
} photo_anim;

// Diagnostics only: how many frames the pixel effect actually got. The refresh
// period caps this long before the panel does, so the number says whether the
// transition is smooth or stepping.
static int photo_anim_frames;
static int64_t photo_anim_start_us;

static void photo_anim_exec(void *var, int32_t progress)
{
    lv_obj_t *image = var;
    if (!image || !lv_obj_is_valid(image)) return;
    ++photo_anim_frames;
    if (photo_anim.kind == PHOTO_ANIM_SLIDE)
        lv_obj_set_style_translate_x(image, photo_anim.shift_from +
                                     (photo_anim.shift_to - photo_anim.shift_from) * progress / 256, 0);
}

static void photo_begin(int index);

// A tap on the blank transition screen skips the pending file. The overlay
// remains gesture-enabled so a slow or damaged image never traps the viewer.
static void photo_pending_clicked(lv_event_t *event)
{
    (void)event;
    if (media_leaving || current_kind != MEDIA_PHOTO) return;
    if (photo_error_until_us) {
        photo_error_until_us = esp_timer_get_time();
        return;
    }
    int next = photo_pick_valid() ? photo_next_pick
                                  : (media_settings_photo_sequential() ? neighbour(1)
                                                                      : random_file(MEDIA_PHOTO));
    if (next >= 0 && next != selected) {
        photo_slide_from_right = true;
        photo_prefetch_start(files[next].path);
        show_photo(next);
    }
}

static void photo_load_failure_show(const char *failed_name, esp_err_t error)
{
    photo_load_pending[0] = 0;
    photo_next_pick = -1;
    photo_error_next_index = -1;
    ++photo_load_failures;

    unsigned total = range_count(MEDIA_PHOTO);
    if (total > 1 && photo_load_failures < total) {
        photo_next_pick = photo_pick_next();
        photo_error_next_index = photo_next_pick;
    }

    char message[PATH_LENGTH + 48];
    snprintf(message, sizeof(message), "图片加载失败，正在跳过：\n%s",
             failed_name ? failed_name : "未知文件");
    photo_error_label = make_label(overlay, message, 174, 440);
    lv_label_set_long_mode(photo_error_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(photo_error_label, &ui_font_20, 0);
    lv_obj_set_style_text_color(photo_error_label, lv_color_hex(0xffb4a8), 0);
    photo_error_until_us = esp_timer_get_time() + 1000000;
    photo_next_us = photo_error_until_us;
    ESP_LOGW(TAG, "image load failed; skipping %s (%s)",
             failed_name ? failed_name : "unknown",
             esp_err_to_name(error));
}

static void photo_swap_in_done(lv_anim_t *animation)
{
    (void)animation;
    photo_swapping = false;
    if (photo_anim_frames) {
        int64_t elapsed = esp_timer_get_time() - photo_anim_start_us;
        // Debug level: a slideshow would otherwise print this every five seconds.
        ESP_LOGD(TAG, "photo effect frames=%d avg_fps=%d", photo_anim_frames,
                 (int)(photo_anim_frames * 1000000LL / (elapsed > 0 ? elapsed : 1)));
        photo_anim_frames = 0;
    }
    // Hand the widget back in its neutral state; the next transition starts
    // from here and the picture must not keep a leftover offset or zoom.
    if (photo_image && lv_obj_is_valid(photo_image)) {
        lv_obj_set_style_translate_x(photo_image, 0, 0);
        lv_obj_set_style_image_opa(photo_image, LV_OPA_COVER, 0);
        lv_image_set_scale(photo_image, (uint32_t)photo_scale_base);
    }
    photo_next_us = esp_timer_get_time() + photo_delay_us();
    photo_slide_from_right = true;   // autoplay and the grid default to "next"
}

// The panel fade keeps its (invisible) veil alive when a completion callback is
// supplied, so whoever asks for the callback also has to drop the veil.
static void photo_panel_fade_done(lv_anim_t *animation)
{
    lv_obj_delete(animation->var);
    photo_swap_in_done(animation);
}

static void photo_swap_out_done(lv_anim_t *animation)
{
    (void)animation;
    int target = photo_swap_target;
    photo_swap_target = -1;
    if (target < 0 || target >= (int)file_count) {
        photo_swapping = false;
        return;
    }
    photo_begin(target);
}

// Slide and zoom only. The picture is already there when this runs; the panel
// Slide only. The picture is already there when this runs; the panel is on its
// way back up from black, and an opaque (opa = COVER) image lets LVGL skip alpha
// blending, which is the cheapest full-screen repaint available.
static void photo_reveal(lv_obj_t *image, photo_effect_t effect)
{
    if (!image || !lv_obj_is_valid(image)) return;
    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, image);
    lv_anim_set_exec_cb(&animation, photo_anim_exec);
    lv_anim_set_values(&animation, 0, 256);
    photo_anim.shift_from = photo_anim.shift_to = 0;

    if (effect == PHOTO_EFFECT_SLIDE) {
        photo_anim.kind = PHOTO_ANIM_SLIDE;
        // Come in from the side the finger was pushing towards.
        photo_anim.shift_from = photo_slide_from_right ? 480 : -480;
        photo_anim.shift_to = 0;
    } else {
        photo_swapping = false;
        return;
    }

    photo_swapping = true;
    // Long enough to give the refresh timer a decent number of frames: a
    // 480 px slide over 320 ms at ~30 fps jumped 40+ px per frame and read as
    // stutter rather than motion.
    lv_anim_set_duration(&animation, 380);
    lv_anim_set_path_cb(&animation, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&animation, photo_swap_in_done);
    photo_anim_frames = 0;
    photo_anim_start_us = esp_timer_get_time();
    photo_anim_exec(image, 0);   // draw the first frame before the first tick
    lv_anim_start(&animation);
}

static void show_photo(int index)
{
    // Already showing a picture: dim the panel first, rebuild the viewer while
    // the screen is dark, and let photo_begin() brighten it back up.
    if (overlay && current_kind == MEDIA_PHOTO && photo_image && !photo_swapping) {
        photo_effect_t effect = media_settings_photo_effect();
        if (effect != PHOTO_EFFECT_CUT) {
            photo_swap_target = index;
            photo_swap_effect = effect;
            photo_swapping = true;
            if (photo_controls) photo_chrome_show(false);
            ESP_LOGI(TAG, "photo transition %s -> %s", media_settings_photo_effect_name(),
                     file_name(index));
            ui_transition_panel_out(overlay, photo_swap_out_done);
            return;
        }
    }
    photo_begin(index);
}

static void photo_begin(int index)
{
    if (!photo_cache_contains(files[index].path)) {
        if (photo_load_pending[0] && !strcmp(photo_load_pending, files[index].path)) return;
        photo_effect_t wait_effect = photo_swap_effect;
        range_from_index(index);
        selected = index;
        current_kind = MEDIA_PHOTO;
        create_overlay(NULL);
        photo_swap_effect = wait_effect;
        lv_obj_set_style_bg_color(overlay, lv_color_hex(0x000000), 0);
        lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
        ui_input_attach(overlay);
        lv_obj_add_event_cb(overlay, media_gesture, LV_EVENT_GESTURE, NULL);
        lv_obj_add_event_cb(overlay, photo_pending_clicked, LV_EVENT_CLICKED, NULL);
        icon_button(overlay, LV_SYMBOL_LEFT, 27, 16, 38, 0x252b33, 0xf0f3f8, back_clicked, 0);
        label_at(overlay, "相册", 89, 16, &ui_font_24);
        photo_next_pick = -1;
        snprintf(photo_load_pending, sizeof(photo_load_pending), "%s", files[index].path);
        photo_prefetch_start(photo_load_pending);
        photo_load_gen = photo_prefetch_gen;
        return;
    }
    photo_effect_t reveal = photo_swap_effect;
    photo_swap_effect = PHOTO_EFFECT_CUT;
    bool entering = !overlay;
    // Whatever was picked for the previous picture is settled by now; the pick
    // for this one is made again once it is on screen.
    photo_next_pick = -1;
    // "单文件夹" pins the walk to this file's folder, so every swipe,
    // autoplay step and counter from here on stays inside it.
    range_from_index(index);
    selected = index;
    current_kind = MEDIA_PHOTO;
    create_overlay(NULL);
    lv_obj_set_style_bg_color(overlay,lv_color_hex(0x000000),0);
    lv_obj_add_event_cb(overlay,media_gesture,LV_EVENT_GESTURE,NULL);
    ui_input_attach(overlay);
    lv_obj_add_event_cb(overlay,photo_surface_clicked,LV_EVENT_CLICKED,NULL);
    lv_obj_add_event_cb(overlay,anim_menu_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    // A cache hit skips both the card read and the decoder. LVGL's own image
    // cache is disabled in this build, so dropping it here was a no-op.
    // The detail copy belongs to the picture that is leaving the screen.
    photo_detail_drop();
    photo_cache_t *cached = photo_cache_find(files[index].path);
    esp_err_t image_result = ESP_OK;
    if (cached) {
        photo = cached->image;
        photo_borrowed = true;
        ESP_LOGI(TAG, "photo cache hit %s", file_name(index));
    } else {
        image_result = media_image_load(files[index].path, &photo);
        // A multi-megabyte phone photo needs its encoded copy in PSRAM at the
        // same time as the decoded frames. The cache is the cheapest thing to
        // give back, and its entries are all unpinned by create_overlay().
        if (image_result == ESP_ERR_NO_MEM) {
            photo_cache_clear();
            image_result = media_image_load(files[index].path, &photo);
        }
        if (image_result == ESP_OK) {
            cached = photo_cache_insert(files[index].path, &photo, true);
            if (cached) {
                photo = cached->image;
                photo_borrowed = true;
            }
            // Insertion failed: `photo` still owns its pixels and is freed normally.
        }
    }
    if (image_result != ESP_OK) {
        photo_load_failure_show(file_name(index), image_result);
        if (entering || reveal != PHOTO_EFFECT_CUT) ui_transition_panel_in(overlay, NULL);
        return;
    }
    photo_load_failures = 0;
    lv_image_header_t header = photo.descriptor.header;
    lv_obj_t *image = lv_image_create(overlay);
    lv_image_set_src(image, &photo.descriptor);
    uint32_t scale = 480 * 256 / header.w;
    if (scale > 480 * 256 / header.h) scale = 480 * 256 / header.h;
    lv_image_set_scale(image, scale);
    // Top-left pivot on purpose. The software transform walks target pixels from
    // the object's top-left corner but offsets them by the pivot, so a centred
    // pivot shifts the drawing by pivot * (1 - scale) - the reason the picture
    // used to creep sideways and lose its top edge once enlarged. With the pivot
    // at the corner the two agree, which is also what makes antialiasing usable.
    lv_image_set_pivot(image, 0, 0);
    // Off at the fitted size: the picture is being *shrunk* here, and the
    // nearest-neighbour path redraws in a fraction of the time, which is what
    // the slideshow and the swap animation need. photo_update_aa() turns the
    // antialiased transform on only for the moments that really upscale.
    lv_image_set_antialias(image, false);
    // Absolute coordinates, deliberately not lv_obj_center(): panning moves this
    // object with lv_obj_set_pos(), and an object still carrying ALIGN_CENTER
    // reads those numbers as an offset from the centre instead of a position.
    photo_image = image;
    photo_source_w = header.w;
    photo_source_h = header.h;
    photo_pan_x = (lv_coord_t)((480 - (int32_t)((float)header.w * (float)scale / 256.0f + 0.5f)) / 2);
    photo_pan_y = (lv_coord_t)((480 - (int32_t)((float)header.h * (float)scale / 256.0f + 0.5f)) / 2);
    photo_pos_x = photo_pos_y = INT32_MIN;
    lv_obj_set_pos(image, photo_pan_x, photo_pan_y);
    photo_scale_base = (int32_t)scale;
    // What a zoom has to fall back to, and what the detail decode is measured
    // against: the descriptor is copied by value because the cache owns the
    // original and it may be rebuilt when the slideshow advances.
    photo_fit_dsc = photo.descriptor;
    photo_fit_scale = (int32_t)scale;
    photo_fit_w = header.w;
    photo_fit_h = header.h;
    snprintf(photo_path, sizeof(photo_path), "%s", files[index].path);
    // Zoom belongs to the picture that is on screen: a new file always starts
    // fitted, positioned where the drawn size centres it.
    photo_zoom = 1.0f;
    lv_obj_add_flag(image,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(image,photo_surface_clicked,LV_EVENT_CLICKED,NULL);
    lv_obj_add_event_cb(image,anim_menu_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    lv_obj_add_event_cb(image,photo_press_detect,LV_EVENT_PRESSED,NULL);
    lv_obj_add_event_cb(image,photo_pan_event,LV_EVENT_PRESSED,NULL);
    lv_obj_add_event_cb(image,photo_pan_event,LV_EVENT_PRESSING,NULL);
    photo_controls = make_layer(overlay, 0, 0, 480, 480, 0, LV_OPA_TRANSP);
    lv_obj_add_event_cb(photo_controls,photo_surface_clicked,LV_EVENT_CLICKED,NULL);
    lv_obj_add_event_cb(photo_controls,anim_menu_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    lv_obj_add_event_cb(photo_controls,photo_press_detect,LV_EVENT_PRESSED,NULL);
    lv_obj_add_event_cb(photo_controls,photo_pan_event,LV_EVENT_PRESSED,NULL);
    lv_obj_add_event_cb(photo_controls,photo_pan_event,LV_EVENT_PRESSING,NULL);
    char ordinal[24], title[PATH_LENGTH], metadata[48];
    track_count(index, ordinal, sizeof(ordinal));
    display_name(index, title, sizeof(title));
    snprintf(metadata, sizeof(metadata), "%u×%u  ·  %u KB", header.w, header.h,
             (unsigned)((files[index].bytes + 1023ull) / 1024));
    photo_top = make_layer(photo_controls, 0, 0, 480, 69, 0x10141b, LV_OPA_80);
    lv_obj_remove_flag(photo_top, LV_OBJ_FLAG_CLICKABLE);
    player_heading(photo_top, "相册", ACCENT_PHOTO, ordinal);
    grid_entry(photo_top, 15, grid_entry_clicked);
    photo_bottom = make_layer(photo_controls, 0, 393, 480, 87, 0x10141b, LV_OPA_80);
    lv_obj_remove_flag(photo_bottom, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *name = make_label(photo_bottom, title, 9, 350);
    style_filename(name, &ui_font_24);
    lv_obj_t *details = make_label(photo_bottom, metadata, 43, 350);
    lv_obj_set_style_text_color(details, lv_color_hex(0xc6cbd5), 0);
    lv_obj_t *pause = icon_button(photo_bottom, photo_paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE,
                                 396, 19, 40, 0x30343e, 0xf0f3f8, photo_toggle, 0);
    photo_pause_label = lv_obj_get_child(pause, 0);
    // The control layer itself stays visible: it is the full-screen touch target.
    // Only the bars start hidden, which is what keeps a tap from repainting the
    // whole panel.
    photo_chrome_show(false);
    // Zoom badge. It lives inside the control layer: a sibling of the picture
    // gets drawn under it once the image is transformed, and the bars are up
    // anyway after the first tap of the pair.
    photo_zoom_badge = lv_label_create(photo_controls);
    lv_label_set_text(photo_zoom_badge, "1.0x");
    lv_obj_set_style_text_font(photo_zoom_badge, &ui_font_20, 0);
    lv_obj_set_style_text_color(photo_zoom_badge, lv_color_hex(0xf0f3f8), 0);
    lv_obj_set_style_bg_color(photo_zoom_badge, lv_color_hex(0x10141b), 0);
    lv_obj_set_style_bg_opa(photo_zoom_badge, LV_OPA_70, 0);
    lv_obj_set_style_radius(photo_zoom_badge, 16, 0);
    lv_obj_set_style_pad_hor(photo_zoom_badge, 16, 0);
    lv_obj_set_style_pad_ver(photo_zoom_badge, 6, 0);
    // Near the very top: the bars are hidden while a picture is being examined,
    // so there is nothing for it to sit under.
    lv_obj_align(photo_zoom_badge, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_add_flag(photo_zoom_badge, LV_OBJ_FLAG_HIDDEN);
    photo_zoom_until = 0;
    if (entering) ui_transition_panel_in(overlay, NULL);
    // The panel is dark at this point (see show_photo). Brighten it and, for
    // slide/zoom, let the picture move in while the light comes back.
    else if (reveal != PHOTO_EFFECT_CUT) {
        if (reveal == PHOTO_EFFECT_SLIDE) {
            ui_transition_panel_in(overlay, NULL);
            photo_reveal(image, reveal);
        } else {
            // Plain fade: the panel fade *is* the effect, so the completion has
            // to hand the viewer back (and drop the fade veil).
            ui_transition_panel_in(overlay, photo_panel_fade_done);
        }
    }
    photo_next_us=esp_timer_get_time()+photo_delay_us();
    // The panel is already showing this frame, so the worker can spend the idle
    // time before the next swipe reading and decoding its file.
    photo_next_pick = photo_pick_next();
    ESP_LOGI(TAG, "photo %u x %u loaded: %s", header.w, header.h, file_name(index));
}

static bool music_source_active(void) { return atomic_load(&music_timing); }

static void set_music_skip(int64_t duration_us)
{
    atomic_store(&music_skip_us, duration_us);
    if (!duration_us) ESP_LOGI(TAG, "music seek reached");
}

static bool start_music_file(int index, uint32_t position_ms)
{
    if (!ensure_audio_player()) { lv_label_set_text(play_label, "音频暂不可用"); return false; }
    FILE *fp = fopen(files[index].path, "rb");
    if (!fp) { lv_label_set_text(play_label, "无法打开文件"); return false; }
    int64_t position_us = (int64_t)position_ms * 1000;
    atomic_store(&music_start_us, position_us);
    atomic_store(&music_elapsed_us, position_us);
    atomic_store(&music_skip_us, position_us);
    atomic_store(&music_timing, true);
    const char *extension = strrchr(files[index].path, '.');
    audio_stream_io_handle_t stream = position_ms ?
        media_music_seek_stream(fp, !strcasecmp(extension, ".mp3"), position_ms,
                                music_source_active, set_music_skip) : NULL;
    esp_err_t result = stream ? audio_player_play_io(stream) : audio_player_play(fp);
    if (result != ESP_OK) {
        atomic_store(&music_timing, false);
        if (stream) audio_stream_io_close(stream);
        else fclose(fp);
        lv_label_set_text(play_label, "无法开始播放");
        return false;
    }
    ESP_LOGI(TAG, "music queued: %s duration_ms=%u cover=%d position_ms=%u",
             file_name(index), music_duration_ms, music_cover.pixels != NULL, position_ms);
    return true;
}

static void music_seek(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    uint32_t position = lv_slider_get_value(music_bar);
    if (code == LV_EVENT_PRESSED) music_dragging = true;
    if (music_dragging && (code == LV_EVENT_PRESSED || code == LV_EVENT_VALUE_CHANGED))
        label_time(music_time, position);
    if (code == LV_EVENT_PRESS_LOST) music_dragging = false;
    if (code != LV_EVENT_RELEASED || !music_dragging) return;
    music_dragging = false;
    bool playing = audio_ready && audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING;
    atomic_store(&music_timing, false);
    if (audio_ready) audio_player_delete();
    audio_ready = music_started = false;
    atomic_store(&music_elapsed_us, (int64_t)position * 1000);
    music_seek_pending = !playing || !start_music_file(selected, position);
    ESP_LOGI(TAG, "music seek position_ms=%u paused=%d", position, music_seek_pending);
}

static void music_control(lv_event_t *event)
{
    int action = (intptr_t)lv_event_get_user_data(event);
    if (action == 1) {
        if (music_seek_pending) {
            music_seek_pending = !start_music_file(selected, atomic_load(&music_elapsed_us) / 1000);
            return;
        }
        if (!audio_ready) { show_music(selected); return; }
        audio_player_state_t state = audio_player_get_state();
        if (state == AUDIO_PLAYER_STATE_PLAYING) {
            audio_player_pause();
            music_resume_save();
        }
        else if (state == AUDIO_PLAYER_STATE_PAUSE) audio_player_resume();
        else { auto_play=true; show_music(selected); }
    } else show_music(neighbour(action == 3 ? -1 : 1));
}

static const char *const music_mode_names[] = {"随机播放", "列表循环", "单曲循环"};

static void music_mode_clicked(lv_event_t *event)
{
    music_mode_t mode = (media_settings_music_mode() + 1) % MUSIC_MODE_COUNT;
    media_settings_set_music_mode(mode);
    lv_obj_t *button = lv_event_get_target(event);
    lv_label_set_text(lv_obj_get_child(button, 0), music_mode_names[mode]);
    ESP_LOGI(TAG, "music mode=%d", mode);
}

static int music_next(void)
{
    switch (media_settings_music_mode()) {
    case MUSIC_LIST: return neighbour(1);
    case MUSIC_REPEAT: return selected;
    default: return random_file(MEDIA_MUSIC);
    }
}

enum { PLAYLIST_PAGE_SIZE = 7 };

static unsigned playlist_count(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < file_count; ++i)
        if (files[i].kind == MEDIA_MUSIC && in_audio_collection(files[i].path)) ++count;
    return count;
}

static void playlist_close(lv_event_t *event)
{
    if (playlist) lv_obj_delete(playlist);
    playlist = playlist_rows = NULL;
}

static void playlist_pick(lv_event_t *event)
{
    show_music((int)(intptr_t)lv_event_get_user_data(event));
}

static void playlist_render(void);

static void playlist_page_changed(lv_event_t *event)
{
    int direction = (int)(intptr_t)lv_event_get_user_data(event);
    int page = (int)playlist_page + direction;
    if (page < 0 || (unsigned)page * PLAYLIST_PAGE_SIZE >= playlist_count()) return;
    playlist_page = page;
    playlist_render();
}

static void playlist_render(void)
{
    if (playlist_rows) lv_obj_delete(playlist_rows);
    playlist_rows = make_layer(playlist, 27, 76, 426, 366, 0, LV_OPA_TRANSP);
    unsigned first = playlist_page * PLAYLIST_PAGE_SIZE;
    unsigned ordinal = 0, row = 0;
    for (unsigned i = 0; i < file_count && row < PLAYLIST_PAGE_SIZE; ++i) {
        if (files[i].kind != MEDIA_MUSIC || !in_audio_collection(files[i].path) || ordinal++ < first) continue;
        lv_obj_t *item = make_layer(playlist_rows, 0, row++ * 45, 426, 40,
                                    (int)i == selected ? 0x234238 : 0x222730, LV_OPA_COVER);
        lv_obj_set_style_radius(item, 10, 0);
        ui_input_attach(item);
        lv_obj_add_event_cb(item, playlist_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        char number[8], title[PATH_LENGTH], size[20];
        snprintf(number, sizeof(number), "%02u", ordinal);
        display_name(i, title, sizeof(title));
        snprintf(size, sizeof(size), "%u KB", (unsigned)((files[i].bytes + 1023ull) / 1024));
        lv_obj_t *number_label = label_at(item, number, 12, 8, &ui_font_16);
        lv_obj_set_style_text_color(number_label, lv_color_hex((int)i == selected ? ACCENT_MUSIC : 0xaeb6c4), 0);
        lv_obj_t *name = label_at(item, title, 53, 6, &ui_font_20);
        lv_obj_set_width(name, 276);
        style_filename(name, &ui_font_20);
        lv_obj_t *bytes = label_at(item, size, 0, 0, &ui_font_16);
        lv_obj_align(bytes, LV_ALIGN_RIGHT_MID, -12, 0);
    }
    unsigned pages = (playlist_count() + PLAYLIST_PAGE_SIZE - 1) / PLAYLIST_PAGE_SIZE;
    if (pages > 1) {
        icon_button(playlist_rows, LV_SYMBOL_LEFT, 111, 322, 38, 0x30343e, 0xf0f3f8, playlist_page_changed, -1);
        icon_button(playlist_rows, LV_SYMBOL_RIGHT, 277, 322, 38, 0x30343e, 0xf0f3f8, playlist_page_changed, 1);
        lv_obj_t *page = make_label(playlist_rows, "", 329, 96);
        lv_label_set_text_fmt(page, "%u / %u", playlist_page + 1, pages);
    }
}

static void playlist_open(lv_event_t *event)
{
    if (playlist) return;
    playlist = make_layer(overlay, 0, 0, 480, 480, 0x0b1017, LV_OPA_90);
    lv_obj_remove_flag(playlist, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_t *heading = make_layer(playlist, 0, 0, 480, 68, 0x0b1017, LV_OPA_COVER);
    lv_obj_remove_flag(heading, LV_OBJ_FLAG_CLICKABLE);
    label_at(playlist, "播放列表", 32, 21, &ui_font_24);
    icon_button(playlist, LV_SYMBOL_CLOSE, 405, 15, 42, 0x30343e, 0xf0f3f8, playlist_close, 0);
    unsigned ordinal = 0;
    for (int i = 0; i < selected; ++i)
        if (files[i].kind == MEDIA_MUSIC && in_audio_collection(files[i].path)) ++ordinal;
    playlist_page = ordinal / PLAYLIST_PAGE_SIZE;
    playlist_render();
}

static void lyric_unload(void)
{
    free(lrc_blob);
    free(lrc_text);
    free(lrc_time);
    lrc_blob = NULL;
    lrc_text = NULL;
    lrc_time = NULL;
    lrc_count = 0;
    lrc_shown = -1;
    if (lyric_now) lv_label_set_text(lyric_now, "");
    if (lyric_next) lv_label_set_text(lyric_next, "");
    if (lyric_prev) lv_label_set_text(lyric_prev, "");
}

// [mm:ss] or [mm:ss.xx] / [mm:ss.xxx]; returns the position after the bracket.
static bool lyric_stamp(const char *p, uint32_t *milliseconds, const char **after)
{
    if (*p != '[') return false;
    const char *q = p + 1;
    if (!isdigit((unsigned char)*q)) return false;
    int minutes = 0, seconds = 0, fraction = 0;
    while (isdigit((unsigned char)*q)) minutes = minutes * 10 + (*q++ - '0');
    if (*q != ':') return false;
    ++q;
    while (isdigit((unsigned char)*q)) seconds = seconds * 10 + (*q++ - '0');
    if (*q == '.') {
        ++q;
        int scale = 100;
        while (isdigit((unsigned char)*q) && scale) {
            fraction += (*q++ - '0') * scale;
            scale /= 10;
        }
        while (isdigit((unsigned char)*q)) ++q;
    }
    if (*q != ']') return false;
    *milliseconds = (uint32_t)minutes * 60000u + (uint32_t)seconds * 1000u + (uint32_t)fraction;
    *after = q + 1;
    return true;
}

static void lyric_swap(int a, int b)
{
    uint32_t time = lrc_time[a];
    lrc_time[a] = lrc_time[b];
    lrc_time[b] = time;
    const char *text = lrc_text[a];
    lrc_text[a] = lrc_text[b];
    lrc_text[b] = text;
}

static void lyric_load(const char *track)
{
    lyric_unload();
    if (lyric_hint) lv_label_set_text(lyric_hint, "暂无歌词 · 把同名 .lrc 放到 SD 卡");

    char path[PATH_LENGTH];
    snprintf(path, sizeof(path), "%s", track);
    char *dot = strrchr(path, '.');
    if (!dot) return;
    if ((size_t)(dot - path) + 5 > sizeof(path)) return;
    strcpy(dot, ".lrc");

    FILE *file = fopen(path, "rb");
    if (!file) return;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);
    if (size <= 0) {
        fclose(file);
        return;
    }
    if (size > LRC_MAX_BYTES) size = LRC_MAX_BYTES;

    lrc_blob = heap_caps_malloc((size_t)size + 1, MALLOC_CAP_SPIRAM);
    lrc_text = heap_caps_malloc(sizeof(*lrc_text) * LRC_MAX_LINES, MALLOC_CAP_SPIRAM);
    lrc_time = heap_caps_malloc(sizeof(*lrc_time) * LRC_MAX_LINES, MALLOC_CAP_SPIRAM);
    if (!lrc_blob || !lrc_text || !lrc_time) {
        lyric_unload();
        fclose(file);
        return;
    }
    size_t got = fread(lrc_blob, 1, (size_t)size, file);
    fclose(file);
    lrc_blob[got] = 0;

    // A UTF-8 BOM would otherwise be pasted onto the first lyric line. Half a
    // BOM (a truncated .lrc) must not advance the cursor past the buffer.
    size_t skip = (got >= 3 && (unsigned char)lrc_blob[0] == 0xef &&
                   (unsigned char)lrc_blob[1] == 0xbb && (unsigned char)lrc_blob[2] == 0xbf) ? 3 : 0;
    char *cursor = lrc_blob + skip;
    while (*cursor && lrc_count < LRC_MAX_LINES) {
        char *line = cursor;
        char *end = strchr(cursor, '\n');
        if (end) {
            *end = 0;
            cursor = end + 1;
        } else cursor += strlen(cursor);
        size_t length = strlen(line);
        while (length && (line[length - 1] == '\r' || line[length - 1] == ' ')) line[--length] = 0;

        uint32_t stamps[8];
        int found = 0;
        const char *rest = line;
        uint32_t value;
        while (found < 8 && lyric_stamp(rest, &value, &rest)) stamps[found++] = value;
        if (!found || !*rest) continue;  // [ti:] / [ar:] metadata or an empty line
        for (int i = 0; i < found && lrc_count < LRC_MAX_LINES; ++i) {
            lrc_time[lrc_count] = stamps[i];
            lrc_text[lrc_count] = rest;
            ++lrc_count;
        }
    }

    // Most files are already ordered, so insertion sort is close to linear.
    for (int i = 1; i < lrc_count; ++i)
        for (int j = i; j > 0 && lrc_time[j - 1] > lrc_time[j]; --j) lyric_swap(j - 1, j);

    ESP_LOGI(TAG, "lyrics %s: %d lines", path, lrc_count);
    if (lrc_count && lyric_hint) lv_label_set_text(lyric_hint, "");
    if (!lrc_count) lyric_unload();
}

static void lyric_apply(uint32_t elapsed_ms)
{
    if (!lrc_count) return;
    int index = -1;
    for (int i = 0; i < lrc_count; ++i) {
        if (lrc_time[i] <= elapsed_ms) index = i;
        else break;
    }
    if (index == lrc_shown) return;
    lrc_shown = index;
    if (lyric_prev) lv_label_set_text(lyric_prev, index > 0 ? lrc_text[index - 1] : "");
    if (lyric_now) lv_label_set_text(lyric_now, index >= 0 ? lrc_text[index] : "");
    if (lyric_next)
        lv_label_set_text(lyric_next, index + 1 < lrc_count ? lrc_text[index + 1] : "");
}

static void music_view_apply(void)
{
    if (!music_stage) return;
    lv_obj_t *views[3] = { cover_view, spectrum_view, lyric_view };
    for (int i = 0; i < 3; ++i) {
        if (!views[i]) continue;
        if (i == music_view) lv_obj_remove_flag(views[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(views[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 3; ++i)
        if (view_dots[i])
            lv_obj_set_style_bg_color(view_dots[i],
                lv_color_hex(i == music_view ? ACCENT_MUSIC : 0x39434f), 0);
    if (view_badge)
        lv_label_set_text(view_badge, music_view == VIEW_COVER ? "封面"
                        : music_view == VIEW_SPECTRUM ? "频谱" : "歌词");
    if (music_view == VIEW_SPECTRUM && spec_area) lv_obj_invalidate(spec_area);
    lv_obj_invalidate(music_stage);
}

static void music_stage_clicked(lv_event_t *event)
{
    music_view = (music_view + 1) % 3;
    music_view_apply();
    ESP_LOGI(TAG, "music stage view=%d", music_view);
}

static void show_music(int index)
{
    recording_session = is_recording(files[index].path);
    bool entering = !overlay;
    photo_prefetch_forget();   // a clip or track needs the PSRAM instead
    // Same rule as photos and clips: the folder of the track you opened is the
    // folder 下一首/上一首 walks inside when "单文件夹" is on.
    range_from_index(index);
    selected = index;
    current_kind = MEDIA_MUSIC;
    create_overlay(NULL);
    // A track needs this PSRAM as much as a clip does. Only the clip path used to
    // give the decoded photos back, so going from the album straight to a song
    // kept up to 6 MB of cache and the enlarged copy resident.
    photo_release();
    photo_cache_clear();
    photo_detail_drop();
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x101419), 0);
    music_started=false;
    atomic_store(&audio_event,AUDIO_PLAYER_CALLBACK_EVENT_IDLE);
    atomic_store(&music_invalid, false);
    atomic_store(&music_elapsed_us, 0);
    player_heading(overlay, "音乐", ACCENT_MUSIC, NULL);
    make_button(overlay, music_mode_names[media_settings_music_mode()], 171, 15, 111, music_mode_clicked, 0);
    icon_button(overlay, LV_SYMBOL_LIST, 402, 15, 42, 0x252b33, 0xf0f3f8, playlist_open, 0);
    music_duration_ms = media_music_info(files[index].path, files[index].bytes, &music_cover);
    char title[PATH_LENGTH], ordinal[24];
    display_name(index, title, sizeof(title));
    track_count(index, ordinal, sizeof(ordinal));
    lv_obj_t *name = make_label(overlay, title, 66, 440);
    style_filename(name, &ui_font_24);
    lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);
    play_label = make_label(overlay, ordinal, 96, 440);
    lv_obj_set_style_text_font(play_label, &ui_font_16, 0);
    lv_obj_set_style_text_color(play_label, lv_color_hex(0xaeb6c4), 0);
    lv_obj_remove_flag(play_label, LV_OBJ_FLAG_CLICKABLE);

    // One shared stage. Tapping it cycles the three views; the hidden ones are
    // not drawn at all, so the analyser gets the full area instead of a sliver.
    music_stage = make_layer(overlay, STAGE_X, STAGE_Y, STAGE_W, STAGE_H,
                             0x161d27, LV_OPA_COVER);
    lv_obj_set_style_radius(music_stage, 20, 0);
    lv_obj_set_style_border_width(music_stage, 1, 0);
    lv_obj_set_style_border_color(music_stage, lv_color_hex(0x283342), 0);
    lv_obj_set_style_clip_corner(music_stage, true, 0);
    lv_obj_add_flag(music_stage, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(music_stage, LV_OBJ_FLAG_GESTURE_BUBBLE);
    ui_input_attach(music_stage);
    lv_obj_add_event_cb(music_stage, music_stage_clicked, LV_EVENT_CLICKED, NULL);

    cover_view = make_layer(music_stage, 0, 0, STAGE_W, STAGE_H, 0, LV_OPA_TRANSP);
    spectrum_view = make_layer(music_stage, 0, 0, STAGE_W, STAGE_H, 0, LV_OPA_TRANSP);
    lyric_view = make_layer(music_stage, 0, 0, STAGE_W, STAGE_H, 0, LV_OPA_TRANSP);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *view = i == 0 ? cover_view : i == 1 ? spectrum_view : lyric_view;
        lv_obj_remove_flag(view, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(view, LV_OBJ_FLAG_GESTURE_BUBBLE);
    }

    // View 1: cover art, now large enough to be the visual centre of the page.
    lv_obj_t *cover = make_layer(cover_view, 146, 8, 140, 140, 0x232b35, LV_OPA_COVER);
    lv_obj_set_style_radius(cover, 24, 0);
    lv_obj_set_style_border_width(cover, 2, 0);
    lv_obj_set_style_border_color(cover, lv_color_hex(ACCENT_MUSIC), 0);
    lv_obj_set_style_clip_corner(cover, true, 0);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    if (music_cover.pixels) {
        lv_obj_t *image = lv_image_create(cover);
        lv_image_set_src(image, &music_cover.descriptor);
        unsigned w = music_cover.descriptor.header.w, h = music_cover.descriptor.header.h;
        lv_image_set_scale(image, 136 * 256 / (w < h ? w : h));
        lv_obj_center(image);
        lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_t *icon = label_at(cover, LV_SYMBOL_AUDIO, 0, 0, &ui_font_28);
        lv_obj_set_style_text_color(icon, lv_color_hex(ACCENT_MUSIC), 0);
        lv_obj_center(icon);
        lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    }

    // View 2: the analyser owns the whole stage, no cover behind it.
    if (!spec_ring) {
        spec_ring = heap_caps_calloc(SPEC_RING, sizeof(int16_t), MALLOC_CAP_SPIRAM);
        atomic_store(&spec_write, 0);
    }
    spec_area = lv_obj_create(spectrum_view);
    lv_obj_remove_style_all(spec_area);
    lv_obj_set_pos(spec_area, 16, 10);
    lv_obj_set_size(spec_area, 400, 132);
    lv_obj_remove_flag(spec_area, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(spec_area, spec_draw, LV_EVENT_DRAW_MAIN, NULL);

    // View 3: three lyric rows. ui_font_chat carries the full CJK block.
    lyric_prev = make_label(lyric_view, "", 8, 400);
    lv_obj_set_style_text_font(lyric_prev, &ui_font_chat, 0);
    lv_obj_set_style_text_color(lyric_prev, lv_color_hex(0x536375), 0);
    lyric_now = make_label(lyric_view, "", 48, 400);
    lv_obj_set_style_text_font(lyric_now, &ui_font_chat, 0);
    lv_obj_set_style_text_color(lyric_now, lv_color_hex(0xe7f3fb), 0);
    lyric_next = make_label(lyric_view, "", 88, 400);
    lv_obj_set_style_text_font(lyric_next, &ui_font_chat, 0);
    lv_obj_set_style_text_color(lyric_next, lv_color_hex(0x6e7d91), 0);
    lyric_hint = make_label(lyric_view, "", 64, 400);
    lv_obj_set_style_text_font(lyric_hint, &ui_font_chat, 0);
    lv_obj_set_style_text_color(lyric_hint, lv_color_hex(0x63768a), 0);
    lv_obj_t *lyric_labels[4] = { lyric_prev, lyric_now, lyric_next, lyric_hint };
    for (int i = 0; i < 4; ++i) lv_obj_remove_flag(lyric_labels[i], LV_OBJ_FLAG_CLICKABLE);

    // A slim footer tells the user the stage is tappable and which view is on.
    lv_obj_t *tip = lv_label_create(music_stage);
    lv_label_set_text(tip, "点击切换");
    lv_obj_set_style_text_font(tip, &ui_font_chat, 0);
    lv_obj_set_style_text_color(tip, lv_color_hex(0x50606f), 0);
    lv_obj_align(tip, LV_ALIGN_BOTTOM_LEFT, 14, -4);
    lv_obj_remove_flag(tip, LV_OBJ_FLAG_CLICKABLE);
    view_badge = lv_label_create(music_stage);
    lv_obj_set_style_text_font(view_badge, &ui_font_chat, 0);
    lv_obj_set_style_text_color(view_badge, lv_color_hex(0x8fb6cf), 0);
    lv_obj_align(view_badge, LV_ALIGN_BOTTOM_RIGHT, -14, -4);
    lv_obj_remove_flag(view_badge, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < 3; ++i) {
        view_dots[i] = lv_obj_create(music_stage);
        lv_obj_remove_style_all(view_dots[i]);
        lv_obj_set_size(view_dots[i], 7, 7);
        lv_obj_set_style_radius(view_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(view_dots[i], LV_OPA_COVER, 0);
        lv_obj_set_pos(view_dots[i], 195 + i * 17, 160);
        lv_obj_remove_flag(view_dots[i], LV_OBJ_FLAG_CLICKABLE);
    }
    music_view_apply();

    music_bar = lv_slider_create(overlay);
    lv_obj_set_pos(music_bar, 48, 308);
    lv_obj_set_size(music_bar, 384, 6);
    lv_slider_set_range(music_bar, 0, music_duration_ms ? music_duration_ms : 1);
    progress_style(music_bar, ACCENT_MUSIC);
    lv_obj_set_ext_click_area(music_bar, 8);
    lv_obj_add_flag(music_bar, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(music_bar, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (music_duration_ms) {
        lv_obj_add_event_cb(music_bar, music_seek, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(music_bar, music_seek, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(music_bar, music_seek, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(music_bar, music_seek, LV_EVENT_PRESS_LOST, NULL);
    } else lv_obj_add_state(music_bar, LV_STATE_DISABLED);
    music_time = label_at(overlay, "0:00", 48, 318, &ui_font_16);
    lv_obj_t *total = label_at(overlay, "—:—", 0, 0, &ui_font_16);
    if (music_duration_ms) label_time(total, music_duration_ms);
    lv_obj_align(total, LV_ALIGN_TOP_RIGHT, -48, 318);
    icon_button(overlay, LV_SYMBOL_PREV, 151, 355, 42, 0x2b333e, 0xf0f3f8, music_control, 3);
    lv_obj_t *play = icon_button(overlay, LV_SYMBOL_PLAY, 210, 346, 60, ACCENT_MUSIC, 0x15281f, music_control, 1);
    music_play_icon = lv_obj_get_child(play, 0);
    icon_button(overlay, LV_SYMBOL_NEXT, 287, 355, 42, 0x2b333e, 0xf0f3f8, music_control, 4);
    label_at(overlay, LV_SYMBOL_VOLUME_MAX, 43, 428, &ui_font_16);
    lv_obj_t *volume_text = label_at(overlay, "", 382, 426, &ui_font_16);
    lv_label_set_text_fmt(volume_text, "音量 %d%%", media_settings_volume());
    lv_obj_t *volume = lv_slider_create(overlay);
    lv_obj_set_pos(volume, 75, 435);
    lv_obj_set_size(volume, 290, 7);
    lv_slider_set_range(volume, 0, 100);
    lv_slider_set_value(volume, media_settings_volume(), LV_ANIM_OFF);
    progress_style(volume, ACCENT_MUSIC);
    lv_obj_set_style_bg_color(volume, lv_color_hex(0xf0f3f8), LV_PART_KNOB);
    lv_obj_set_ext_click_area(volume, 12);
    lv_obj_remove_flag(volume, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(volume, volume_changed, LV_EVENT_VALUE_CHANGED, volume_text);
    lv_obj_add_event_cb(volume, volume_changed, LV_EVENT_RELEASED, volume_text);
    uint32_t start_ms = music_resume_ms;
    music_resume_ms = 0;
    lyric_load(files[index].path);
    start_music_file(index, start_ms);
    if (entering) ui_transition_in(overlay);
}

// A previous clip may still be draining after a switch. The UI must not wait
// indefinitely for the shared codec lock; report the timeout instead so the
// player can retry after the old worker releases it.
static esp_err_t video_audio_configure(uint32_t rate)
{
    return audio_clock_timed(rate, 16, I2S_SLOT_MODE_STEREO, 400);
}
static esp_err_t video_audio_write(const void *data,size_t bytes)
{
    size_t written;
    return audio_write(data, bytes, &written, 200);
}
static void video_audio_mute(bool mute)
{
    audio_mute_timed(mute ? AUDIO_PLAYER_MUTE : AUDIO_PLAYER_UNMUTE, 200);
}

void media_ui_set_video_present(esp_err_t (*present)(const lv_image_dsc_t *, const lv_image_dsc_t *,
                                                    const media_video_hud_t *))
{
    video_present = present;
}

static bool video_hud_visible(void)
{
    return video_controls && !lv_obj_has_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
}

bool media_ui_video_running(void)
{
    return !media_leaving && video_active && video_started && !video_reported && !media_video_paused();
}

// media_ui_video_running() describes a single decoded frame, not a viewing
// session. A pause, a seek, the buffer before the first frame, the switch to
// the next clip and the end-of-play note all clear those transient flags for a
// moment - long enough for the idle timers to fire in the middle of a film.
// Keep the whole player session awake instead: video_active stays set from
// media_video_open() until close_media()/create_overlay() tears the page down.
bool media_ui_video_session(void)
{
    return overlay && current_kind == MEDIA_VIDEO && video_active && !media_leaving;
}

bool media_ui_playback_active(void)
{
    if (media_ui_video_session()) return true;
    // A running slideshow must not be interrupted by the screen timer.
    return overlay && current_kind == MEDIA_PHOTO && auto_play && !photo_paused && !media_leaving;
}

// Listening is playing too: the screen timer used to fire halfway through a
// track and the idle timer would power the board off with the music still
// going. Seeks and the gap between two tracks count as well, so nothing slips
// through while the player is decoding the next file. Deliberately separate
// from media_ui_playback_active(): that one also decides whether a manual
// screen-off may show the clock (AOD), and music should keep doing that.
bool media_ui_music_session(void)
{
    if (media_leaving || !audio_ready) return false;
    // The music page is the only owner of the music stream; a clip's own audio
    // track belongs to the video session above.
    if (!overlay || current_kind != MEDIA_MUSIC) return false;
    if (music_seek_pending || music_dragging) return true;
    return audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING;
}

static void video_show_still(void)
{
    video_previous_plain = false;
    if (displayed_frame && video_image) {
        media_video_prepare_image(displayed_frame);
        lv_image_set_src(video_image,&displayed_frame->image);
        lv_obj_center(video_image);
        lv_obj_remove_flag(video_image,LV_OBJ_FLAG_HIDDEN);
    }
}

static void finish_video_intro(lv_anim_t *animation)
{
    lv_obj_delete(animation->var);
    video_entering = false;
    // A clip opens on a bare picture. The header, timeline and the volume and
    // brightness bars only appear when the viewer taps the frame.
}

static bool start_video_intro(void)
{
    if (!video_entering) return false;
    if (video_intro_frame) return true;
    video_intro_frame = media_video_peek();
    if (!video_intro_frame) {
        video_entering = false;
        return false;
    }
    media_video_prepare_image(video_intro_frame);
    lv_image_set_src(video_image, &video_intro_frame->image);
    lv_obj_center(video_image);
    lv_obj_add_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
    ui_transition_panel_in(overlay, finish_video_intro);
    return true;
}

static void video_show_controls(void)
{
    ESP_LOGI(TAG, "controls shown");
    lv_obj_remove_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
    video_hud_until = esp_timer_get_time() + 4000000;
    video_hud_dirty = true;
    // The saved volume and brightness may have changed while the overlay was hidden.
    video_volume_dirty = true;
    video_brightness_dirty = true;
    if (!media_ui_video_running()) video_show_still();
}

static bool video_snapshot(lv_obj_t *obj, lv_draw_buf_t **pixels)
{
    if (!*pixels) *pixels = lv_snapshot_create_draw_buf(obj, LV_COLOR_FORMAT_RGB565);
    lv_draw_buf_t *buf = *pixels;
    if (!buf || lv_snapshot_take_to_draw_buf(obj, LV_COLOR_FORMAT_RGB565, buf) != LV_RESULT_OK ||
        buf->header.w != lv_obj_get_width(obj) || buf->header.h != lv_obj_get_height(obj)) {
        static unsigned rejected;
        if (++rejected % 20 == 1)
            ESP_LOGW(TAG, "snapshot rejected count=%u obj=%dx%d buf=%dx%d", rejected,
                     (int)lv_obj_get_width(obj), (int)lv_obj_get_height(obj),
                     buf ? (int)buf->header.w : 0, buf ? (int)buf->header.h : 0);
        return false;
    }
    for (unsigned y = 0; y < buf->header.h; ++y)
        lv_draw_sw_rgb565_swap(buf->data + y * buf->header.stride, buf->header.w);
    return true;
}

static void video_update_position(void)
{
    uint32_t pos = media_video_position_us() / 1000;
    uint32_t duration = lv_slider_get_max_value(video_slider);
    if (pos > duration) pos = duration;
    lv_slider_set_value(video_slider, pos, LV_ANIM_OFF);
    label_time(video_time, pos);
}

static void video_refresh_volume(void)
{
    if (video_volume_dirty) {
        video_volume_dirty = !video_snapshot(video_volume, &video_volume_pixels);
        if (!video_volume_dirty) ++video_volume_refreshes;
    }
    if (video_brightness_dirty)
        video_brightness_dirty = !video_snapshot(video_brightness, &video_brightness_pixels);
}

static void video_update_controls(int64_t now, int64_t slack)
{
    if (!video_hud_visible()) return;
    if (now < video_hud_refresh) return;
    bool running = media_ui_video_running();
    // A finger on the volume slider needs far more frames than the idle progress bar.
    int64_t interval = (video_volume_dragging || video_brightness_dragging) ? 33000 : 200000;
    if (running && slack < video_timeline_cost + 1800) {
        // Tight or negative frame margin: keep the small volume layer live so the
        // slider follows the finger, and still refresh the whole overlay now and
        // then so the progress readout cannot freeze for the rest of the clip.
        video_refresh_volume();
        if (now - video_hud_full_at < 800000) {
            video_hud_refresh = now + interval;
            return;
        }
    }
    video_hud_full_at = now;
    video_hud_refresh = now + interval;
    if (!video_dragging) {
        video_update_position();
        video_hud_dirty = true;
    }
    if (!running) return;
    int64_t started = esp_timer_get_time();
    if (video_hud_dirty) video_hud_dirty = !video_snapshot(video_timeline, &video_timeline_pixels);
    video_refresh_volume();
    // Track the snapshot cost with a decaying average. A single slow frame used to
    // raise the estimate above the frame budget, which stopped every later refresh.
    video_timeline_cost = (video_timeline_cost * 7 + (esp_timer_get_time() - started)) / 8;
    if (video_timeline_cost < 1800) video_timeline_cost = 1800;
    if (video_timeline_cost > 12000) video_timeline_cost = 12000;
}

static void video_jump(uint32_t frame, bool paused)
{
    lv_obj_add_flag(video_image, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(video_image, NULL);
    lv_image_cache_drop(NULL);
    displayed_frame = pending_frame = NULL;
    video_previous_plain = false;
    video_started = video_reported = false;
    video_preview = paused;
    video_status_note[0] = 0;
    lv_label_set_text(video_status, "正在定位…");
    lv_label_set_text(video_pause_label, paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    video_show_controls();
    esp_err_t seek_result = media_video_seek(frame, paused);
    if (seek_result != ESP_OK) {
        // The old session was retired rather than left half-stopped. Reopen the
        // clip so the controls do not sit on a permanent "正在定位…" message.
        ESP_LOGW(TAG, "video seek failed: %s", esp_err_to_name(seek_result));
        show_video(selected);
    }
}

// One swipe across the frame moves the playhead by a slice of the clip rather
// than a fixed number of seconds: 10 s is close to the whole of a short clip and
// still needs dozens of swipes on a long one. 10 % of the duration, floored at
// 2 s and capped at 30 s, keeps both ends usable (33 s -> 3.3 s, 85 s -> 8.5 s,
// 6 min and up -> 30 s).
#define VIDEO_SEEK_PERCENT 10
#define VIDEO_SEEK_MIN_MS 2000
#define VIDEO_SEEK_MAX_MS 30000

static int32_t video_seek_amount(int32_t duration)
{
    int32_t step = (int32_t)((int64_t)duration * VIDEO_SEEK_PERCENT / 100);
    if (step < VIDEO_SEEK_MIN_MS) step = VIDEO_SEEK_MIN_MS;
    if (step > VIDEO_SEEK_MAX_MS) step = VIDEO_SEEK_MAX_MS;
    return step;
}

static void video_seek_step(int step)
{
    if (!video_slider || !video_started || video_reported) return;
    int32_t duration = lv_slider_get_max_value(video_slider);
    if (duration <= 0) return;
    int32_t amount = video_seek_amount(duration);
    int64_t target = (int64_t)lv_slider_get_value(video_slider) + (int64_t)step * amount;
    if (target < 0) target = 0;
    if (target > duration) target = duration;
    bool paused = media_video_paused();
    uint32_t frame = media_video_frame_at(&video_info, (uint64_t)target * 1000);
    video_jump(frame, paused);
    lv_slider_set_value(video_slider, (int32_t)target, LV_ANIM_OFF);
    label_time(video_time, (uint32_t)target);
    // No toast here: the frame already sits on the panel, and an extra label
    // would force a full repaint over the video output. The timeline and the
    // time readout are part of the HUD snapshot, so they update for free.
    video_hud_dirty = true;
    ESP_LOGI(TAG, "video seek %s step_ms=%ld target_ms=%lld/%ld",
             step > 0 ? "forward" : "back", (long)amount, (long long)target, (long)duration);
}

// A 10 % jump is useless while the picture is held still and the viewer wants to
// look at the next slice of motion. Paused, one swipe is one frame; the header
// line reports which one, because the timeline is too coarse to tell them apart.
static void video_frame_step(int step)
{
    if (!video_slider || !video_started || video_reported || !video_info.frame_count) return;
    int64_t frame = displayed_frame ? (int64_t)displayed_frame->index :
        (int64_t)media_video_frame_at(&video_info, media_video_position_us());
    frame += step;
    if (frame < 0) frame = 0;
    if (frame > (int64_t)video_info.frame_count - 1) frame = (int64_t)video_info.frame_count - 1;
    video_jump((uint32_t)frame, true);
    uint32_t ms = (uint32_t)(media_video_frame_time(&video_info, (uint32_t)frame) / 1000);
    lv_slider_set_value(video_slider, (int32_t)ms, LV_ANIM_OFF);
    label_time(video_time, ms);
    snprintf(video_status_note, sizeof(video_status_note), "第 %u / %u 帧",
             (unsigned)frame + 1, (unsigned)video_info.frame_count);
    lv_label_set_text(video_status, video_status_note);
    video_hud_dirty = true;
    ESP_LOGI(TAG, "video frame step %+d -> %u/%u", step, (unsigned)frame + 1,
             (unsigned)video_info.frame_count);
}

// Vertical swipe on the frame. Left half is the panel brightness, right half the
// volume, ten points per swipe: the same amount a press on the matching bar
// moves, and small enough that a wrong swipe is easy to undo.
static void video_level_swipe(lv_indev_t *input, int direction)
{
    if (!video_started || video_reported) return;
    lv_point_t point = {0, 0};
    lv_indev_get_point(input, &point);
    if (!video_hud_visible()) video_show_controls();
    if (point.x < 240) {
        int value = display_brightness_get() + direction * 10;
        if (value < 10) value = 10;
        if (value > 100) value = 100;
        if (display_brightness_set(value) == ESP_OK) media_settings_set_brightness(value);
        if (video_brightness_slider) lv_slider_set_value(video_brightness_slider, value, LV_ANIM_OFF);
        if (video_brightness_text) lv_label_set_text_fmt(video_brightness_text, "%d%%", value);
        video_brightness_dirty = true;
        ESP_LOGI(TAG, "video swipe brightness=%d", value);
    } else {
        int value = media_settings_volume() + direction * 10;
        if (value < 0) value = 0;
        if (value > 100) value = 100;
        media_ui_set_volume(value);
        ESP_LOGI(TAG, "video swipe volume=%d", value);
    }
    video_hud_dirty = true;
    video_hud_refresh = 0;
    video_hud_until = esp_timer_get_time() + 4000000;
}

static void video_rate_clicked(lv_event_t *event)
{
    video_rate_index = (uint8_t)((video_rate_index + 1) %
        (sizeof(video_rates) / sizeof(video_rates[0])));
    if (video_rate_label) lv_label_set_text(video_rate_label, video_rate_labels[video_rate_index]);
    media_video_set_rate(video_rates[video_rate_index]);
    video_hud_until = esp_timer_get_time() + 4000000;
    // The pill sits in the bottom strip, which is composited into every frame
    // from a cached copy: refresh it or the new label never reaches the panel.
    if (video_bottom_pixels && media_ui_video_running())
        video_snapshot(video_bottom, &video_bottom_pixels);
    ESP_LOGI(TAG, "video rate %s", video_rate_labels[video_rate_index]);
}

static void video_slider_event(lv_event_t *event){
    lv_event_code_t code = lv_event_get_code(event);
    int32_t ms = lv_slider_get_value(video_slider);
    if (code == LV_EVENT_PRESSED) video_dragging = true;
    else if (code == LV_EVENT_VALUE_CHANGED && video_dragging) {
        label_time(video_time, ms);
        video_hud_dirty = true;
    } else if (code == LV_EVENT_RELEASED && video_dragging) {
        bool paused = media_video_paused();
        video_dragging = false;
        uint32_t frame = media_video_frame_at(&video_info, (uint64_t)ms * 1000);
        video_jump(frame, paused);
    } else if (code == LV_EVENT_PRESS_LOST) {
        video_dragging = false;
        video_hud_until = esp_timer_get_time() + 4000000;
    }
}

static void video_volume_changed(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) video_volume_dragging = true;
    else if (code == LV_EVENT_VALUE_CHANGED || code == LV_EVENT_RELEASED) {
        int value = lv_slider_get_value(lv_event_get_target(event));
        lv_label_set_text_fmt(lv_event_get_user_data(event), "%d%%", value);
        if (code == LV_EVENT_RELEASED) media_ui_set_volume(value);
        video_volume_dirty = true;
    } else if (code == LV_EVENT_PRESS_LOST) {
        int value = media_settings_volume();
        lv_slider_set_value(lv_event_get_target(event), value, LV_ANIM_OFF);
        lv_label_set_text_fmt(lv_event_get_user_data(event), "%d%%", value);
        video_volume_dirty = true;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        video_volume_dragging = false;
        if (video_volume_refreshes)
            ESP_LOGI(TAG, "volume drag value=%d hud repaints=%u", media_settings_volume(),
                     video_volume_refreshes);
        video_volume_refreshes = 0;
    }
    video_hud_until = esp_timer_get_time() + 4000000;
    // Do not make the finger wait for the current throttle window to expire.
    video_hud_refresh = 0;
}

static void video_brightness_changed(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) video_brightness_dragging = true;
    else if (code == LV_EVENT_VALUE_CHANGED || code == LV_EVENT_RELEASED) {
        int value = lv_slider_get_value(lv_event_get_target(event));
        lv_label_set_text_fmt(lv_event_get_user_data(event), "%d%%", value);
        // Applying every value change would compete with the frame writes, so
        // the backlight is updated at most twenty times a second while dragging.
        int64_t now = esp_timer_get_time();
        bool commit = code == LV_EVENT_RELEASED;
        if (commit || now - video_brightness_applied > 50000) {
            video_brightness_applied = now;
            // Only the committed value is written to flash; the throttled steps
            // just move the panel backlight.
            if (display_brightness_set(value) == ESP_OK && commit)
                media_settings_set_brightness(value);
            if (commit) ESP_LOGI(TAG, "brightness drag value=%d", value);
        }
        video_brightness_dirty = true;
    } else if (code == LV_EVENT_PRESS_LOST) {
        int value = display_brightness_get();
        lv_slider_set_value(lv_event_get_target(event), value, LV_ANIM_OFF);
        lv_label_set_text_fmt(lv_event_get_user_data(event), "%d%%", value);
        video_brightness_dirty = true;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) video_brightness_dragging = false;
    video_hud_until = esp_timer_get_time() + 4000000;
    video_hud_refresh = 0;
}

static void video_slider_input(lv_obj_t *slider, int hit_padding)
{
    lv_obj_set_ext_click_area(slider, hit_padding);
    lv_obj_add_flag(slider, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE);
}

void media_ui_video_toggle(void)
{
    if (media_leaving || delete_dialog || !video_active || !video_started) return;
    if (video_reported) { show_video(selected); return; }
    if (media_video_paused()) {
        uint32_t frame = displayed_frame ? displayed_frame->index :
            media_video_frame_at(&video_info, media_video_position_us());
        video_jump(frame, false);
        return;
    }
    media_video_pause(true);
    lv_label_set_text(video_pause_label, LV_SYMBOL_PLAY);
    video_show_controls();
}

static void video_surface_clicked(lv_event_t *event)
{
    if (anim_menu) return;   // release of the long press must not toggle the HUD
    if (!video_started || video_reported) return;
    if (video_hud_visible()) lv_obj_add_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
    else video_show_controls();
}

static void video_control(lv_event_t *event)
{
    if (video_reported) show_video(selected);
    else media_ui_video_toggle();
}

static void show_video(int index)
{
    bool entering = !overlay;
    photo_prefetch_forget();   // video buffers come first
    // "单文件夹" pins the walk to this file's folder, so every swipe,
    // autoplay step and counter from here on stays inside it.
    range_from_index(index);
    selected=index;
    current_kind=MEDIA_VIDEO;
    create_overlay(NULL);
    photo_cache_clear();   // video buffers need the PSRAM back
    photo_detail_drop();
    lv_obj_set_style_bg_color(overlay,lv_color_hex(0x000000),0);
    lv_obj_add_event_cb(overlay,media_gesture,LV_EVENT_GESTURE,NULL);
    if (audio_ready) {
        audio_player_stop();
        if (audio_player_delete()!=ESP_OK) {
            make_label(overlay,"音频资源正在使用，请稍后重试",180,400);
            player_heading(overlay, "视频", ACCENT_VIDEO, NULL);
            return;
        }
        audio_ready=false;
    }
    media_video_audio_t audio={.configure=video_audio_configure,.write=video_audio_write,.mute=video_audio_mute};
    esp_err_t result;
    for (int attempt = 0; attempt < 3; ++attempt) {
        result = media_video_open(files[index].path, audio, &video_info);
        if (result != ESP_ERR_TIMEOUT || attempt == 2) break;
        // The outgoing clip's audio worker still owned the codec for a moment.
        // Its teardown is already bounded; give it a short grace period and
        // retry instead of leaving the user on an error screen.
        ESP_LOGW(TAG, "video audio busy, retrying switch %d", attempt + 1);
        media_video_poll_stop();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (result!=ESP_OK) {
        make_label(overlay,"无法打开视频，请检查文件格式或存储卡",170,400);
        player_heading(overlay, "视频", ACCENT_VIDEO, NULL);
        ESP_LOGW(TAG,"video open failed: %s",esp_err_to_name(result));
        if (entering) ui_transition_panel_in(overlay, NULL);
        return;
    }
    video_active=true;
    video_entering=entering;
    video_reported=false;
    media_video_set_rate(video_rates[video_rate_index]);
    video_image=lv_image_create(overlay);
    lv_obj_add_event_cb(video_image,video_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    lv_obj_center(video_image);
    lv_obj_move_background(video_image);
    video_controls = make_layer(overlay, 0, 0, 480, 480, 0, LV_OPA_TRANSP);
    ui_input_attach(overlay);
    lv_obj_add_event_cb(overlay,video_surface_clicked,LV_EVENT_CLICKED,NULL);
    lv_obj_add_event_cb(overlay,video_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    lv_obj_add_event_cb(video_controls,video_surface_clicked,LV_EVENT_CLICKED,NULL);
    lv_obj_add_event_cb(video_controls,video_long_pressed,LV_EVENT_LONG_PRESSED,NULL);
    video_top = make_layer(video_controls, 0, 0, 480, 66, 0x10141b, LV_OPA_COVER);
    lv_obj_remove_flag(video_top, LV_OBJ_FLAG_CLICKABLE);
    char ordinal[24];
    track_count(index, ordinal, sizeof(ordinal));
    player_heading(video_top, "视频", ACCENT_VIDEO, ordinal);
    grid_entry(video_top, 14, grid_entry_clicked);
    video_bottom = make_layer(video_controls, 0, 361, 480, 119, 0x10141b, LV_OPA_COVER);
    lv_obj_remove_flag(video_bottom, LV_OBJ_FLAG_CLICKABLE);
    video_status = make_label(video_bottom, "正在缓冲…", 0, 390);
    lv_obj_set_style_text_font(video_status, &ui_font_12, 0);
    video_timeline = make_layer(video_bottom, 0, 17, 480, 42, 0x10141b, LV_OPA_COVER);
    lv_obj_remove_flag(video_timeline, LV_OBJ_FLAG_CLICKABLE);
    video_time = label_at(video_timeline, "0:00", 25, 12, &ui_font_16);
    uint32_t duration = (media_video_frame_time(&video_info, video_info.frame_count) + 999) / 1000;
    lv_obj_t *total = label_at(video_timeline, "", 0, 0, &ui_font_16);
    label_time(total, duration);
    lv_obj_align(total, LV_ALIGN_TOP_RIGHT, -25, 12);
    video_slider = lv_slider_create(video_timeline);
    lv_obj_set_pos(video_slider, 88, 22);
    lv_obj_set_size(video_slider, 304, 7);
    lv_slider_set_range(video_slider, 0, duration);
    progress_style(video_slider, ACCENT_VIDEO);
    video_slider_input(video_slider, 13);
    lv_obj_add_event_cb(video_slider, video_slider_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(video_slider, video_slider_event, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(video_slider, video_slider_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(video_slider, video_slider_event, LV_EVENT_PRESS_LOST, NULL);
    video_volume = make_layer(video_controls, 410, 108, 54, 214, 0x10141b, LV_OPA_COVER);
    lv_obj_remove_flag(video_volume, LV_OBJ_FLAG_CLICKABLE);
    make_label(video_volume, LV_SYMBOL_VOLUME_MAX, 11, 54);
    lv_obj_t *volume_text = make_label(video_volume, "", 177, 54);
    video_volume_text = volume_text;
    lv_label_set_text_fmt(volume_text, "%d%%", media_settings_volume());
    lv_obj_t *volume = lv_slider_create(video_volume);
    video_volume_slider = volume;
    lv_obj_set_pos(volume, 23, 46);
    lv_obj_set_size(volume, 8, 122);
    lv_slider_set_range(volume, 0, 100);
    lv_slider_set_value(volume, media_settings_volume(), LV_ANIM_OFF);
    progress_style(volume, ACCENT_VIDEO);
    video_slider_input(volume, 21);
    lv_obj_add_event_cb(volume, video_volume_changed, LV_EVENT_PRESSED, volume_text);
    lv_obj_add_event_cb(volume, video_volume_changed, LV_EVENT_VALUE_CHANGED, volume_text);
    lv_obj_add_event_cb(volume, video_volume_changed, LV_EVENT_RELEASED, volume_text);
    lv_obj_add_event_cb(volume, video_volume_changed, LV_EVENT_PRESS_LOST, volume_text);
    video_brightness = make_layer(video_controls, 16, 108, 54, 214, 0x10141b, LV_OPA_COVER);
    lv_obj_remove_flag(video_brightness, LV_OBJ_FLAG_CLICKABLE);
    make_label(video_brightness, LV_SYMBOL_EYE_OPEN, 11, 54);
    lv_obj_t *brightness_text = make_label(video_brightness, "", 177, 54);
    video_brightness_text = brightness_text;
    lv_label_set_text_fmt(brightness_text, "%d%%", display_brightness_get());
    lv_obj_t *brightness = lv_slider_create(video_brightness);
    video_brightness_slider = brightness;
    lv_obj_set_pos(brightness, 23, 46);
    lv_obj_set_size(brightness, 8, 122);
    lv_slider_set_range(brightness, 10, 100);
    lv_slider_set_value(brightness, display_brightness_get(), LV_ANIM_OFF);
    progress_style(brightness, 0x63cbe2);
    video_slider_input(brightness, 21);
    lv_obj_add_event_cb(brightness, video_brightness_changed, LV_EVENT_PRESSED, brightness_text);
    lv_obj_add_event_cb(brightness, video_brightness_changed, LV_EVENT_VALUE_CHANGED, brightness_text);
    lv_obj_add_event_cb(brightness, video_brightness_changed, LV_EVENT_RELEASED, brightness_text);
    lv_obj_add_event_cb(brightness, video_brightness_changed, LV_EVENT_PRESS_LOST, brightness_text);
    lv_obj_t *pause = icon_button(video_bottom, LV_SYMBOL_PAUSE, 213, 59, 54,
                                  ACCENT_VIDEO, 0x241707, video_control, 0);
    video_pause_label=lv_obj_get_child(pause,0);
    // Speed pill to the right of the play button. It lives in the bottom strip
    // with the rest of the chrome, so it never covers the picture itself.
    lv_obj_t *speed = lv_button_create(video_bottom);
    lv_obj_remove_style_all(speed);
    lv_obj_set_pos(speed, 292, 64);
    lv_obj_set_size(speed, 92, 44);
    lv_obj_set_style_radius(speed, 22, 0);
    lv_obj_set_style_bg_color(speed, lv_color_hex(0x252b33), 0);
    lv_obj_set_style_bg_opa(speed, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(speed, lv_color_hex(0x536075), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(speed, 4);
    ui_input_attach(speed);
    lv_obj_add_event_cb(speed, video_rate_clicked, LV_EVENT_CLICKED, NULL);
    video_rate_label = label_at(speed, video_rate_labels[video_rate_index], 0, 0, &ui_font_20);
    lv_obj_set_style_text_color(video_rate_label, lv_color_hex(0xf0f3f8), 0);
    lv_obj_center(video_rate_label);
    video_hud_until = 0;
    video_hud_refresh = 0;
    video_timeline_cost = 2500;
    // Always start on a clean picture; the first tap brings the controls back.
    lv_obj_add_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
}

void media_ui_show(int kind)
{
    // A retired clip may still be draining a slow card read. It no longer blocks
    // a new page: the teardown is bounded, the codec handover is owned by
    // media_video and the retired buffers are freed when their worker exits.
    media_video_poll_stop();
    pending_kind = 0;
    auto_play=true;
    photo_paused=false;
    current_kind = kind;
    return_to_grid = false;
    // Opening a media type starts on the whole card: the file that gets picked
    // here decides the folder later (range_from_index). Leaving the previous
    // screen's folder in place made random_file() search inside a photo folder
    // for a video, find nothing, and report "暂无对应文件".
    playback_dir[0] = 0;
    // Albums and videos start playing right away with a random file; the grid
    // is an entry on the controls, not the first screen the user has to clear.
    int index = -1;
    music_resume_ms = 0;
    if (kind == MEDIA_MUSIC) {
        recording_session = false;
        uint32_t position = 0;
        index = music_resume_load(&position);
        if (index >= 0) {
            music_resume_ms = position;
            ESP_LOGI(TAG, "music resume %s at %u ms", files[index].path, (unsigned)position);
        }
    }
    if (index < 0) {
        if (kind == MEDIA_MUSIC && media_settings_music_mode() == MUSIC_LIST) {
            for (unsigned i = 0; i < file_count; ++i) {
                if (files[i].kind == kind && !is_recording(files[i].path)) { index = i; break; }
            }
        } else index = random_file(kind);
    }
    if(index>=0) {
        if(kind==MEDIA_PHOTO) show_photo(index);
        else if(kind==MEDIA_VIDEO) show_video(index);
        else show_music(index);
        return;
    }
    show_library_message(kind, !sd_ready || !files ? "存储卡不可用" :
                         "暂无对应文件，请将素材放入存储卡根目录");
}

static void delete_cancel(lv_event_t *event)
{
    lv_obj_delete(delete_dialog);
    delete_dialog = NULL;
    if (delete_resume_video) media_ui_video_toggle();
    if (current_kind == MEDIA_PHOTO && photo_controls) {
        int64_t now = esp_timer_get_time();
        photo_controls_until = now + 4000000;
        photo_next_us = now + photo_delay_us();
    }
}

static void delete_confirm(lv_event_t *event)
{
    int index = (intptr_t)lv_event_get_user_data(event);
    if (!delete_dialog || index != selected || (unsigned)index >= file_count) return;

    // FAT cannot unlink a file while either player still holds it open.
    int kind = files[index].kind;
    if (kind == MEDIA_MUSIC && audio_ready) {
        audio_player_delete();
        audio_ready = false;
    }
    media_ui_close();
    if (unlink(files[index].path) != 0) {
        ESP_LOGW(TAG, "media delete failed: %s errno=%d", file_name(index), errno);
        show_library_message(kind, "删除失败，请检查存储卡后重试");
        return;
    }

    ESP_LOGI(TAG, "media deleted: %s", file_name(index));
    // close_media() above stored the current track before unlinking; drop that
    // record now so the player does not try to resume a file that is gone.
    media_ui_resume_rename(files[index].path, NULL);
    --file_count;
    memmove(&files[index], &files[index + 1], (file_count - index) * sizeof(*files));
    recount_kinds();
    selected = -1;
    media_ui_show(kind);
}

static void delete_clicked(lv_event_t *event)
{
    if (delete_dialog || (unsigned)selected >= file_count) return;
    delete_resume_video = media_ui_video_running();
    if (delete_resume_video) media_ui_video_toggle();
    ESP_LOGI(TAG, "media delete prompt: %s", file_name(selected));

    delete_dialog = make_layer(overlay, 0, 0, 480, 480, 0x000000, LV_OPA_70);
    lv_obj_remove_flag(delete_dialog, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(delete_dialog, delete_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *card = make_layer(delete_dialog, 40, 107, 400, 282, 0x202934, LV_OPA_COVER);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x384554), 0);

    lv_obj_t *heading = make_label(card, "删除当前文件？", 18, 354);
    lv_obj_set_style_text_font(heading, &ui_font_24, 0);
    lv_obj_t *filename = make_layer(card, 23, 72, 354, 77, 0x161e28, LV_OPA_COVER);
    lv_obj_set_style_radius(filename, 10, 0);
    lv_obj_add_flag(filename, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(filename, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(filename, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_t *name = make_label(filename, file_name(selected), 10, 326);
    lv_obj_set_style_text_font(name, &ui_font_chat, 0);
    lv_obj_t *warning = make_label(card, "文件将从存储卡永久删除", 167, 350);
    lv_obj_set_style_text_color(warning, lv_color_hex(0xd8b8b8), 0);
    make_button(card, "取消", 24, 220, 164, delete_cancel, 0);
    lv_obj_t *confirm = make_button(card, "确认删除", 212, 220, 164, delete_confirm, selected);
    lv_obj_set_style_bg_color(confirm, lv_color_hex(0x9e363a), 0);
}

void media_ui_rescan(void)
{
    if (!sd_ready) return;
    media_scan_start();
}

// Register one newly created file instead of walking the whole card. Saving a
// memo used to call media_ui_rescan(), which blocked the main loop (and all
// touch input) for the whole SD traversal.
void media_ui_add_path(const char *path)
{
    if (!path || !sd_ready) return;
    int kind = media_ui_file_kind(path_basename(path));
    if (kind < MEDIA_PHOTO || kind > MEDIA_MUSIC) return;
    struct stat info;
    if (stat(path, &info) || !S_ISREG(info.st_mode)) return;
    uint32_t bytes = info.st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)info.st_size;

    char active_path[PATH_LENGTH] = "";
    if (overlay && selected >= 0 && (unsigned)selected < file_count)
        snprintf(active_path, sizeof(active_path), "%s", files[selected].path);

    unsigned i = 0;
    for (; i < file_count; ++i)
        if (!strcmp(files[i].path, path)) break;
    bool added = false;
    if (i == file_count) {
        if (strlen(path) >= INDEX_PATH_LENGTH) {
            ESP_LOGW(TAG, "index add skip long path: %s", path);
            return;
        }
        if (!reserve_file()) return;
        media_file_t *item = &files[file_count];
        snprintf(item->path, sizeof(item->path), "%s", path);
        item->kind = kind;
        item->bytes = bytes;
        ++file_count;
        if (file_count > 1) qsort(files, file_count, sizeof(*files), compare_files);
        added = true;
    } else {
        files[i].bytes = bytes;
    }
    recount_kinds();
    // Sorting can move the item the player is showing; keep `selected` on it.
    if (added && active_path[0])
        for (unsigned n = 0; n < file_count; ++n)
            if (!strcmp(files[n].path, active_path)) { selected = (int)n; break; }
    ESP_LOGI(TAG, "index add %s bytes=%u count=%u", path, (unsigned)bytes, file_count);
}

const char *media_ui_indexed_path(unsigned index, int *kind)
{
    if (index >= file_count) return NULL;
    if (kind) *kind = files[index].kind;
    return files[index].path;
}

bool media_ui_play_path(const char *path)
{
    media_video_poll_stop();
    // Files created or uploaded since boot, including recorder memos, may not
    // be indexed yet. Both entry paths use the same collection classification.
    media_ui_add_path(path);
    for (unsigned i = 0; i < file_count; ++i) {
        if (strcmp(files[i].path, path)) continue;
        auto_play = false;
        photo_paused = true;
        music_resume_ms = 0;
        return_to_grid = false;
        if (files[i].kind == MEDIA_PHOTO) show_photo(i);
        else if (files[i].kind == MEDIA_VIDEO) show_video(i);
        else show_music(i);
        return true;
    }
    return false;
}

void media_ui_init(esp_codec_dev_handle_t output, bool card_ready)
{
    codec = output;
    sd_ready = card_ready;
    atomic_init(&audio_event, AUDIO_PLAYER_CALLBACK_EVENT_IDLE);
    audio_mutex = xSemaphoreCreateMutex();
    // Guards the decoded-photo table, which the prefetch worker writes to.
    photo_cache_lock = xSemaphoreCreateMutex();
    playback_dir[0] = 0;   // "全部" until a file is opened
    media_ui_rescan();
    ensure_audio_player();
    ESP_LOGI(TAG, "media index ready count=%u capacity=%u audio=%d", file_count, file_capacity, audio_ready);
}

void media_ui_poll(void)
{
    thumb_tool_update();
    if (photo_load_pending[0]) {
        int pending_index = -1;
        for (unsigned i = 0; i < file_count; ++i)
            if (!strcmp(files[i].path, photo_load_pending)) { pending_index = (int)i; break; }
        if (pending_index < 0) {
            char missing_name[PATH_LENGTH];
            snprintf(missing_name, sizeof(missing_name), "%s", path_basename(photo_load_pending));
            photo_load_failure_show(missing_name, ESP_ERR_NOT_FOUND);
        } else if (photo_cache_contains(photo_load_pending)) {
            photo_load_pending[0] = 0;
            photo_begin(pending_index);
        } else if (atomic_load(&photo_prefetch_done_gen) == photo_load_gen) {
            photo_load_failure_show(file_name(pending_index), ESP_FAIL);
        }
    }
    // Publish the completed snapshot on the UI thread. Preserve paths added
    // while scanning (for example, a recording saved during startup).
    if (atomic_load(&scan_state) == 2) {
        char active_path[PATH_LENGTH] = "";
        if (overlay && selected >= 0 && (unsigned)selected < file_count)
            snprintf(active_path, sizeof(active_path), "%s", files[selected].path);
        bool repeat = atomic_exchange(&scan_again, false);
        if (!repeat) {
            for (unsigned i = 0; i < file_count; ++i) {
                if (!scan_result_add(&files[i])) break;
            }
        }
        if (scan_result.count > 1)
            qsort(scan_result.files, scan_result.count, sizeof(*scan_result.files), compare_files);
        media_file_t *old_files = files;
        files = scan_result.files;
        file_count = scan_result.count;
        file_capacity = scan_result.capacity;
        scan_result = (media_scan_result_t){0};
        if (old_files) heap_caps_free(old_files);
        selected = -1;
        if (active_path[0])
            for (unsigned i = 0; i < file_count; ++i)
                if (!strcmp(files[i].path, active_path)) { selected = (int)i; break; }
        recount_kinds();
        atomic_store(&scan_state, 0);
        ESP_LOGI(TAG, "media index published count=%u capacity=%u", file_count, file_capacity);
        if (repeat) media_scan_start();
    }
    if (thumb_batch_waiting_index && atomic_load(&scan_state) == 0) {
        thumb_batch_waiting_index = false;
        if (!file_count) {
            thumb_batch_started = true;
            atomic_store(&thumb_batch_total, 0);
            if (thumb_tool_status) lv_label_set_text(thumb_tool_status, "媒体库中没有图片或视频");
        } else if (!thumb_batch_start() && thumb_tool_status) {
            lv_label_set_text(thumb_tool_status, "没有图片/视频文件，或任务无法启动");
        }
    }
    resume_path_apply();   // always runs, even while a page transition is pending
    if (media_leaving) return;
    // A background decode may have finished; the swap keeps the drawn size, so
    // it only has to happen while a picture is being looked at.
    photo_detail_poll();
    // Persist the playback position once a minute; every pause, track change
    // and page close also stores it. A flash write costs a few milliseconds of
    // the main loop, so it is not something to do every second.
    static int64_t next_resume_save;
    if (current_kind == MEDIA_MUSIC && esp_timer_get_time() >= next_resume_save) {
        next_resume_save = esp_timer_get_time() + 60000000;
        music_resume_save();
    }
    grid_finish_pending_action();
    if (grid) {
        grid_load_next();
        return;
    }
    media_video_poll_stop();
    if (pending_kind) media_ui_show(pending_kind);
    // Keep the selected item fixed while waiting for explicit confirmation.
    if (delete_dialog) return;
    if (photo_error_until_us) {
        if (esp_timer_get_time() < photo_error_until_us) return;
        int next = photo_error_next_index;
        photo_error_until_us = 0;
        photo_error_next_index = -1;
        photo_error_label = NULL;
        if (next >= 0 && (unsigned)next < file_count && next != selected) show_photo(next);
        else back_clicked(NULL);
        return;
    }
    if(overlay && current_kind==MEDIA_PHOTO && photo_controls) {
        int64_t now=esp_timer_get_time();
        lv_indev_t *input=lv_indev_get_next(NULL);
        bool pressed=input && lv_indev_get_state(input)==LV_INDEV_STATE_PRESSED;
        if(!pressed && photo_chrome_visible() && now>photo_controls_until)
            photo_chrome_show(false);
        // The badge times out on its own so no timer has to outlive the overlay.
        if(photo_zoom_badge && !lv_obj_has_flag(photo_zoom_badge,LV_OBJ_FLAG_HIDDEN) &&
           now>photo_zoom_until)
            lv_obj_add_flag(photo_zoom_badge,LV_OBJ_FLAG_HIDDEN);
        // The long-press menu lives inside the overlay, so an automatic slide
        // change would delete it mid-choice. Freeze the slideshow while it is up.
        if(anim_menu) photo_next_us=now+photo_delay_us();
        // Same for a zoomed picture: it is being examined, not browsed.
        if(auto_play && !photo_load_pending[0] && photo_zoom <= 1.0f && !photo_paused && !anim_menu && !photo_swapping && !pressed && !photo_chrome_visible() && now>=photo_next_us) {
            int next = photo_pick_valid() ? photo_next_pick
                                          : (media_settings_photo_sequential() ? neighbour(1)
                                                                              : random_file(MEDIA_PHOTO));
            if (next != selected) show_photo(next);
            else photo_next_us = now + photo_delay_us();
            return;
        }
    }
    if (video_active) {
        if (media_video_error()!=ESP_OK) {
            if (!video_reported) {
                lv_label_set_text(video_status,"播放失败，请检查视频格式与存储卡");
                media_video_log_result();
                video_reported=true;
                media_video_pause(true);
                video_show_controls();
            }
            return;
        }
        if (video_reported) return;
        if (!video_started) {
            if (!media_video_buffered()) return;
            if (start_video_intro()) return;
            if (video_intro_frame) {
                lv_obj_add_flag(video_image, LV_OBJ_FLAG_HIDDEN);
                lv_image_set_src(video_image, NULL);
                lv_image_cache_drop(NULL);
                media_video_prepare_direct(video_intro_frame);
                video_intro_frame = NULL;
            }
            lv_label_set_text(video_status, video_status_note);
            // A note describes the still that is about to be buffered, so it is
            // spent as soon as it has been painted once.
            video_status_note[0] = 0;
            if (!media_video_paused()) {
                video_update_position();
                if (!video_top_pixels) video_snapshot(video_top, &video_top_pixels);
                video_snapshot(video_bottom, &video_bottom_pixels);
                int64_t started = esp_timer_get_time();
                if (video_snapshot(video_timeline, &video_timeline_pixels))
                    video_timeline_cost = LV_MAX(1800, esp_timer_get_time() - started);
                video_volume_dirty = !video_snapshot(video_volume, &video_volume_pixels);
                video_brightness_dirty = !video_snapshot(video_brightness, &video_brightness_pixels);
            }
            if (!media_video_start_if_ready()) return;
            video_started=true;
            if (!video_hud_until) lv_obj_add_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
            video_hud_refresh = 0;
        }
        int64_t now = esp_timer_get_time();
        if (media_ui_video_running() && video_hud_visible() && !video_dragging &&
            !video_volume_dragging && now >= video_hud_until)
            lv_obj_add_flag(video_controls, LV_OBJ_FLAG_HIDDEN);
        if (media_video_paused() && !video_preview) {
            video_update_controls(now, 0);
            return;
        }
        if (!pending_frame) pending_frame=media_video_take();
        // Above 1x the decoder cannot always keep up with the playhead: a
        // 480x480 MJPEG stream tops out around 30 fps here, while 1.5x asks for
        // 36 and 2x for 48. Frames the playhead has already passed are worth
        // dropping, but never the last one in the queue. The reader skips stale
        // frames before it decodes them, so the frame it hands over is routinely
        // a couple of intervals behind; throwing that away as well empties the
        // queue on every pass, and the clip plays as a slideshow (two frames a
        // second on a 63 s clip) while the sound runs on at full speed. Trim to
        // the newest frame instead and put that one up, however late it is.
        while (pending_frame && !video_preview && media_video_queued() > 1 &&
               media_video_position_us() - (int64_t)media_video_frame_time(&video_info, pending_frame->index) >
                   (int64_t)video_info.frame_us * 2) {
            media_video_release(pending_frame);
            media_video_dropped();
            pending_frame = media_video_take();
        }
        if (pending_frame &&
            media_video_position_us()>=(int64_t)media_video_frame_time(&video_info, pending_frame->index)) {
            if (video_preview) {
                displayed_frame = pending_frame;
                pending_frame = NULL;
                video_preview = false;
                video_show_still();
                return;
            }
            int64_t start=esp_timer_get_time();
            media_video_hud_t hud = {.top = video_top_pixels, .bottom = video_bottom_pixels,
                .timeline = video_timeline_pixels, .timeline_y = lv_obj_get_y(video_timeline),
                .volume = video_volume_pixels, .volume_x = lv_obj_get_x(video_volume),
                .volume_y = lv_obj_get_y(video_volume),
                .brightness = video_brightness_pixels,
                .brightness_x = lv_obj_get_x(video_brightness),
                .brightness_y = lv_obj_get_y(video_brightness)};
            bool show_hud = video_hud_visible();
            const lv_image_dsc_t *previous = video_previous_plain && displayed_frame &&
                displayed_frame->pixels_big_endian ? &displayed_frame->image : NULL;
            esp_err_t result = video_present ?
                video_present(&pending_frame->image, previous, show_hud ? &hud : NULL) : ESP_ERR_NOT_SUPPORTED;
            if(result!=ESP_OK) {
                lv_label_set_text(video_status,"画面输出失败，请转换视频后重试");
                video_reported=true;
                video_show_controls();
                return;
            }
            media_video_presented(pending_frame->index,esp_timer_get_time()-start);
            media_video_release(displayed_frame);
            displayed_frame=pending_frame;
            video_previous_plain = !show_hud;
            pending_frame=NULL;
        }
        if (displayed_frame && !media_video_paused()) {
            uint32_t next = displayed_frame->index + 1;
            int64_t deadline = media_video_frame_time(&video_info, next);
            video_update_controls(esp_timer_get_time(), deadline - media_video_position_us());
        }
        if (media_video_finished()) {
            if (video_dragging || video_volume_dragging || video_brightness_dragging) return;
            media_video_log_result();
            // The clip ended, so roll straight into the next one. This is not
            // gated on `auto_play`: that flag describes what the *entry point*
            // asked for, and a clip opened from the file browser or played back
            // right after recording arrives with it cleared. The video screen is
            // a player, so it keeps going regardless - stopping on a "播放完成"
            // panel with the controls pulled up interrupts a playlist for no
            // reason and puts chrome over the picture for nothing. Repeat mode
            // and a card holding a single clip simply reopen the same file.
            int next = video_autoplay_next();
            if (next >= 0) {
                show_video(next);
                return;
            }
            lv_label_set_text(video_status,"播放完成");
            video_reported=true;
        }
        return;
    }
    if (!audio_ready && !music_seek_pending) return;
    audio_player_state_t state = audio_ready ? audio_player_get_state() : AUDIO_PLAYER_STATE_IDLE;
    if(state==AUDIO_PLAYER_STATE_PLAYING) music_started=true;
    bool invalid_music = atomic_load(&music_invalid);
    if(overlay && current_kind==MEDIA_MUSIC && auto_play && !music_dragging && !music_seek_pending &&
        !invalid_music && music_started && state==AUDIO_PLAYER_STATE_IDLE &&
        atomic_load(&audio_event)==AUDIO_PLAYER_CALLBACK_EVENT_IDLE) {
        bool keep_playlist = playlist != NULL;
        show_music(music_next());
        if (keep_playlist) playlist_open(NULL);
        return;
    }
    // The analyser used to be driven by the 250 ms UI refresh below, so its
    // internal 55 ms throttle never mattered and the bars moved at only 4 fps.
    // Give it an independent ~15 fps tick, and only when the view is visible.
    static int64_t next_spec_tick;
    int64_t now = esp_timer_get_time();
    if (spec_area && music_view == VIEW_SPECTRUM && now >= next_spec_tick) {
        next_spec_tick = now + 66000;
        spec_poll(state == AUDIO_PLAYER_STATE_PLAYING);
    }
    // The player caches its output format between tracks. Keep the muted codec
    // configured when idle, otherwise replaying the same format skips reopening it.
    static int64_t next_update;
    if (!play_label || now < next_update) return;
    next_update = now + 250000;
    if (invalid_music)
        lv_label_set_text(play_label, "音频不支持或文件已损坏");
    else {
        bool seeking = state == AUDIO_PLAYER_STATE_PLAYING && atomic_load(&music_skip_us) > 0;
        if (seeking != music_seek_indicator) {
            music_seek_indicator = seeking;
            if (seeking) lv_label_set_text(play_label, "正在定位…");
            else {
                char ordinal[24];
                track_count(selected, ordinal, sizeof(ordinal));
                lv_label_set_text(play_label, ordinal);
            }
        }
    }
    uint32_t elapsed = atomic_load(&music_elapsed_us) / 1000;
    if (music_duration_ms && elapsed > music_duration_ms) elapsed = music_duration_ms;
    if (!music_dragging && music_time) label_time(music_time, elapsed);
    if (!music_dragging && music_bar && music_duration_ms)
        lv_slider_set_value(music_bar, elapsed, LV_ANIM_OFF);
    lyric_apply(elapsed);
    if (music_play_icon)
        lv_label_set_text(music_play_icon, state == AUDIO_PLAYER_STATE_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
}

bool media_ui_active(void)
{
    return overlay != NULL || grid != NULL ||
           (audio_ready && audio_player_get_state() != AUDIO_PLAYER_STATE_IDLE);
}

void media_ui_demo(int kind)
{
    auto_play=false;
    photo_paused=false;
    for (unsigned i = 0; i < file_count; ++i) {
        if (files[i].kind != kind || strncmp(file_name(i), "demo", 4)) continue;
        if (kind == MEDIA_PHOTO) show_photo(i);
        else if (kind == MEDIA_MUSIC) show_music(i);
        else if (kind == MEDIA_VIDEO) show_video(i);
        return;
    }
    media_ui_show(kind);
}

void media_ui_demo_file(const char *name)
{
    auto_play=false;
    photo_paused=false;
    for (unsigned i = 0; i < file_count; ++i) {
        if (strcmp(file_name(i), name)) continue;
        if (files[i].kind == MEDIA_PHOTO) show_photo(i);
        if (files[i].kind == MEDIA_MUSIC) show_music(i);
        if (files[i].kind == MEDIA_VIDEO) show_video(i);
        return;
    }
}

unsigned media_ui_count(int kind)
{
    return kind >= MEDIA_PHOTO && kind <= MEDIA_MUSIC ? kind_counts[kind] : 0;
}

// The boot / shutdown animation is stored as a full path, but the file it points
// at can be moved into a subfolder afterwards. Look the same name up in the index
// so the splash keeps working instead of silently skipping a boot.
const char *media_ui_relocate_path(const char *path)
{
    if (!path || !path[0] || !files) return path ? path : "";
    FILE *probe = fopen(path, "rb");
    if (probe) { fclose(probe); return path; }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    for (unsigned i = 0; i < file_count; ++i) {
        const char *candidate = strrchr(files[i].path, '/');
        candidate = candidate ? candidate + 1 : files[i].path;
        if (!strcmp(candidate, name)) {
            ESP_LOGW(TAG, "animation file moved: %s -> %s", path, files[i].path);
            return files[i].path;
        }
    }
    ESP_LOGW(TAG, "animation file missing: %s", path);
    return path;
}

void media_ui_log_files(void)
{
    ESP_LOGI(TAG, "index count=%u capacity=%u", file_count, file_capacity);
    for (unsigned i = 0; i < file_count; ++i)
        ESP_LOGI(TAG, "index %u kind=%d kib=%u %s", i, files[i].kind,
                 (unsigned)(files[i].bytes >> 10), files[i].path);
}

