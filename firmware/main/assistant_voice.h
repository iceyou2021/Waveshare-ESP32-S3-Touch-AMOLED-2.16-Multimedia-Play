#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_codec_dev.h"

typedef enum {
    ASSISTANT_VOICE_IDLE,
    ASSISTANT_VOICE_CONNECTING,
    ASSISTANT_VOICE_BINDING,
    ASSISTANT_VOICE_READY,
    ASSISTANT_VOICE_LISTENING,
    ASSISTANT_VOICE_WAITING,
    ASSISTANT_VOICE_SPEAKING,
    ASSISTANT_VOICE_COMPLETE,
    ASSISTANT_VOICE_TESTING,
    ASSISTANT_VOICE_TEST_DONE,
    ASSISTANT_VOICE_TIME_ERROR,
    ASSISTANT_VOICE_NETWORK_ERROR,
    ASSISTANT_VOICE_PROTOCOL_ERROR,
    ASSISTANT_VOICE_AUDIO_ERROR,
} assistant_voice_state_t;

typedef enum {
    ASSISTANT_VOICE_TALK,
    ASSISTANT_VOICE_PROBE,
    ASSISTANT_VOICE_LOCAL_TEST,
    ASSISTANT_VOICE_REPLY_TEST,
} assistant_voice_mode_t;

typedef enum {
    ASSISTANT_EMOTION_NEUTRAL, ASSISTANT_EMOTION_HAPPY, ASSISTANT_EMOTION_SAD,
    ASSISTANT_EMOTION_SURPRISED, ASSISTANT_EMOTION_ANGRY,
} assistant_emotion_t;
assistant_emotion_t assistant_voice_emotion(void);

enum { ASSISTANT_CHAT_TEXT_BYTES = 1536, ASSISTANT_CONTROL_BYTES = 32768 };
typedef struct {
    uint32_t turn;
    bool user;
    char text[ASSISTANT_CHAT_TEXT_BYTES];
} assistant_chat_message_t;

void assistant_voice_init(esp_codec_dev_handle_t speaker, esp_codec_dev_handle_t microphone);
bool assistant_voice_start(assistant_voice_mode_t mode, bool check_binding);
void assistant_voice_end_recording(void);
void assistant_voice_cancel(void);
bool assistant_voice_busy(void);
assistant_voice_state_t assistant_voice_state(void);
const char *assistant_voice_binding_code(void);
bool assistant_voice_next_message(assistant_chat_message_t *message);
void assistant_voice_test_transcript(void);
// Device settings requested by the assistant over MCP. They are queued by the
// voice task and must be applied from the main loop, which owns the panel bus
// and the audio codec. Returns false when nothing is pending.
bool assistant_voice_take_setting(int *volume, int *brightness);
