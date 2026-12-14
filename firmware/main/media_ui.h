#pragma once
#include <stdbool.h>
#include "esp_codec_dev.h"
#include "lvgl.h"

enum { MEDIA_PHOTO = 1, MEDIA_VIDEO = 2, MEDIA_MUSIC = 3 };
void media_ui_init(esp_codec_dev_handle_t output, bool card_ready);
void media_ui_rescan(void);
// Incrementally register one new file (no full-card rescan).
void media_ui_add_path(const char *path);
// Keep the resume record in sync when a track is deleted (new_path == NULL)
// or renamed. Safe to call from an LVGL event; the NVS write is deferred.
void media_ui_resume_rename(const char *old_path, const char *new_path);
int media_ui_file_kind(const char *name);
const char *media_ui_indexed_path(unsigned index, int *kind);
bool media_ui_play_path(const char *path);
void media_ui_show(int kind);
void media_ui_poll(void);
void media_ui_thumbnail_tool_open(void);
bool media_ui_thumbnail_busy(void);
bool media_ui_active(void);
void media_ui_demo(int kind);
void media_ui_close(void);
bool media_ui_screen_off(void);
void media_ui_cancel_pending(void);
bool media_ui_prepare_assistant(void);
void media_ui_demo_file(const char *name);
void media_ui_log_files(void);
// Stored animation path, re-pointed at the same file name inside the index
// when the original location no longer exists. Returns `path` unchanged when
// it is readable (or when nothing matches).
const char *media_ui_relocate_path(const char *path);
unsigned media_ui_count(int kind);
void media_ui_video_toggle(void);
// True only while frames are actually being decoded (direct panel writes).
bool media_ui_video_running(void);
// True for the whole time the video player screen is open: buffering, pause,
// seeking, the gap while the next clip opens and the end-of-play note included.
bool media_ui_video_session(void);
// True while a video session or the photo slideshow is playing, so the screen stays on.
bool media_ui_playback_active(void);
// True while the music player is actually playing (or seeking), including the
// background case where the panel is dark but the page is still open.
bool media_ui_music_session(void);
void media_ui_set_volume(int value);
void media_ui_volume_slider(lv_obj_t *parent,int x,int y,int width);
typedef struct {
    const lv_draw_buf_t *top;
    const lv_draw_buf_t *bottom;
    const lv_draw_buf_t *timeline;
    unsigned timeline_y;
    const lv_draw_buf_t *volume;
    unsigned volume_x, volume_y;
    const lv_draw_buf_t *brightness;
    unsigned brightness_x, brightness_y;
} media_video_hud_t;

void media_ui_set_video_present(esp_err_t (*present)(const lv_image_dsc_t *image,
    const lv_image_dsc_t *previous, const media_video_hud_t *hud));

