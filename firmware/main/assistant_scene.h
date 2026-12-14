#pragma once
#include "assistant_voice.h"
#include "lvgl.h"
void assistant_scene_create(lv_obj_t *parent, lv_event_cb_t clicked);
void assistant_scene_poll(assistant_voice_state_t voice, assistant_emotion_t emotion);
void assistant_scene_close(void);
void assistant_scene_preview(void);
void assistant_scene_visible(bool visible);
