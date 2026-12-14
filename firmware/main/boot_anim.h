#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

// Boot / shutdown animation. The configured file is any photo or AVI clip on the
// card, so the same player has to handle both: stills go through LVGL, clips are
// decoded by media_video and written straight to the panel (the UI is not up yet
// at power-on, and it is on its way out at power-off).
//
// Clips are always played without sound. A boot jingle through a 76% speaker is
// not a feature anybody asked for, and the audio path belongs to the player.

// A clip plays to its own end; this is only a safety valve for a file that never
// reports one. Anything shorter finishes early on media_video_finished().
#define BOOT_ANIM_CLIP_LIMIT_MS 10000

// Draws one decoded RGB565 frame, letterboxed to the panel. Must return after
// the transfer is queued, like the video page does.
typedef esp_err_t (*boot_anim_blit_t)(const lv_image_dsc_t *frame);
// Pause / resume the LVGL refresh timer around a direct panel write.
typedef void (*boot_anim_refresh_t)(bool pause);

void boot_anim_init(boot_anim_blit_t blit, boot_anim_refresh_t refresh);
// Plays `path` (empty or NULL means "nothing configured") for at most limit_ms
// and returns true when at least one frame reached the screen.
bool boot_anim_play(const char *path, uint32_t limit_ms);
// True for the clips media_video understands; everything else is decoded as a
// still image.
bool boot_anim_is_video(const char *path);
// File name part of a path, for the settings row and log lines.
const char *boot_anim_name(const char *path);
