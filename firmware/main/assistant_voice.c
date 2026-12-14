#include "assistant_voice.h"
#include "assistant_cloud.h"
#include "assistant_mqtt.h"
#include "media_settings.h"
#include "display_control.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "bsp/esp-bsp.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

enum {
    INPUT_RATE = 16000, INPUT_SAMPLES = 960, CHAT_QUEUE_DEPTH = 16,
    // Hands-free turns: stop after a pause, give up when nobody speaks.
    TURN_MAX_FRAMES = 420,        // 25 s hard cap for one utterance
    TURN_SILENCE_FRAMES = 12,     // 720 ms of quiet after speech ends the turn
    TURN_IDLE_FRAMES = 200,       // 12 s without any speech ends the conversation
    // Opening the microphone and applying input gain produces a full-scale pop on
    // the first frames. Those frames are read and dropped instead of being sent,
    // otherwise the pop looks exactly like speech and ends an empty turn.
    WARMUP_FRAMES = 6,            // 360 ms discarded right after the mic opens
    SPEECH_TRIGGER_FRAMES = 2,    // consecutive loud frames that confirm speech
    MIN_SPEECH_FRAMES = 4,        // 240 ms of speech before a pause can end a turn
    // The gate follows the room noise floor instead of a fixed level: a fixed one
    // either misses quiet speech or fires on rumble, depending on the room. These
    // clamps keep it inside the range real speech always crosses.
    GATE_FLOOR_RATIO = 3,         // gate is this many times the noise floor
    GATE_MIN_PEAK = 120,          // quiet room: below this nothing is worth sending
    GATE_MAX_PEAK = 3000,         // noisy room: never let the gate go out of reach
    RESCUE_FLOOR_RATIO = 4,       // end of turn: submit if loudest beat floor this much
    RESCUE_MIN_PEAK = 100,
};
static const char *TAG = "assistant_voice";
static const char *REPLY_TEST_TEXT = "你好小智";
static esp_codec_dev_handle_t output, input;
static atomic_bool busy, cancelled, end_recording;
static atomic_int state;
static atomic_int emotion;
static char binding_code[16];
static bool check_binding;
static assistant_voice_mode_t mode;
static QueueHandle_t transcript;
static uint32_t turn;

typedef struct {
    esp_websocket_client_handle_t client;
    assistant_mqtt_t *mqtt;
    RingbufHandle_t messages;
    atomic_bool connected, failed;
    unsigned assembled;
    uint8_t receive[ASSISTANT_CONTROL_BYTES + 1];
    int protocol, rate, duration;
    char session_id[96];
} session_t;

static void socket_event(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    session_t *session = arg;
    if (event == WEBSOCKET_EVENT_CONNECTED) atomic_store(&session->connected, true);
    if (event == WEBSOCKET_EVENT_ERROR || event == WEBSOCKET_EVENT_DISCONNECTED ||
        event == WEBSOCKET_EVENT_CLOSED) atomic_store(&session->failed, true);
    if (event != WEBSOCKET_EVENT_DATA) return;
    const esp_websocket_event_data_t *packet = data;
    if (packet->op_code >= 8 || !packet->data_len) return;
    if (!packet->payload_offset && packet->op_code) {
        session->assembled = 1;
        session->receive[0] = packet->op_code;
    }
    if (!session->assembled) return;
    if (packet->data_len < 0 ||
        (size_t)packet->data_len > sizeof(session->receive) - session->assembled) {
        if (session->receive[0] != 1) atomic_store(&session->failed, true);
        else ESP_LOGW(TAG, "Oversized JSON message skipped");
        session->assembled = 0;
        return;
    }
    memcpy(session->receive + session->assembled, packet->data_ptr, packet->data_len);
    session->assembled += packet->data_len;
    if (packet->fin && packet->payload_offset + packet->data_len == packet->payload_len) {
        if (xRingbufferSend(session->messages, session->receive, session->assembled, 0) != pdTRUE)
            atomic_store(&session->failed, true);
        session->assembled = 0;
    }
}

static bool connection_failed(session_t *session)
{
    return session->mqtt ? assistant_mqtt_failed(session->mqtt) : atomic_load(&session->failed);
}

// Drop messages left over from the previous turn so a late "tts stop" cannot end
// the next reply before it starts.
static void drain_messages(session_t *session)
{
    if (!session->messages) return;
    size_t size;
    void *item;
    while ((item = xRingbufferReceive(session->messages, &size, 0)) != NULL)
        vRingbufferReturnItem(session->messages, item);
}

static bool open_socket(session_t *session, const assistant_cloud_t *cloud)
{
    session->protocol = cloud->version;
    session->messages = xRingbufferCreateWithCaps(131072, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    if (!session->messages) return false;
    if (!cloud->url[0]) {
        session->mqtt = assistant_mqtt_open(&cloud->mqtt, session->messages);
        if (!session->mqtt) return false;
        session->protocol = 3;
        int64_t deadline = esp_timer_get_time() + 10000000;
        while (!atomic_load(&cancelled) && !connection_failed(session) && esp_timer_get_time() < deadline) {
            if (assistant_mqtt_connected(session->mqtt)) return true;
            vTaskDelay(pdMS_TO_TICKS(25));
        }
        return false;
    }
    char headers[560];
    int length = snprintf(headers, sizeof(headers),
        "Protocol-Version: %d\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
        cloud->version, cloud->device_id, cloud->client_id);
    if (cloud->token[0]) snprintf(headers + length, sizeof(headers) - length,
        "Authorization: %s%s\r\n", strchr(cloud->token, ' ') ? "" : "Bearer ", cloud->token);
    esp_websocket_client_config_t config = {
        .uri = cloud->url,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_reconnect = true,
        .task_stack = 6144,
        .buffer_size = 2048,
        .network_timeout_ms = 6500,
    };
    session->client = esp_websocket_client_init(&config);
    if (!session->client ||
        esp_websocket_register_events(session->client, WEBSOCKET_EVENT_ANY, socket_event, session) != ESP_OK ||
        esp_websocket_client_start(session->client) != ESP_OK) return false;
    int64_t deadline = esp_timer_get_time() + 10000000;
    while (!atomic_load(&cancelled) && !atomic_load(&session->failed) && esp_timer_get_time() < deadline) {
        if (atomic_load(&session->connected)) return true;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    return false;
}

static bool send_text(session_t *session, const char *text)
{
    if (session->mqtt) return assistant_mqtt_send_text(session->mqtt, text);
    size_t size = strlen(text);
    return esp_websocket_client_send_text(session->client, text, size, pdMS_TO_TICKS(2000)) == size;
}

static const char *json_string(const cJSON *json, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

// The chat font is a static glyph subset, so anything outside it renders as a
// placeholder box. Astral-plane code points (emoji, flags, emoji sequences'
// variation selectors and zero-width joiners) can never be covered by a CJK
// subset, so drop them here instead of letting them paint boxes. Returns the
// new length; the buffer is rewritten in place and stays NUL terminated.
static size_t drop_unrenderable(char *buf)
{
    const unsigned char *src = (const unsigned char *)buf;
    unsigned char *dst = (unsigned char *)buf;
    while (*src) {
        int len;
        const unsigned char c = *src;
        if (c < 0x80) len = 1;
        else if ((c & 0xe0) == 0xc0) len = 2;
        else if ((c & 0xf0) == 0xe0) len = 3;
        else if ((c & 0xf8) == 0xf0) len = 4;
        else { ++src; continue; }   // stray continuation byte
        bool complete = true;
        for (int i = 1; i < len; ++i) {
            if (!src[i] || (src[i] & 0xc0) != 0x80) { complete = false; break; }
        }
        if (!complete) { ++src; continue; }
        bool drop = (len == 4);
        if (len == 3) {
            const unsigned cp = ((unsigned)(c & 0x0f) << 12) |
                                ((unsigned)(src[1] & 0x3f) << 6) | (src[2] & 0x3f);
            // U+FE0E/U+FE0F text/emoji presentation, U+200D zero-width joiner.
            if (cp == 0xfe0e || cp == 0xfe0f || cp == 0x200d) drop = true;
        }
        if (!drop) {
            for (int i = 0; i < len; ++i) *dst++ = src[i];
        }
        src += len;
    }
    *dst = '\0';
    return (size_t)(dst - (unsigned char *)buf);
}

static void queue_text(bool user, const char *text)
{
    if (atomic_load(&cancelled)) return;
    if (!transcript || !text[strspn(text, " \t\r\n")]) return;
    assistant_chat_message_t message = {.turn = turn, .user = user};
    // Always keep one byte for the terminator: the truncation branch used to
    // fill all 1536 bytes and leave the string unterminated, and the UTF-8
    // back-off had no lower bound, so a run of continuation bytes wrapped the
    // size_t and memcpy() wrote to an address near SIZE_MAX.
    size_t capacity = sizeof(message.text) - 1;
    size_t raw = strnlen(text, capacity);
    const bool truncated = (raw == capacity);
    memcpy(message.text, text, raw);
    message.text[raw] = '\0';
    size_t length = drop_unrenderable(message.text);
    if (truncated) {
        // Removing emoji shortens the text, so the marker must be placed
        // against the new length. A message made only of emoji can end up
        // shorter than the marker itself.
        const size_t marker = sizeof("…") - 1;
        if (length > marker) {
            length -= marker;
            while (length && ((unsigned char)message.text[length] & 0xc0) == 0x80) --length;
            memcpy(message.text + length, "…", sizeof("…"));
        } else {
            message.text[0] = '\0';
        }
    }
    if (xQueueSend(transcript, &message, 0) != pdTRUE)
        ESP_LOGW(TAG, "Chat queue is full");
    else
        ESP_LOGI(TAG, "Chat %s bytes=%u", user ? "user" : "assistant", (unsigned)strlen(message.text));
}

static void queue_reply_text(const cJSON *json, const char *type, const char *event)
{
    if(!strcmp(type,"llm") && json_string(json,"emotion")[0]) {
        const char *name=json_string(json,"emotion");
        assistant_emotion_t value=ASSISTANT_EMOTION_NEUTRAL;
        if(!strcmp(name,"happy") || !strcmp(name,"laughing") || !strcmp(name,"funny") ||
           !strcmp(name,"loving") || !strcmp(name,"confident"))value=ASSISTANT_EMOTION_HAPPY;
        else if(!strcmp(name,"sad") || !strcmp(name,"crying") || !strcmp(name,"embarrassed"))value=ASSISTANT_EMOTION_SAD;
        else if(!strcmp(name,"surprised") || !strcmp(name,"shocked"))value=ASSISTANT_EMOTION_SURPRISED;
        else if(!strcmp(name,"angry"))value=ASSISTANT_EMOTION_ANGRY;
        atomic_store(&emotion,value);
    }
    if (!strcmp(type, "stt")) queue_text(true, json_string(json, "text"));
    else if (!strcmp(type, "tts") && !strcmp(event, "sentence_start"))
        queue_text(false, json_string(json, "text"));
}

// The MCP handler runs on the voice task. Touching the panel bus or the codec
// from there races with the LVGL task and used to abort on a DMA timeout, so the
// request is queued and applied by the main loop instead.
static atomic_int pending_volume = -1, pending_brightness = -1;

bool assistant_voice_take_setting(int *volume, int *brightness)
{
    int queued_volume = atomic_exchange(&pending_volume, -1);
    int queued_brightness = atomic_exchange(&pending_brightness, -1);
    if (queued_volume < 0 && queued_brightness < 0) return false;
    if (volume) *volume = queued_volume;
    if (brightness) *brightness = queued_brightness;
    return true;
}

static const char mcp_tools[] =
    "{\"tools\":["
    "{\"name\":\"self.get_device_status\",\"description\":\"读取当前音量和屏幕亮度，用于相对调节\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
    "{\"name\":\"self.audio_speaker.set_volume\",\"description\":\"设置设备音量百分比\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"volume\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100}},\"required\":[\"volume\"]}},"
    "{\"name\":\"self.screen.set_brightness\",\"description\":\"设置屏幕亮度百分比\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"brightness\":{\"type\":\"integer\",\"minimum\":10,\"maximum\":100}},\"required\":[\"brightness\"]}}]}";

static void handle_mcp(session_t *session, const cJSON *message, bool speaker_open)
{
    const cJSON *request = cJSON_GetObjectItemCaseSensitive(message, "payload");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request, "id");
    if (!cJSON_IsNumber(id) && !cJSON_IsString(id)) return;
    const char *method = json_string(request, "method");
    cJSON *result = NULL;
    int error = -32601;
    if (!strcmp(method, "initialize")) {
        ESP_LOGI(TAG, "MCP initialize");
        result = cJSON_Parse("{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},"
                             "\"serverInfo\":{\"name\":\"amoled-media\",\"version\":\"1.0\"}}");
    } else if (!strcmp(method, "tools/list")) {
        ESP_LOGI(TAG, "MCP tools/list");
        result = cJSON_Parse(mcp_tools);
    } else if (!strcmp(method, "tools/call")) {
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(request, "params");
        const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
        const char *name = json_string(params, "name");
        bool volume = !strcmp(name, "self.audio_speaker.set_volume");
        bool brightness = !strcmp(name, "self.screen.set_brightness");
        char content[128];
        error = -32602;
        if (!strcmp(name, "self.get_device_status")) {
            snprintf(content, sizeof(content), "{\"audio_speaker\":{\"volume\":%d},\"screen\":{\"brightness\":%d}}",
                     media_settings_volume(), media_settings_brightness());
            error = 0;
        } else if (volume || brightness) {
            const cJSON *value = cJSON_GetObjectItemCaseSensitive(args, volume ? "volume" : "brightness");
            if (cJSON_IsNumber(value) && value->valuedouble == value->valueint &&
                value->valueint >= (volume ? 0 : 10) && value->valueint <= 100) {
                int percent = value->valueint;
                // Queue only: the main loop owns the panel bus and the codec.
                if (volume) atomic_store(&pending_volume, percent);
                else atomic_store(&pending_brightness, percent);
                bool applied = true;
                (void)speaker_open;
                snprintf(content, sizeof(content), "%s %d%%", volume ? "音量" : "亮度", percent);
                error = applied ? 0 : -32603;
            }
        }
        if (!error) {
            result = cJSON_Parse("{\"content\":[{\"type\":\"text\"}],\"isError\":false}");
            cJSON *item = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(result, "content"), 0);
            cJSON_AddStringToObject(item, "text", content);
            ESP_LOGI(TAG, "MCP applied %s", name);
        }
    }
    cJSON *reply = cJSON_CreateObject();
    if (!reply) { cJSON_Delete(result); return; }
    cJSON_AddStringToObject(reply, "session_id", session->session_id);
    cJSON_AddStringToObject(reply, "type", "mcp");
    cJSON *payload = cJSON_AddObjectToObject(reply, "payload");
    cJSON_AddStringToObject(payload, "jsonrpc", "2.0");
    cJSON_AddItemToObject(payload, "id", cJSON_Duplicate(id, true));
    if (result) cJSON_AddItemToObject(payload, "result", result);
    else {
        cJSON *detail = cJSON_AddObjectToObject(payload, "error");
        cJSON_AddNumberToObject(detail, "code", error ? error : -32603);
        cJSON_AddStringToObject(detail, "message", "Unsupported request or invalid arguments");
    }
    char *wire = cJSON_PrintUnformatted(reply);
    if (wire) send_text(session, wire);
    cJSON_free(wire);
    cJSON_Delete(reply);
}

static bool receive_hello(session_t *session)
{
    char hello[220];
    const char *transport = session->mqtt ? "udp" : "websocket";
    snprintf(hello, sizeof(hello),
        "{\"type\":\"hello\",\"version\":%d,\"transport\":\"%s\",\"features\":{\"mcp\":true},"
        "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":60}}",
        session->protocol, transport);
    if (!send_text(session, hello)) return false;
    int64_t deadline = esp_timer_get_time() + 9000000;
    while (!atomic_load(&cancelled) && !connection_failed(session) && esp_timer_get_time() < deadline) {
        size_t size;
        uint8_t *message = xRingbufferReceive(session->messages, &size, pdMS_TO_TICKS(100));
        if (!message) continue;
        cJSON *json = message[0] == 1 ? cJSON_ParseWithLength((const char *)message + 1, size - 1) : NULL;
        bool hello_received = !strcmp(json_string(json, "type"), "hello") &&
                              !strcmp(json_string(json, "transport"), transport);
        if (hello_received) {
            const char *id = json_string(json, "session_id");
            const cJSON *audio = cJSON_GetObjectItemCaseSensitive(json, "audio_params");
            const cJSON *rate = cJSON_GetObjectItemCaseSensitive(audio, "sample_rate");
            const cJSON *duration = cJSON_GetObjectItemCaseSensitive(audio, "frame_duration");
            if (strlen(id) >= sizeof(session->session_id)) hello_received = false;
            else strcpy(session->session_id, id);
            session->rate = cJSON_IsNumber(rate) ? rate->valueint : 24000;
            session->duration = cJSON_IsNumber(duration) ? duration->valueint : 60;
            if (hello_received && session->mqtt)
                hello_received = *id && assistant_mqtt_open_audio(session->mqtt, json);
        }
        cJSON_Delete(json);
        vRingbufferReturnItem(session->messages, message);
        if (hello_received)
            return session->rate == 8000 || session->rate == 12000 || session->rate == 16000 ||
                   session->rate == 24000 || session->rate == 48000;
    }
    return false;
}

static bool send_session_message(session_t *session, const char *type, const char *listen_state)
{
    cJSON *json = cJSON_CreateObject();
    if (!json) return false;
    bool valid = cJSON_AddStringToObject(json, "type", type) &&
                 cJSON_AddStringToObject(json, "session_id", session->session_id);
    if (listen_state) {
        valid = valid && cJSON_AddStringToObject(json, "state", listen_state);
        if (!strcmp(listen_state, "start"))
            valid = valid && cJSON_AddStringToObject(json, "mode", "manual");
        if (!strcmp(listen_state, "detect"))
            valid = valid && cJSON_AddStringToObject(json, "text", REPLY_TEST_TEXT);
    }
    char *text = valid ? cJSON_PrintUnformatted(json) : NULL;
    bool sent = text && send_text(session, text);
    cJSON_free(text);
    cJSON_Delete(json);
    return sent;
}

static bool open_codec(esp_codec_dev_handle_t codec, unsigned rate)
{
    esp_codec_dev_sample_info_t format = {
        .sample_rate = rate, .bits_per_sample = 16, .channel = 2,
    };
    return esp_codec_dev_open(codec, &format) == ESP_CODEC_DEV_OK;
}

static bool send_audio(session_t *session, uint8_t *encoded, unsigned size, uint32_t timestamp)
{
    if (session->mqtt) return assistant_mqtt_send_audio(session->mqtt, encoded, size, timestamp);
    uint8_t *packet = encoded;
    if (session->protocol == 2) {
        packet -= 16;
        const uint8_t header[16] = {
            0, 2, 0, 0, 0, 0, 0, 0,
            timestamp >> 24, timestamp >> 16, timestamp >> 8, timestamp,
            size >> 24, size >> 16, size >> 8, size,
        };
        memcpy(packet, header, sizeof(header));
        size += sizeof(header);
    } else if (session->protocol == 3) {
        packet -= 4;
        packet[0] = packet[1] = 0;
        packet[2] = size >> 8;
        packet[3] = size;
        size += 4;
    }
    // A 2 s write deadline was too tight: the Wi-Fi modem occasionally stalls for
    // that long on the first burst after a connection is set up, which aborted an
    // otherwise healthy turn. Give the transport more room before giving up.
    return esp_websocket_client_send_bin(session->client, (const char *)packet, size,
                                         pdMS_TO_TICKS(6000)) == size;
}

static bool capture_audio(session_t *session, int16_t *local_recording, unsigned frames,
                          bool auto_stop, bool *heard)
{
    int16_t *pcm = heap_caps_malloc(INPUT_SAMPLES * 2 * sizeof(*pcm), MALLOC_CAP_INTERNAL);
    uint8_t *encoded = malloc(1292);
    void *encoder = NULL, *local_decoder = NULL;
    bool opened = false, result = false, speech = false;
    unsigned count = 0, silence = 0, idle = 0, loud = 0, speech_frames = 0;
    int peak[2] = {0}, loudest = 0, floor = -1;
    esp_opus_enc_config_t config = ESP_OPUS_ENC_CONFIG_DEFAULT();
    config.sample_rate = INPUT_RATE;
    config.channel = 1;
    config.bitrate = 24000;
    config.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    if (!pcm || !encoded || esp_opus_enc_open(&config, sizeof(config), &encoder) != ESP_AUDIO_ERR_OK) goto done;
    if (!session) {
        esp_opus_dec_cfg_t decoder_config = {
            .sample_rate = INPUT_RATE, .channel = 1, .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS,
        };
        if (esp_opus_dec_open(&decoder_config, sizeof(decoder_config), &local_decoder) != ESP_AUDIO_ERR_OK) goto done;
    }
    opened = open_codec(input, INPUT_RATE);
    if (!opened) goto done;
    if (esp_codec_dev_set_in_gain(input, 24.0f) != ESP_CODEC_DEV_OK) goto done;
    // Swallow the click produced by opening the microphone and setting gain, so it
    // is neither sent upstream nor mistaken for the user starting to talk.
    for (unsigned i = 0; i < WARMUP_FRAMES; ++i) {
        if (atomic_load(&cancelled)) goto done;
        if (esp_codec_dev_read(input, pcm, INPUT_SAMPLES * 2 * sizeof(*pcm)) != ESP_CODEC_DEV_OK) goto done;
    }
    if (atomic_load(&cancelled)) goto done;
    if (session && !send_session_message(session, "listen", "start")) goto done;
    atomic_store(&state, session ? ASSISTANT_VOICE_LISTENING : ASSISTANT_VOICE_TESTING);
    for (; count < frames && !atomic_load(&cancelled) && !atomic_load(&end_recording); ++count) {
        if (esp_codec_dev_read(input, pcm, INPUT_SAMPLES * 2 * sizeof(*pcm)) != ESP_CODEC_DEV_OK) goto done;
        if (atomic_load(&cancelled)) goto done;
        int frame_peak = 0;
        for (unsigned i = 0; i < INPUT_SAMPLES; ++i) {
            int left = pcm[2 * i], right = pcm[2 * i + 1];
            if (abs(left) > peak[0]) peak[0] = abs(left);
            if (abs(right) > peak[1]) peak[1] = abs(right);
            if (abs(left) > frame_peak) frame_peak = abs(left);
            pcm[i] = left;
        }
        if (frame_peak > loudest) loudest = frame_peak;
        // Track the room noise floor from the frames the gate rejects, then put the
        // gate a fixed multiple above it. Speech never moves the floor, so a long
        // sentence cannot raise the bar against itself.
        if (floor < 0) floor = frame_peak;
        int gate = floor * GATE_FLOOR_RATIO;
        if (gate < GATE_MIN_PEAK) gate = GATE_MIN_PEAK;
        if (gate > GATE_MAX_PEAK) gate = GATE_MAX_PEAK;
        if (frame_peak < gate) {
            if (frame_peak < floor) floor = frame_peak;
            else floor += (frame_peak - floor) / 32;
        }
        esp_audio_enc_in_frame_t in_frame = {.buffer = (uint8_t *)pcm, .len = INPUT_SAMPLES * sizeof(*pcm)};
        esp_audio_enc_out_frame_t out_frame = {.buffer = encoded + 16, .len = 1276};
        if (esp_opus_enc_process(encoder, &in_frame, &out_frame) != ESP_AUDIO_ERR_OK ||
            !out_frame.encoded_bytes) goto done;
        if (session) {
            if (!send_audio(session, out_frame.buffer, out_frame.encoded_bytes, count * 60)) goto done;
        } else {
            esp_audio_dec_in_raw_t raw = {.buffer = out_frame.buffer, .len = out_frame.encoded_bytes};
            esp_audio_dec_out_frame_t frame = {
                .buffer = (uint8_t *)(local_recording + count * INPUT_SAMPLES),
                .len = INPUT_SAMPLES * sizeof(*pcm),
            };
            esp_audio_dec_info_t info;
            if (esp_opus_dec_decode(local_decoder, &raw, &frame, &info) != ESP_AUDIO_ERR_OK ||
                frame.decoded_size != frame.len) goto done;
        }
        // Local end-of-speech detection keeps the hands-free loop moving without
        // waiting for the server or the user to press a button. A single loud frame
        // is not speech: the sample peak also fires on taps, pops and gain changes,
        // so speech needs two loud frames in a row and must last a minimum length
        // before a pause is allowed to close the turn.
        if (auto_stop) {
            if (frame_peak > gate) {
                silence = 0;
                ++loud;
                if (!speech && loud >= SPEECH_TRIGGER_FRAMES) {
                    speech = true;
                    speech_frames = loud;
                    ESP_LOGI(TAG, "Speech starts at frame=%u peak=%d floor=%d gate=%d", count, frame_peak, floor, gate);
                } else if (speech) {
                    ++speech_frames;
                }
            } else {
                loud = 0;
                if (!speech) {
                    // The opening window is a fixed 12 s of waiting for the user to
                    // begin, whatever the room noise is, so a humming room cannot keep
                    // the microphone open until the 25 s cap.
                    if (++idle >= TURN_IDLE_FRAMES) break;
                } else if (frame_peak * 2 < gate && ++silence >= TURN_SILENCE_FRAMES) {
                    if (speech_frames >= MIN_SPEECH_FRAMES) break;
                    // Shorter than a syllable: a false trigger, keep listening
                    // rather than submitting an empty turn to the server.
                    speech = false;
                    silence = speech_frames = 0;
                }
            }
            // One line per 1.2 s while listening. It is the only way to calibrate the
            // gate against a real voice without a debugger attached.
            if ((count % 20) == 0)
                ESP_LOGI(TAG, "Level frame=%u peak=%d loudest=%d floor=%d gate=%d speech=%d",
                         count, frame_peak, loudest, floor, gate, speech);
        }
    }
    result = count > 0 && !atomic_load(&cancelled);
done:
    if (opened) esp_codec_dev_close(input);
    if (encoder) esp_opus_enc_close(encoder);
    if (local_decoder) esp_opus_dec_close(local_decoder);
    free(encoded);
    free(pcm);
    // If the gate never opened but the clip carried far more energy than the room
    // floor, send it anyway. The server transcribes better than this local gate, and
    // dropping a sentence the user actually spoke is worse than an occasional "I did
    // not catch that".
    if (auto_stop && !speech && floor > 0 && loudest > floor * RESCUE_FLOOR_RATIO && loudest > RESCUE_MIN_PEAK) {
        speech = true;
        speech_frames = MIN_SPEECH_FRAMES;
        ESP_LOGI(TAG, "Gate never opened but loudest=%d is above floor=%d; submitting the clip", loudest, floor);
    }
    // A burst that never reached a full utterance is reported as "not heard" so the
    // caller keeps listening instead of waiting for a reply to silence.
    if (speech && speech_frames < MIN_SPEECH_FRAMES) speech = false;
    if (heard) *heard = speech;
    ESP_LOGI(TAG, "Capture complete frames=%u left_peak=%d right_peak=%d loudest=%d speech=%d speech_frames=%u result=%d stack_free=%u",
             count, peak[0], peak[1], loudest, speech, speech_frames, result,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return result;
}

static void stereo_expand(int16_t *pcm, size_t samples)
{
    while (samples) {
        --samples;
        pcm[samples * 2 + 1] = pcm[samples * 2] = pcm[samples];
    }
}

static bool open_speaker(unsigned rate)
{
    if (!open_codec(output, rate)) return false;
    esp_codec_dev_set_out_vol(output, media_settings_volume());
    esp_codec_dev_set_out_mute(output, false);
    return true;
}

static void drain_speaker(void)
{
    if (!atomic_load(&cancelled)) vTaskDelay(pdMS_TO_TICKS(150));
    esp_codec_dev_set_out_mute(output, true);
    esp_codec_dev_close(output);
}

static bool playback_local(void)
{
    enum { FRAMES = 25 };
    int16_t *recording = heap_caps_malloc(FRAMES * INPUT_SAMPLES * sizeof(*recording), MALLOC_CAP_SPIRAM);
    int16_t *pcm = malloc(INPUT_SAMPLES * 2 * sizeof(*pcm));
    bool result = recording && pcm && capture_audio(NULL, recording, FRAMES, false, NULL) &&
                  !atomic_load(&cancelled) && open_speaker(INPUT_RATE);
    if (result) {
        atomic_store(&state, ASSISTANT_VOICE_SPEAKING);
        for (unsigned i = 0; i < FRAMES && !atomic_load(&cancelled); ++i) {
            memcpy(pcm, recording + i * INPUT_SAMPLES, INPUT_SAMPLES * sizeof(*pcm));
            stereo_expand(pcm, INPUT_SAMPLES);
            if (esp_codec_dev_write(output, pcm, INPUT_SAMPLES * 2 * sizeof(*pcm)) != ESP_CODEC_DEV_OK) {
                result = false;
                break;
            }
        }
        drain_speaker();
    }
    free(recording);
    free(pcm);
    return result;
}

static unsigned opus_payload(int version, uint8_t **data, unsigned size)
{
    const uint8_t *packet = *data;
    if (version == 1) return size;
    if (version == 2 && size >= 16 && packet[0] == 0 && packet[1] == 2 && !packet[2] && !packet[3]) {
        uint32_t length = ((uint32_t)packet[12] << 24) | ((uint32_t)packet[13] << 16) |
                          ((uint32_t)packet[14] << 8) | packet[15];
        *data += 16;
        return length == size - 16 ? length : 0;
    }
    if (version == 3 && size >= 4 && !packet[0]) {
        unsigned length = (packet[2] << 8) | packet[3];
        *data += 4;
        return length == size - 4 ? length : 0;
    }
    return 0;
}

static bool play_opus(session_t *session, void *decoder, uint8_t *payload, unsigned length,
                      int16_t *pcm, size_t pcm_bytes, bool *speaker_open)
{
    esp_audio_dec_in_raw_t raw = {.buffer = payload, .len = length};
    esp_audio_dec_out_frame_t frame = {.buffer = (uint8_t *)pcm, .len = pcm_bytes};
    esp_audio_dec_info_t info;
    if (!length || length > 1276 || esp_opus_dec_decode(decoder, &raw, &frame, &info) != ESP_AUDIO_ERR_OK ||
        !frame.decoded_size || frame.decoded_size > pcm_bytes || frame.decoded_size % sizeof(*pcm))
        return false;
    if (!*speaker_open) *speaker_open = open_speaker(session->rate);
    if (!*speaker_open) return false;
    atomic_store(&state, ASSISTANT_VOICE_SPEAKING);
    stereo_expand(pcm, frame.decoded_size / sizeof(*pcm));
    return esp_codec_dev_write(output, pcm, frame.decoded_size * 2) == ESP_CODEC_DEV_OK;
}

static bool playback_reply(session_t *session)
{
    const size_t pcm_bytes = session->rate * 120 / 1000 * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(pcm_bytes * 2, MALLOC_CAP_SPIRAM);
    void *decoder = NULL;
    bool speaker_open = false, done = false;
    unsigned played = 0;
    const int durations[] = {0, 5, 10, 20, 40, 60, 80, 100, 120};
    esp_opus_dec_cfg_t config = {
        .sample_rate = session->rate, .channel = 1,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_INVALID,
    };
    for (unsigned i = 1; i < sizeof(durations) / sizeof(durations[0]); ++i)
        if (durations[i] == session->duration) config.frame_duration = i;
    if (!pcm || esp_opus_dec_open(&config, sizeof(config), &decoder) != ESP_AUDIO_ERR_OK) goto cleanup;

    int64_t deadline = esp_timer_get_time() + 25000000;
    int64_t udp_drain_until = 0;
    uint8_t udp_audio[1276];
    while (!atomic_load(&cancelled) && esp_timer_get_time() < deadline && !done) {
        if (session->mqtt) {
            unsigned length = assistant_mqtt_receive_audio(session->mqtt, udp_audio, sizeof(udp_audio));
            if (play_opus(session, decoder, udp_audio, length, pcm, pcm_bytes, &speaker_open)) {
                ++played;
                deadline = esp_timer_get_time() + 15000000;
                if (udp_drain_until) udp_drain_until = esp_timer_get_time() + 400000;
            }
            if (udp_drain_until && esp_timer_get_time() >= udp_drain_until) {
                done = true;
                break;
            }
        }
        size_t size;
        uint8_t *message = xRingbufferReceive(session->messages, &size,
                                             pdMS_TO_TICKS(session->mqtt ? 15 : 100));
        if (!message) {
            if (connection_failed(session)) break;
            continue;
        }
        if (message[0] == 2) {
            uint8_t *payload = message + 1;
            unsigned length = opus_payload(session->protocol, &payload, size - 1);
            if (play_opus(session, decoder, payload, length, pcm, pcm_bytes, &speaker_open)) {
                ++played;
                deadline = esp_timer_get_time() + 15000000;
            }
        } else if (message[0] == 1) {
            cJSON *json = cJSON_ParseWithLength((const char *)message + 1, size - 1);
            const char *type = json_string(json, "type");
            const char *event = json_string(json, "state");
            bool tts = !strcmp(type, "tts");
            if (!strcmp(type, "mcp")) handle_mcp(session, json, speaker_open);
            queue_reply_text(json, type, event);
            bool stop = tts && !strcmp(event, "stop");
            bool goodbye = !strcmp(type, "goodbye") &&
                           !strcmp(json_string(json, "session_id"), session->session_id);
            if (stop || goodbye) {
                if (session->mqtt) udp_drain_until = esp_timer_get_time() + 400000;
                else done = true;
            }
            cJSON_Delete(json);
        }
        vRingbufferReturnItem(session->messages, message);
    }
cleanup:
    if (speaker_open) drain_speaker();
    if (decoder) esp_opus_dec_close(decoder);
    free(pcm);
    ESP_LOGI(TAG, "Reply playback packets=%u complete=%d", played, done);
    return played && done;
}

static void voice_task(void *arg)
{
    assistant_voice_state_t result = ASSISTANT_VOICE_AUDIO_ERROR;
    assistant_cloud_t *cloud = NULL;
    session_t *session = NULL;
    if (mode == ASSISTANT_VOICE_LOCAL_TEST) {
        result = playback_local() ? ASSISTANT_VOICE_TEST_DONE : ASSISTANT_VOICE_AUDIO_ERROR;
        goto done;
    }
    cloud = heap_caps_calloc(1, sizeof(*cloud), MALLOC_CAP_SPIRAM);
    if (!cloud) goto done;
    assistant_cloud_result_t discovery = assistant_cloud_discover(cloud, check_binding);
    if (atomic_load(&cancelled)) goto done;
    if (discovery == ASSISTANT_CLOUD_BIND) {
        memcpy(binding_code, cloud->code, sizeof(binding_code));
        result = ASSISTANT_VOICE_BINDING;
        goto done;
    }
    if (discovery != ASSISTANT_CLOUD_READY) {
        result = ASSISTANT_VOICE_NETWORK_ERROR;
        if (discovery == ASSISTANT_CLOUD_TIME_ERROR) result = ASSISTANT_VOICE_TIME_ERROR;
        if (discovery == ASSISTANT_CLOUD_UNSUPPORTED) result = ASSISTANT_VOICE_PROTOCOL_ERROR;
        goto done;
    }
    session = heap_caps_calloc(1, sizeof(*session), MALLOC_CAP_SPIRAM);
    result = ASSISTANT_VOICE_NETWORK_ERROR;
    if (!session || !open_socket(session, cloud) || !receive_hello(session)) goto done;
    ESP_LOGI(TAG, "Server hello accepted transport=%s audio_rate=%d",
             session->mqtt ? "mqtt_udp" : "websocket", session->rate);
    if (mode == ASSISTANT_VOICE_PROBE) {
        result = ASSISTANT_VOICE_READY;
        goto done;
    }
    if (mode == ASSISTANT_VOICE_REPLY_TEST) {
        if (send_session_message(session, "listen", "detect")) {
            queue_text(true, REPLY_TEST_TEXT);
            atomic_store(&state, ASSISTANT_VOICE_WAITING);
            if (playback_reply(session)) result = ASSISTANT_VOICE_COMPLETE;
        }
        goto done;
    }
    // Hands-free conversation: after every reply the microphone reopens on its own,
    // so one press of the button covers a whole conversation. The loop ends when the
    // user stops talking for a full turn or cancels from the screen.
    result = ASSISTANT_VOICE_NETWORK_ERROR;
    unsigned silent_turns = 0, spoken_turns = 0;
    for (;;) {
        // Each utterance is its own turn, so a long conversation keeps one bubble
        // per question and one per answer instead of merging them.
        ++turn;
        atomic_store(&end_recording, false);
        drain_messages(session);
        bool heard = false;
        bool captured = capture_audio(session, NULL, TURN_MAX_FRAMES, true, &heard);
        if (atomic_load(&cancelled)) break;
        if (!captured) {
            result = connection_failed(session) ? ASSISTANT_VOICE_NETWORK_ERROR : ASSISTANT_VOICE_AUDIO_ERROR;
            break;
        }
        if (!heard) {
            // Audio has been streamed, but silence is not a submitted utterance.
            // A listen/stop here asks ASR to transcribe noise and can produce
            // phantom words such as "我". Discard this turn on the server.
            if (!send_session_message(session, "abort", NULL)) break;
            // Nothing has been said since the button was pressed, so this is most
            // likely a stray press or a muted microphone: stop instead of making the
            // user wait through a second silent timeout. After a real exchange one
            // retry is allowed, because a missed first syllable is worth forgiving.
            if (!spoken_turns || ++silent_turns >= 2) {
                ESP_LOGI(TAG, "Turn ended without speech (spoken_turns=%u); closing the conversation",
                         spoken_turns);
                result = ASSISTANT_VOICE_COMPLETE;
                break;
            }
            ESP_LOGI(TAG, "Turn ended without speech; listening again");
            continue;
        }
        if (atomic_load(&cancelled)) break;
        if (!send_session_message(session, "listen", "stop")) break;
        ++spoken_turns;
        silent_turns = 0;
        atomic_store(&state, ASSISTANT_VOICE_WAITING);
        if (!playback_reply(session)) break;
        result = ASSISTANT_VOICE_COMPLETE;
        // Let the last syllable leave the speaker before reopening the microphone.
        vTaskDelay(pdMS_TO_TICKS(300));
    }
done:
    if (session) {
        if (atomic_load(&cancelled) && session->session_id[0] && !connection_failed(session))
            send_session_message(session, "abort", NULL);
        if (session->mqtt && session->session_id[0] && !connection_failed(session))
            send_session_message(session, "goodbye", NULL);
        if (session->client) esp_websocket_client_destroy(session->client);
        assistant_mqtt_close(session->mqtt);
        if (session->messages) vRingbufferDeleteWithCaps(session->messages);
        free(session);
    }
    if (cloud) {
        memset(cloud, 0, sizeof(*cloud));
        free(cloud);
    }
    if (atomic_load(&cancelled)) result = ASSISTANT_VOICE_IDLE;
    ESP_LOGI(TAG, "Voice job finished mode=%d result=%d", mode, result);
    atomic_store(&state, result);
    atomic_store(&busy, false);
    vTaskDeleteWithCaps(NULL);
}

void assistant_voice_init(esp_codec_dev_handle_t speaker, esp_codec_dev_handle_t microphone)
{
    output = speaker;
    input = microphone;
    transcript = xQueueCreateWithCaps(CHAT_QUEUE_DEPTH, sizeof(assistant_chat_message_t), MALLOC_CAP_SPIRAM);
    if (!transcript) ESP_LOGE(TAG, "Unable to allocate chat queue");
}

bool assistant_voice_start(assistant_voice_mode_t requested_mode, bool binding)
{
    if (!output || !input || atomic_exchange(&busy, true)) return false;
    check_binding = binding;
    mode = requested_mode;
    // Do not carry a cancelled job's queued text into the next conversation.
    if (transcript) xQueueReset(transcript);
    atomic_store(&emotion,ASSISTANT_EMOTION_NEUTRAL);
    ++turn;
    atomic_store(&cancelled, false);
    atomic_store(&end_recording, false);
    atomic_store(&state, mode == ASSISTANT_VOICE_LOCAL_TEST ? ASSISTANT_VOICE_TESTING : ASSISTANT_VOICE_CONNECTING);
    if (xTaskCreatePinnedToCoreWithCaps(voice_task, "assistant_voice", 32768, NULL, 4, NULL, 1,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) return true;
    atomic_store(&state, ASSISTANT_VOICE_AUDIO_ERROR);
    atomic_store(&busy, false);
    return false;
}

void assistant_voice_end_recording(void) { atomic_store(&end_recording, true); }
void assistant_voice_cancel(void) { atomic_store(&cancelled, true); }
bool assistant_voice_busy(void) { return atomic_load(&busy); }
assistant_voice_state_t assistant_voice_state(void) { return atomic_load(&state); }
assistant_emotion_t assistant_voice_emotion(void) { return atomic_load(&emotion); }
const char *assistant_voice_binding_code(void) { return binding_code; }
bool assistant_voice_next_message(assistant_chat_message_t *message)
{
    if (!transcript) return false;
    while (xQueueReceive(transcript, message, 0) == pdTRUE) {
        if (!atomic_load(&cancelled)) return true;
    }
    return false;
}

void assistant_voice_test_transcript(void)
{
    if (assistant_voice_busy()) return;
    if (transcript) xQueueReset(transcript);
    atomic_store(&cancelled, false);
    static const char *const events[] = {
        "{\"type\":\"stt\",\"text\":\"（本地示例）你好小智，怎么在开发板上看照片？\"}",
        "{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"把照片放入存储卡，再点首页的相册。进入相册后会自动开始轮播。\"}",
        "{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"左右滑动可以换图，轻点画面可以查看文件名、尺寸和大小。\"}",
        "{\"type\":\"stt\",\"text\":\"（本地示例）视频怎么拖动进度？\"}",
        "{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"轻点视频显示进度条，然后把滑块拖到想看的位置。暂停时也可以跳到新的画面。\"}",
        "{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"对话区同样支持上下滑动。上滑回看旧消息，回到底部就能继续看到新回复。\"}",
    };
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        cJSON *json = cJSON_Parse(events[i]);
        const char *type = json_string(json, "type");
        if (!strcmp(type, "stt")) ++turn;
        queue_reply_text(json, type, json_string(json, "state"));
        cJSON_Delete(json);
    }
}
