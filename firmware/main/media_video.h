#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

typedef struct {
    uint32_t width, height, frame_us, frame_count;
    uint32_t frame_remainder, frame_divisor;
    uint32_t audio_rate, audio_channels, audio_bytes;
} media_video_info_t;

static inline uint64_t media_video_frame_time(const media_video_info_t *info, uint32_t frame)
{
    return (uint64_t)frame * info->frame_us +
           (uint64_t)frame * info->frame_remainder / info->frame_divisor;
}

static inline uint32_t media_video_frame_at(const media_video_info_t *info, uint64_t time_us)
{
    uint64_t estimate = time_us / info->frame_us;
    uint32_t frame = estimate < info->frame_count ? estimate : info->frame_count - 1;
    return frame && media_video_frame_time(info, frame) > time_us ? frame - 1 : frame;
}
typedef struct {
    lv_image_dsc_t image;
    uint32_t index;
    bool pixels_big_endian;
} media_video_frame_t;
typedef struct {
    esp_err_t (*configure)(uint32_t rate);
    esp_err_t (*write)(const void *data, size_t bytes);
    void (*mute)(bool mute);
} media_video_audio_t;

esp_err_t media_video_open(const char *path, media_video_audio_t audio, media_video_info_t *info);
esp_err_t media_video_seek(uint32_t frame, bool paused);
void media_video_stop(void);
void media_video_stop_deferred(void);
void media_video_quiesce(void);
bool media_video_poll_stop(void);
bool media_video_start_if_ready(void);
bool media_video_buffered(void);
media_video_frame_t *media_video_take(void);
// Frames already decoded and waiting for the screen. Dropping a stale frame is
// only safe while this stays above one: trimming the queue down to nothing
// leaves the picture frozen until the next decode lands.
unsigned media_video_queued(void);
media_video_frame_t *media_video_peek(void);
void media_video_release(media_video_frame_t *frame);
void media_video_prepare_image(media_video_frame_t *frame);
void media_video_prepare_direct(media_video_frame_t *frame);
int64_t media_video_position_us(void);
void media_video_pause(bool pause);
bool media_video_paused(void);
// 0.5 .. 2.0. The picture and the PCM both follow the factor, so this is a tape
// speed change: audio keeps its pitch relation to the source, it is not
// time-stretched. The playhead is rebased on every change, so the timeline does
// not jump when the factor moves mid-clip.
void media_video_set_rate(float rate);
float media_video_rate(void);
bool media_video_finished(void);
esp_err_t media_video_error(void);
void media_video_presented(uint32_t index, int64_t time_us);
// One frame was thrown away on purpose because the playhead had already passed
// it. Needed by the speed control: at 2x the decoder tops out below the demanded
// frame rate, and showing every frame would leave the picture behind the sound.
void media_video_dropped(void);
void media_video_log_result(void);
