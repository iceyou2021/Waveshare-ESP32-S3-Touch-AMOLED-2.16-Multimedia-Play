#pragma once
#include <stdbool.h>
typedef enum { MUSIC_RANDOM, MUSIC_LIST, MUSIC_REPEAT, MUSIC_MODE_COUNT } music_mode_t;
// How the player picks the next video after a swipe or when a clip ends.
typedef enum { VIDEO_SEQ, VIDEO_RANDOM, VIDEO_REPEAT, VIDEO_MODE_COUNT } video_mode_t;
// How the next picture enters: hard cut, fade through black, or a side slide.
// Kept as an enum so the settings row can cycle through the names. A scaled
// push-in was dropped: lv_image_set_scale re-renders the whole 480x480 source
// through the software transform path and measured 8-11 fps on this board.
typedef enum { PHOTO_EFFECT_CUT, PHOTO_EFFECT_FADE, PHOTO_EFFECT_SLIDE,
               PHOTO_EFFECT_COUNT } photo_effect_t;
// `code` is the 中国天气网 city id the weather provider is keyed by; latitude
// and longitude are kept because the old provider needed them and the values
// still document which city each row means.
typedef struct { const char *name; float latitude, longitude; const char *code; } weather_city_t;
void media_settings_init(void);
int media_settings_volume(void);
int media_settings_brightness(void);
void media_settings_set_volume(int value);
void media_settings_set_brightness(int value);
music_mode_t media_settings_music_mode(void);
void media_settings_set_music_mode(music_mode_t mode);
int media_settings_photo_interval(void);
void media_settings_cycle_photo_interval(void);
bool media_settings_photo_sequential(void);
void media_settings_set_photo_sequential(bool sequential);
video_mode_t media_settings_video_mode(void);
void media_settings_cycle_video_mode(void);
// Transition played when one picture replaces another (swipe, autoplay or a
// tap in the grid). Applies to the photo viewer only.
photo_effect_t media_settings_photo_effect(void);
void media_settings_cycle_photo_effect(void);
const char *media_settings_photo_effect_name(void);
// Particle gravity well speed, in percent (60 / 100 / 160 / 240).
int media_settings_particle_speed(void);
void media_settings_cycle_particle_speed(void);
const char *media_settings_particle_speed_name(void);
int media_settings_idle_minutes(void);
void media_settings_cycle_idle_minutes(void);
int media_settings_screen_minutes(void);
void media_settings_cycle_screen_minutes(void);
// Sleep timer is deliberately RAM-only: a countdown that survives a power cut
// would fire straight after boot, which is never what the user meant.
int media_settings_sleep_minutes(void);
void media_settings_cycle_sleep_minutes(void);
void media_settings_clear_sleep(void);
unsigned media_settings_sleep_generation(void);
bool media_settings_night_mode(void);
void media_settings_set_night_mode(bool enabled);
const weather_city_t *media_settings_city(void);
void media_settings_cycle_city(void);
int media_settings_city_index(void);
int media_settings_city_count(void);
const char *media_settings_city_name(int index);
void media_settings_set_city_index(int index);
bool media_settings_city_coordinates(const char *code, float *latitude, float *longitude);
// Full SD-card path of the image or AVI shown at power-on / power-off, chosen by
// long-pressing it in the photo or video viewer. The on/off switch keeps the
// choice but mutes it, so turning the animation off does not lose the file.
const char *media_settings_boot_anim(void);
void media_settings_set_boot_anim(const char *path);
const char *media_settings_shutdown_anim(void);
void media_settings_set_shutdown_anim(const char *path);
bool media_settings_boot_anim_on(void);
void media_settings_set_boot_anim_on(bool on);
bool media_settings_shutdown_anim_on(void);
void media_settings_set_shutdown_anim_on(bool on);
// Path to play, or "" when the switch is off / nothing was chosen yet.
const char *media_settings_boot_anim_play(void);
const char *media_settings_shutdown_anim_play(void);
// Image painted behind the home screen, again chosen by long-pressing a photo.
// "" means the plain background colour. The path is what gets stored, not the
// decoded pixels: 480x480 RGB565 would be 450 KB and NVS only has 24 KB.
const char *media_settings_wallpaper(void);
void media_settings_set_wallpaper(const char *path);
// Playback range. false walks every folder on the card; true keeps the player
// inside the folder the current file was opened from (subfolders included).
// Only playback is narrowed - the grid, the playlist and the home counts keep
// listing the whole card.
bool media_settings_folder_only(void);
void media_settings_set_folder_only(bool on);
