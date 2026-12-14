#include "media_video.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum {
    FRAME_SLOTS = 3,
    MAX_JPEG = 256 * 1024,
    // The chunk index grows with the file instead of stopping at a fixed frame
    // count. This bound only exists to reject absurd allocations.
    MAX_CHUNKS = 1000000,
};
typedef struct { uint32_t offset, bytes; } chunk_t;
typedef struct { uint8_t *data; uint32_t bytes,index; } compressed_t;
typedef struct video_t video_t;
struct video_t {
    char path[512];
    media_video_info_t info;
    media_video_audio_t audio;
    chunk_t *video_chunks, *audio_chunks;
    uint32_t video_count, audio_count, video_capacity, audio_capacity;
    uint32_t first_frame;
    uint32_t movi_base, movi_end, idx1_offset, idx1_bytes;
    int video_stream, audio_stream, stream_count;
    uint32_t compression;
    bool audio_valid, indexed;
    media_video_frame_t frames[FRAME_SLOTS];
    compressed_t compressed[FRAME_SLOTS];
    QueueHandle_t free_frames, ready_frames;
    QueueHandle_t free_compressed, ready_compressed;
    EventGroupHandle_t events;
    SemaphoreHandle_t decoder_done, audio_done, reader_done;
    bool decoder_task_created, audio_task_created, reader_task_created;
    atomic_bool abort, pause, decode_eof, audio_eof, read_eof, started;
    atomic_int error;
    // Playback speed in thousandths. Integer so every worker can read it without
    // a lock; 1000 is the untouched 1x path.
    atomic_int rate_milli;
    atomic_llong start_us, pause_at_us, paused_total_us;
    atomic_uint decoded;
    uint32_t shown, late;
    // Written by the reader thread as well, so it has to be atomic.
    atomic_uint dropped;
    // Retired videos stay linked until every worker has really exited. A single
    // slot was enough to lose a clip when one worker took longer than the UI
    // join budget; several can now be in flight at once without blocking a
    // switch.
    video_t *retired_next;
    int64_t retired_us;
    bool retired_warned;
    int64_t decode_sum_us, decode_max_us, present_sum_us, present_max_us;
    int64_t read_sum_us, read_max_us;
    int64_t first_present_us, last_present_us, max_gap_us;
};
static video_t *current, *retired;
static const char *TAG = "video";
// Serialises I2S/codec ownership between successive clips. Without this an old
// audio worker could still write while a new clip reconfigured the codec at a
// different rate, and the UI task would wait forever on the shared audio lock.
static SemaphoreHandle_t video_audio_lock;
static _Atomic(video_t *) audio_owner;

static uint32_t le32(const uint8_t *p) { return p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }
static uint16_t le16(const uint8_t *p) { return p[0] | ((uint16_t)p[1]<<8); }
static bool read_at(FILE *file, uint32_t offset, void *data, size_t size)
{
    return fseek(file, offset, SEEK_SET) == 0 && fread(data, 1, size, file) == size;
}

static bool video_chunk(const video_t *v, const uint8_t *tag)
{
    return v->video_stream >= 0 && v->video_stream < 100 &&
           tag[0] == '0' + v->video_stream / 10 && tag[1] == '0' + v->video_stream % 10 &&
           tag[2] == 'd' && (tag[3] == 'c' || tag[3] == 'b');
}

static bool audio_chunk(const video_t *v, const uint8_t *tag)
{
    return v->audio_stream >= 0 && v->audio_stream < 100 &&
           tag[0] == '0' + v->audio_stream / 10 && tag[1] == '0' + v->audio_stream % 10 &&
           tag[2] == 'w' && tag[3] == 'b';
}

static bool reserve_chunks(video_t *v, bool audio, uint32_t wanted)
{
    uint32_t *capacity = audio ? &v->audio_capacity : &v->video_capacity;
    chunk_t **chunks = audio ? &v->audio_chunks : &v->video_chunks;
    if (wanted <= *capacity) return true;
    uint32_t grown = *capacity ? *capacity : 256;
    while (grown < wanted) grown *= 2;
    if (grown > MAX_CHUNKS) grown = MAX_CHUNKS;
    if (wanted > grown) return false;
    chunk_t *block = heap_caps_realloc(*chunks, (size_t)grown * sizeof(chunk_t), MALLOC_CAP_SPIRAM);
    if (!block) {
        ESP_LOGW(TAG, "chunk index stopped at %u entries: out of PSRAM", *capacity);
        return false;
    }
    *chunks = block;
    *capacity = grown;
    return true;
}

static esp_err_t index_chunk(video_t *v, const uint8_t *tag, uint32_t offset, uint32_t bytes)
{
    if (video_chunk(v, tag)) {
        if (!bytes || bytes > MAX_JPEG || v->video_count >= MAX_CHUNKS) return ESP_ERR_INVALID_SIZE;
        if (!reserve_chunks(v, false, v->video_count + 1)) return ESP_ERR_NO_MEM;
        v->video_chunks[v->video_count++] = (chunk_t){offset, bytes};
    } else if (audio_chunk(v, tag)) {
        if (!v->audio_valid) return ESP_ERR_NOT_SUPPORTED;
        if (v->audio_count >= MAX_CHUNKS || bytes % (v->info.audio_channels * 2))
            return ESP_ERR_INVALID_SIZE;
        if (!reserve_chunks(v, true, v->audio_count + 1)) return ESP_ERR_NO_MEM;
        v->audio_chunks[v->audio_count++] = (chunk_t){offset, bytes};
        v->info.audio_bytes += bytes;
    }
    return ESP_OK;
}

static esp_err_t parse_list(video_t *v, FILE *file, uint32_t begin, uint32_t end,
                             int stream, bool in_movi, unsigned depth, bool headers_only)
{
    if (depth > 6) return ESP_ERR_INVALID_SIZE;
    uint8_t header[64];
    for (uint32_t offset = begin; offset + 8 <= end;) {
        if (!read_at(file, offset, header, 8)) return ESP_FAIL;
        uint32_t bytes = le32(header + 4), payload = offset + 8;
        uint64_t next64 = (uint64_t)payload + bytes + (bytes & 1);
        if (next64 > end || next64 <= offset) return ESP_ERR_INVALID_SIZE;
        uint32_t next = next64;
        if (!memcmp(header, "LIST", 4) && bytes >= 4) {
            uint8_t type[4];
            if (!read_at(file, payload, type, 4)) return ESP_FAIL;
            bool movi = !memcmp(type, "movi", 4);
            if (movi && headers_only) {
                if (!v->movi_base) {
                    v->movi_base = payload;
                    v->movi_end = payload + bytes;
                } else v->movi_end = 0;
                offset = next;
                continue;
            }
            int child_stream = stream;
            if (!memcmp(type, "strl", 4)) child_stream = v->stream_count++;
            bool movie = in_movi || movi;
            if (!memcmp(type,"hdrl",4) || !memcmp(type,"strl",4) || movie) {
                esp_err_t err = parse_list(v, file, payload + 4, payload + bytes,
                                            child_stream, movie, depth + 1, headers_only);
                if (err != ESP_OK) return err;
            }
        } else if (!in_movi && !memcmp(header,"avih",4) && bytes >= 40) {
            if (!read_at(file, payload, header, 40)) return ESP_FAIL;
            v->info.frame_us = le32(header);
            v->info.frame_remainder = 0;
            v->info.frame_divisor = 1;
            v->info.width = le32(header + 32);
            v->info.height = le32(header + 36);
        } else if (!in_movi && !memcmp(header,"strh",4) && bytes >= 48) {
            if (!read_at(file, payload, header, 48)) return ESP_FAIL;
            if (!memcmp(header,"vids",4) && v->video_stream < 0) {
                v->video_stream = stream;
                uint32_t scale = le32(header + 20), rate = le32(header + 24);
                if (scale && rate) {
                    uint64_t period = (uint64_t)scale * 1000000;
                    if (period / rate > UINT32_MAX) return ESP_ERR_NOT_SUPPORTED;
                    v->info.frame_us = period / rate;
                    v->info.frame_remainder = period % rate;
                    v->info.frame_divisor = rate;
                }
            } else if (!memcmp(header,"auds",4) && v->audio_stream < 0) v->audio_stream = stream;
        } else if (!in_movi && !memcmp(header,"strf",4)) {
            if (stream == v->video_stream && bytes >= 20) {
                if (!read_at(file, payload, header, 20)) return ESP_FAIL;
                v->info.width = le32(header + 4);
                v->info.height = le32(header + 8);
                v->compression = le32(header + 16);
            } else if (stream == v->audio_stream && bytes >= 16) {
                if (!read_at(file, payload, header, 16)) return ESP_FAIL;
                v->info.audio_channels = le16(header + 2);
                v->info.audio_rate = le32(header + 4);
                v->audio_valid = le16(header) == 1 && le16(header + 14) == 16 &&
                    (v->info.audio_channels == 1 || v->info.audio_channels == 2) &&
                    v->info.audio_rate >= 8000 && v->info.audio_rate <= 48000;
            }
        } else if (in_movi) {
            esp_err_t err = index_chunk(v, header, payload, bytes);
            if (err != ESP_OK) return err;
        } else if (!depth && !memcmp(header, "idx1", 4)) {
            v->idx1_offset = payload;
            v->idx1_bytes = bytes;
        }
        offset = next;
    }
    return ESP_OK;
}

static bool read_avi_index(video_t *v, FILE *file)
{
    // FFmpeg's single-RIFF AVI uses offsets from the movi FourCC. Require
    // coverage of the complete payload and fall back for other index layouts.
    uint8_t buffer[1024];
    if (!v->movi_end || v->idx1_offset <= v->movi_end || !v->idx1_bytes ||
        v->idx1_bytes % 16 || v->idx1_bytes / 16 > MAX_CHUNKS ||
        fseek(file, v->idx1_offset, SEEK_SET)) return false;
    // One array can hold at most every entry, which bounds both allocations.
    uint32_t entries = v->idx1_bytes / 16;
    if (!reserve_chunks(v, false, entries) || !reserve_chunks(v, true, entries)) return false;
    uint32_t expected = v->movi_base + 4;
    for (uint32_t left = v->idx1_bytes; left;) {
        size_t bytes = left < sizeof(buffer) ? left : sizeof(buffer);
        if (fread(buffer, 1, bytes, file) != bytes) return false;
        for (size_t i = 0; i < bytes; i += 16) {
            const uint8_t *entry = buffer + i;
            uint32_t offset = le32(entry + 8), size = le32(entry + 12);
            uint64_t next = (uint64_t)expected + 8 + size + (size & 1);
            if (offset != expected - v->movi_base || next > v->movi_end ||
                (!video_chunk(v, entry) && !audio_chunk(v, entry)) ||
                index_chunk(v, entry, expected + 8, size) != ESP_OK) return false;
            expected = next;
        }
        left -= bytes;
    }
    return expected == v->movi_end && v->video_count;
}

static bool seek_payload(const video_t *v, FILE *file, chunk_t chunk, bool audio)
{
    if (!v->indexed) return fseek(file, chunk.offset, SEEK_SET) == 0;
    uint8_t header[8];
    return read_at(file, chunk.offset - sizeof(header), header, sizeof(header)) &&
           le32(header + 4) == chunk.bytes &&
           (audio ? audio_chunk(v, header) : video_chunk(v, header));
}

static void reader_task(void *argument)
{
    video_t *v = argument;
    FILE *file = fopen(v->path,"rb");
    if(!file) { atomic_store(&v->error,ESP_FAIL); goto done; }
    for(uint32_t i=v->first_frame;i<v->video_count && !atomic_load(&v->abort);++i) {
        // Fast forward by not decoding: at 1.5x the playhead wants 36 frames a
        // second from a decoder that manages about 30, and decoding a frame the
        // playhead has already passed only delays the one after it. Skipping here,
        // before the card read and the JPEG work, is what keeps the speed honest
        // instead of letting the picture fall behind or turn into a slideshow.
        if (atomic_load(&v->started) && !atomic_load(&v->pause)) {
            while (i + 1 < v->video_count &&
                   media_video_position_us() > (int64_t)media_video_frame_time(&v->info, i + 1) +
                                              (int64_t)v->info.frame_us * 2) {
                ++i;
                atomic_fetch_add(&v->dropped, 1);
            }
        }
        compressed_t *input=NULL;
        while(!atomic_load(&v->abort) && xQueueReceive(v->free_compressed,&input,pdMS_TO_TICKS(40))!=pdTRUE) {}
        if(atomic_load(&v->abort)) break;
        int64_t start=esp_timer_get_time();
        chunk_t chunk=v->video_chunks[i];
        if (!seek_payload(v, file, chunk, false) || fread(input->data, 1, chunk.bytes, file) != chunk.bytes) {
            atomic_store(&v->error, ESP_FAIL);
            break;
        }
        int64_t duration=esp_timer_get_time()-start;
        v->read_sum_us+=duration;
        if(duration>v->read_max_us) v->read_max_us=duration;
        input->bytes=chunk.bytes; input->index=i;
        while(!atomic_load(&v->abort) && xQueueSend(v->ready_compressed,&input,pdMS_TO_TICKS(40))!=pdTRUE) {}
    }
done:
    if(file) fclose(file);
    atomic_store(&v->read_eof,true);
    xSemaphoreGive(v->reader_done);
    vTaskDelete(NULL);
}

static void decoder_task(void *argument)
{
    video_t *v = argument;
    jpeg_dec_handle_t decoder = NULL;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK) {
        atomic_store(&v->error, ESP_ERR_NO_MEM);
        goto done;
    }
    for (uint32_t i = v->first_frame; i < v->video_count && !atomic_load(&v->abort); ++i) {
        compressed_t *input=NULL;
        while(!atomic_load(&v->abort) && !atomic_load(&v->error) &&
              xQueueReceive(v->ready_compressed,&input,pdMS_TO_TICKS(40))!=pdTRUE) {
            if(atomic_load(&v->read_eof) && !uxQueueMessagesWaiting(v->ready_compressed)) {
                atomic_store(&v->error,ESP_FAIL); break;
            }
        }
        if(atomic_load(&v->abort) || atomic_load(&v->error)) break;
        media_video_frame_t *frame = NULL;
        while (!atomic_load(&v->abort) && xQueueReceive(v->free_frames, &frame, pdMS_TO_TICKS(40)) != pdTRUE) {}
        if (atomic_load(&v->abort)) break;
        int64_t start = esp_timer_get_time();
        jpeg_dec_io_t io = {.inbuf=input->data,.inbuf_len=input->bytes,.outbuf=(uint8_t *)frame->image.data};
        jpeg_dec_header_info_t info;
        int output_size = 0;
        if (jpeg_dec_parse_header(decoder,&io,&info) != JPEG_ERR_OK ||
            info.width != v->info.width || info.height != v->info.height ||
            jpeg_dec_get_outbuf_len(decoder,&output_size) != JPEG_ERR_OK ||
            output_size <= 0 || output_size > frame->image.data_size ||
            jpeg_dec_process(decoder,&io) != JPEG_ERR_OK) {
            atomic_store(&v->error, ESP_ERR_NOT_SUPPORTED); break;
        }
        int64_t duration = esp_timer_get_time() - start;
        v->decode_sum_us += duration;
        if (duration > v->decode_max_us) v->decode_max_us = duration;
        frame->index = i;
        frame->pixels_big_endian = true;
        xQueueSend(v->free_compressed,&input,0);
        atomic_fetch_add(&v->decoded,1);
        while (!atomic_load(&v->abort) && xQueueSend(v->ready_frames, &frame, pdMS_TO_TICKS(40)) != pdTRUE) {}
        vTaskDelay(1);
    }
done:
    if (decoder) jpeg_dec_close(decoder);
    atomic_store(&v->decode_eof,true);
    xSemaphoreGive(v->decoder_done);
    vTaskDelete(NULL);
}

// Resampling state for the speed control. The PCM stream is read as a straight
// sequence of stereo frames and re-emitted at `1/step` of its own rate, so the
// sound keeps up with the picture at any factor. Positions are kept in source
// frames; `prev` is the frame just before the current block, which is what makes
// the interpolation continuous across block boundaries.
typedef struct {
    double pos;          // next output position, in source frames
    long long base;      // index of src[0] within the stream
    float step;          // source frames consumed per output frame
    int16_t prev[2];
    bool primed;
} resampler_t;

static void resampler_init(resampler_t *r)
{
    r->pos = 0;
    r->base = 0;
    r->step = 1.0f;
    r->prev[0] = r->prev[1] = 0;
    r->primed = false;
}

// Emit as many output frames as the block allows and return how many were
// written. `capacity` is in frames. At step 1.0 this is a plain copy.
static unsigned resampler_run(resampler_t *r, const int16_t *src, unsigned frames,
                              int16_t *out, unsigned capacity)
{
    if (!frames) return 0;
    if (!r->primed) {
        r->prev[0] = src[0];
        r->prev[1] = src[1];
        r->primed = true;
    }
    unsigned written = 0;
    while ((long long)r->pos < r->base + frames - 1 && written < capacity) {
        long long index = (long long)r->pos;
        float frac = (float)(r->pos - (double)index);
        const int16_t *a = index < r->base ? r->prev : src + (index - r->base) * 2;
        const int16_t *b = src + (index + 1 - r->base) * 2;
        if (frac == 0.0f) {
            out[written * 2] = a[0];
            out[written * 2 + 1] = a[1];
        } else {
            out[written * 2] = (int16_t)(a[0] + (b[0] - a[0]) * frac);
            out[written * 2 + 1] = (int16_t)(a[1] + (b[1] - a[1]) * frac);
        }
        ++written;
        r->pos += r->step;
    }
    r->prev[0] = src[(frames - 1) * 2];
    r->prev[1] = src[(frames - 1) * 2 + 1];
    r->base += frames;
    return written;
}

// Codec ownership is per clip, not process-wide. An old worker that lost the
// race must drop its remaining PCM instead of writing into a codec that the
// next clip may already have reopened at a different sample rate.
static void video_audio_claim(video_t *v)
{
    if (!video_audio_lock) video_audio_lock = xSemaphoreCreateMutex();
    if (!video_audio_lock) return;
    xSemaphoreTake(video_audio_lock, portMAX_DELAY);
    atomic_store(&audio_owner, v);
    xSemaphoreGive(video_audio_lock);
}

static void video_audio_release(video_t *v)
{
    if (!video_audio_lock) return;
    xSemaphoreTake(video_audio_lock, portMAX_DELAY);
    if (atomic_load(&audio_owner) == v) atomic_store(&audio_owner, NULL);
    xSemaphoreGive(video_audio_lock);
}

static esp_err_t video_audio_output(video_t *v, const void *data, size_t bytes)
{
    if (!video_audio_lock || !v->audio.write) return ESP_ERR_NOT_SUPPORTED;
    xSemaphoreTake(video_audio_lock, portMAX_DELAY);
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (atomic_load(&audio_owner) == v && !atomic_load(&v->abort))
        result = v->audio.write(data, bytes);
    xSemaphoreGive(video_audio_lock);
    return result;
}

static void audio_task(void *argument)
{
    video_t *v = argument;
    uint32_t frames_written = 0, anchor_frames = 0;
    int64_t anchor_us = 0, last_write_us = 0;
    FILE *file = fopen(v->path,"rb");
    enum { MONO_INPUT = 1024, OUT_FRAMES = 1200 };
    int16_t *input = heap_caps_malloc(MONO_INPUT, MALLOC_CAP_INTERNAL);
    int16_t *stereo = heap_caps_malloc(MONO_INPUT * 2, MALLOC_CAP_INTERNAL);
    int16_t *output = heap_caps_malloc(OUT_FRAMES * 4, MALLOC_CAP_INTERNAL);
    resampler_t resampler;
    resampler_init(&resampler);
    if (!file || !input || !stereo || !output) { atomic_store(&v->error,ESP_ERR_NO_MEM); goto done; }
    while (!atomic_load(&v->abort) && atomic_load(&audio_owner) == v &&
           !(xEventGroupWaitBits(v->events,1,pdFALSE,pdTRUE,pdMS_TO_TICKS(40)) & 1)) {}
    if (atomic_load(&v->abort) || atomic_load(&audio_owner) != v) goto done;
    uint64_t samples = media_video_frame_time(&v->info, v->first_frame) * v->info.audio_rate / 1000000;
    uint64_t skip = samples * v->info.audio_channels * sizeof(int16_t);
    for (uint32_t i=0;i<v->audio_count && !atomic_load(&v->abort);++i) {
        chunk_t chunk=v->audio_chunks[i];
        if (skip >= chunk.bytes) {
            skip -= chunk.bytes;
            continue;
        }
        uint32_t offset = (uint32_t)skip;
        skip = 0;
        if (!seek_payload(v, file, chunk, true) || (offset && fseek(file, offset, SEEK_CUR))) {
            atomic_store(&v->error, ESP_FAIL);
            break;
        }
        for (;offset<chunk.bytes && !atomic_load(&v->abort);) {
            while (atomic_load(&v->pause) && !atomic_load(&v->abort)) vTaskDelay(pdMS_TO_TICKS(10));
            if (atomic_load(&v->abort)) break;
            size_t count=chunk.bytes-offset;
            if (count>MONO_INPUT) count=MONO_INPUT;
            if (fread(input,1,count,file)!=count) { atomic_store(&v->error,ESP_FAIL); goto done; }
            if (atomic_load(&v->abort)) break;
            unsigned channels = v->info.audio_channels == 2 ? 2 : 1;
            unsigned mono = count / (2 * channels);
            if (!mono) break;
            if (channels == 1) {
                for (unsigned sample=0;sample<mono;++sample) stereo[sample*2]=stereo[sample*2+1]=input[sample];
            } else memcpy(stereo, input, mono * 4);
            // Pick the factor up once per block: a speed change therefore lands
            // within about sixty milliseconds instead of cutting the stream.
            int milli = atomic_load(&v->rate_milli);
            if (milli < 500) milli = 500;
            if (milli > 2000) milli = 2000;
            // Source frames consumed per output frame: at 1.5x the stream is read
            // 1.5 frames at a time, so it finishes in two thirds of the wall time.
            resampler.step = (float)milli / 1000.0f;
            unsigned produced = resampler_run(&resampler, stereo, mono, output, OUT_FRAMES);
            if (produced) {
                esp_err_t written = video_audio_output(v, output, produced * 4);
                if (written == ESP_ERR_TIMEOUT) {
                    // Codec was briefly held by the UI or the outgoing clip;
                    // dropping this block is better than killing playback.
                    offset += count;
                    vTaskDelay(1);
                    continue;
                }
                if (written != ESP_OK && !atomic_load(&v->abort) &&
                    atomic_load(&audio_owner) == v) {
                    atomic_store(&v->error, written);
                    goto done;
                }
            }
            if (atomic_load(&audio_owner) != v) goto done;
            frames_written += produced;
            last_write_us = esp_timer_get_time();
            if (!anchor_frames && frames_written >= v->info.audio_rate) {
                anchor_frames = frames_written;
                anchor_us = last_write_us;
            }
            offset+=count;
        }
    }
done:
    if (!atomic_load(&v->abort) && !atomic_load(&v->error) && frames_written > anchor_frames && anchor_frames) {
        int64_t expected = (uint64_t)(frames_written - anchor_frames) * 1000000 / v->info.audio_rate;
        ESP_LOGI(TAG, "AUDIO_TIMING frames=%u window_s=%.2f write_drift_ms=%.2f",
                 frames_written, expected / 1000000.0, (last_write_us - anchor_us - expected) / 1000.0);
    }
    if (file) fclose(file);
    free(input); free(stereo); free(output);
    atomic_store(&v->audio_eof,true);
    xSemaphoreGive(v->audio_done);
    vTaskDelete(NULL);
}

static void request_stop(video_t *v)
{
    atomic_store(&v->abort,true);
    // Drop codec ownership immediately so a replacement clip can reconfigure it
    // while this worker finishes its current queue/card operation.
    if (atomic_load(&audio_owner) == v) atomic_store(&audio_owner, NULL);
    if (v->events) xEventGroupSetBits(v->events,1);
}

#define VIDEO_STOP_BUDGET_US 700000
static bool join_worker(SemaphoreHandle_t done, bool *created, int64_t deadline_us)
{
    if (!*created) return true;
    int64_t remaining = deadline_us - esp_timer_get_time();
    if (remaining <= 0) return false;
    TickType_t ticks = pdMS_TO_TICKS((remaining + 999) / 1000);
    if (!ticks) ticks = 1;
    if (xSemaphoreTake(done, ticks) != pdTRUE) return false;
    *created = false;
    return true;
}

// The UI task must never spend 12 s here waiting for three workers. A clip that
// is still inside a slow card/audio write is marked for background release and
// the switch continues; its buffers stay alive until the worker signals done.
static bool stop_workers_within(video_t *v, int64_t budget_us)
{
    request_stop(v);
    int64_t deadline = esp_timer_get_time() + budget_us;
    bool decoder = join_worker(v->decoder_done, &v->decoder_task_created, deadline);
    bool audio = join_worker(v->audio_done, &v->audio_task_created, deadline);
    bool reader = join_worker(v->reader_done, &v->reader_task_created, deadline);
    if (!decoder || !audio || !reader)
        ESP_LOGW(TAG, "video teardown deferred d=%d a=%d r=%d", decoder, audio, reader);
    return decoder && audio && reader;
}

static bool stop_workers(video_t *v)
{
    bool done = stop_workers_within(v, VIDEO_STOP_BUDGET_US);
    if (done) video_audio_release(v);
    else if (v->audio.mute) v->audio.mute(true);
    return done;
}

void media_video_quiesce(void)
{
    if (current) request_stop(current);
}

static void free_video(video_t *v)
{
    video_audio_release(v);
    for (unsigned i=0;i<FRAME_SLOTS;++i) { free((void *)v->frames[i].image.data); free(v->compressed[i].data); }
    if (v->free_frames) vQueueDelete(v->free_frames);
    if (v->ready_frames) vQueueDelete(v->ready_frames);
    if (v->free_compressed) vQueueDelete(v->free_compressed);
    if (v->ready_compressed) vQueueDelete(v->ready_compressed);
    if (v->events) vEventGroupDelete(v->events);
    if (v->decoder_done) vSemaphoreDelete(v->decoder_done);
    if (v->audio_done) vSemaphoreDelete(v->audio_done);
    if (v->reader_done) vSemaphoreDelete(v->reader_done);
    free(v->video_chunks); free(v->audio_chunks);
    free(v);
}

static void retire_video(video_t *v)
{
    if (!v) return;
    request_stop(v);
    v->retired_us = esp_timer_get_time();
    v->retired_warned = false;
    v->retired_next = retired;
    retired = v;
}

static bool worker_done(SemaphoreHandle_t done, bool *created)
{
    if (*created && xSemaphoreTake(done, 0) == pdTRUE) *created = false;
    return !*created;
}

static void poll_retired(void)
{
    video_t **link = &retired;
    while (*link) {
        video_t *v = *link;
        if (!worker_done(v->decoder_done, &v->decoder_task_created) ||
            !worker_done(v->audio_done, &v->audio_task_created) ||
            !worker_done(v->reader_done, &v->reader_task_created)) {
            // Never free buffers that a worker still owns. Warn once so a stuck
            // card read is visible, but keep the UI responsive and let the next
            // clip start with the codec handed over cleanly.
            int64_t now = esp_timer_get_time();
            if (!v->retired_warned && now - v->retired_us > 5000000) {
                ESP_LOGW(TAG, "retired video still draining after 5 s");
                v->retired_warned = true;
            }
            link = &v->retired_next;
            continue;
        }
        *link = v->retired_next;
        free_video(v);
    }
}

void media_video_stop(void)
{
    poll_retired();
    if (!current) return;
    video_t *v = current;
    current = NULL;
    if (!stop_workers(v)) retire_video(v);
    else free_video(v);
}

void media_video_stop_deferred(void)
{
    poll_retired();
    if (!current) return;
    video_t *v = current;
    current = NULL;
    // Screen-off/exit must not stall on a slow worker, and must not skip the
    // teardown just because an older clip is still draining in the background.
    retire_video(v);
    if (v->audio.mute) v->audio.mute(true);
}

bool media_video_poll_stop(void)
{
    poll_retired();
    return retired == NULL;
}

static esp_err_t start_workers(video_t *v)
{
    if (v->audio_count) {
        if (!v->audio.configure) return ESP_ERR_NOT_SUPPORTED;
        video_audio_claim(v);
        esp_err_t result = v->audio.configure(v->info.audio_rate);
        if (result != ESP_OK) {
            video_audio_release(v);
            return result;
        }
        v->audio.mute(true);
    } else atomic_store(&v->audio_eof, true);
    if (xTaskCreatePinnedToCore(reader_task, "video_read", 4096, v, 3, NULL, 0) != pdPASS)
        return ESP_ERR_NO_MEM;
    v->reader_task_created = true;
    if (xTaskCreatePinnedToCore(decoder_task, "video_decode", 12288, v, 4, NULL, 1) != pdPASS)
        return ESP_ERR_NO_MEM;
    v->decoder_task_created = true;
    if (v->audio_count) {
        if (xTaskCreatePinnedToCore(audio_task, "video_audio", 6144, v, 5, NULL, 0) != pdPASS)
            return ESP_ERR_NO_MEM;
        v->audio_task_created = true;
    }
    return ESP_OK;
}

esp_err_t media_video_seek(uint32_t frame, bool paused)
{
    video_t *v = current;
    if (!v || frame >= v->video_count) return ESP_ERR_INVALID_ARG;
    if (!stop_workers(v)) {
        // A worker still owns the queues; resetting them now would race with the
        // reads it is about to finish. Retire the aborted clip and let the UI
        // reopen it instead of leaving a dead video as the current session.
        ESP_LOGW(TAG, "seek deferred: video worker still running");
        current = NULL;
        retire_video(v);
        return ESP_ERR_TIMEOUT;
    }
    xEventGroupClearBits(v->events, 1);
    xQueueReset(v->free_frames);
    xQueueReset(v->ready_frames);
    xQueueReset(v->free_compressed);
    xQueueReset(v->ready_compressed);
    for (unsigned i = 0; i < FRAME_SLOTS; ++i) {
        media_video_frame_t *image = &v->frames[i];
        compressed_t *encoded = &v->compressed[i];
        xQueueSend(v->free_frames, &image, 0);
        xQueueSend(v->free_compressed, &encoded, 0);
    }
    v->first_frame = frame;
    atomic_store(&v->started, false);
    atomic_store(&v->abort, false);
    atomic_store(&v->pause, paused);
    atomic_store(&v->read_eof, false);
    atomic_store(&v->decode_eof, false);
    atomic_store(&v->audio_eof, false);
    atomic_store(&v->paused_total_us, 0);
    atomic_store(&v->decoded, 0);
    atomic_store(&v->error, ESP_OK);
    v->shown = v->late = 0;
    atomic_store(&v->dropped, 0);
    v->read_sum_us = v->read_max_us = 0;
    v->decode_sum_us = v->decode_max_us = 0;
    v->present_sum_us = v->present_max_us = 0;
    v->first_present_us = v->last_present_us = v->max_gap_us = 0;
    esp_err_t result = start_workers(v);
    if (result != ESP_OK) {
        stop_workers(v);
        atomic_store(&v->error, result);
    }
    ESP_LOGI(TAG, "seek frame=%u paused=%d result=%s", frame, paused, esp_err_to_name(result));
    return result;
}

esp_err_t media_video_open(const char *path, media_video_audio_t audio, media_video_info_t *info)
{
    media_video_stop();
    struct stat stat_info;
    if (stat(path,&stat_info) || stat_info.st_size<12 || stat_info.st_size>0x7fffffff) return ESP_ERR_INVALID_SIZE;
    video_t *v=calloc(1,sizeof(*v));
    if (!v) return ESP_ERR_NO_MEM;
    current=v; v->audio=audio; v->video_stream=v->audio_stream=-1;
    atomic_init(&v->rate_milli, 1000);
    snprintf(v->path,sizeof(v->path),"%s",path);
    // The index is sized from the file itself, so a short clip no longer reserves
    // room for twenty thousand frames.
    FILE *file=fopen(path,"rb");
    esp_err_t result=ESP_ERR_NO_MEM;
    if (!file) goto failed;
    uint8_t head[12];
    result=ESP_ERR_NOT_SUPPORTED;
    if (!read_at(file,0,head,12) || memcmp(head,"RIFF",4) || memcmp(head+8,"AVI ",4)) { fclose(file); goto failed; }
    uint64_t end=(uint64_t)le32(head+4)+8;
    if (end>stat_info.st_size || end<12) { fclose(file); goto failed; }
    int64_t index_start = esp_timer_get_time();
    result = parse_list(v, file, 12, end, -1, false, 0, true);
    if (result == ESP_OK) {
        v->indexed = read_avi_index(v, file);
        if (!v->indexed) {
            v->info = (media_video_info_t){0};
            v->stream_count = 0;
            v->video_stream = v->audio_stream = -1;
            v->video_count = v->audio_count = 0;
            v->audio_valid = false;
            v->compression = 0;
            result = parse_list(v, file, 12, end, -1, false, 0, false);
        }
    }
    fclose(file);
    if (result!=ESP_OK) goto failed;
    if (!v->video_count || v->info.width<16 || v->info.height<16 || v->info.width>480 || v->info.height>480 ||
        v->info.frame_us<33333 || v->info.frame_us>1000000 || !v->info.frame_divisor ||
        (v->compression!=0x47504a4d && v->compression!=0x4745504a) ||
        (v->audio_stream>=0 && !v->audio_valid)) { result=ESP_ERR_NOT_SUPPORTED; goto failed; }
    v->info.frame_count=v->video_count;
    v->free_frames=xQueueCreate(FRAME_SLOTS,sizeof(media_video_frame_t *));
    v->ready_frames=xQueueCreate(FRAME_SLOTS,sizeof(media_video_frame_t *));
    v->free_compressed=xQueueCreate(FRAME_SLOTS,sizeof(compressed_t *));
    v->ready_compressed=xQueueCreate(FRAME_SLOTS,sizeof(compressed_t *));
    v->events=xEventGroupCreate(); v->decoder_done=xSemaphoreCreateBinary(); v->audio_done=xSemaphoreCreateBinary();
    v->reader_done=xSemaphoreCreateBinary();
    if (!v->free_frames || !v->ready_frames || !v->free_compressed || !v->ready_compressed ||
        !v->events || !v->decoder_done || !v->audio_done || !v->reader_done) { result=ESP_ERR_NO_MEM; goto failed; }
    for(unsigned i=0;i<FRAME_SLOTS;++i) {
        media_video_frame_t *frame=&v->frames[i];
        size_t bytes=v->info.width*v->info.height*2;
        frame->image=(lv_image_dsc_t){.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_RGB565,
            .w=v->info.width,.h=v->info.height,.stride=v->info.width*2},.data_size=bytes,
            .data=heap_caps_aligned_alloc(16,bytes,MALLOC_CAP_SPIRAM)};
        if (!frame->image.data) { result=ESP_ERR_NO_MEM; goto failed; }
        xQueueSend(v->free_frames,&frame,0);
        compressed_t *input=&v->compressed[i];
        input->data=heap_caps_aligned_alloc(16,MAX_JPEG,MALLOC_CAP_SPIRAM);
        if(!input->data) { result=ESP_ERR_NO_MEM; goto failed; }
        xQueueSend(v->free_compressed,&input,0);
    }
    result = start_workers(v);
    if (result != ESP_OK) goto failed;
    *info=v->info;
    ESP_LOGI(TAG,"opened %ux%u frames=%u frame_us=%u audio=%uHz ch=%u chunks=%u index=%s index_ms=%.2f",
        info->width,info->height,info->frame_count,info->frame_us,info->audio_rate,info->audio_channels,
        v->audio_count,v->indexed?"idx1":"scan",(esp_timer_get_time()-index_start)/1000.0);
    return ESP_OK;
failed:
    media_video_stop();
    return result;
}

bool media_video_start_if_ready(void)
{
    video_t *v=current;
    if(!v || atomic_load(&v->error)) return false;
    if(atomic_load(&v->started)) return true;
    if(uxQueueMessagesWaiting(v->ready_frames)<2 && !atomic_load(&v->decode_eof)) return false;
    bool paused = atomic_load(&v->pause);
    if (!paused && v->audio_count) v->audio.mute(false);
    int64_t now = esp_timer_get_time();
    atomic_store(&v->start_us, now);
    atomic_store(&v->pause_at_us, now);
    atomic_store(&v->started,true);
    if (!paused) xEventGroupSetBits(v->events,1);
    return true;
}

bool media_video_buffered(void)
{
    return current && !atomic_load(&current->error) &&
        (uxQueueMessagesWaiting(current->ready_frames)>=2 || atomic_load(&current->decode_eof));
}

media_video_frame_t *media_video_take(void)
{
    media_video_frame_t *frame=NULL;
    if(current) xQueueReceive(current->ready_frames,&frame,0);
    return frame;
}

unsigned media_video_queued(void)
{
    return current ? (unsigned)uxQueueMessagesWaiting(current->ready_frames) : 0;
}

media_video_frame_t *media_video_peek(void)
{
    media_video_frame_t *frame = NULL;
    if (current) xQueuePeek(current->ready_frames, &frame, 0);
    return frame;
}
void media_video_release(media_video_frame_t *frame)
{
    if(current && frame) xQueueSend(current->free_frames,&frame,0);
}
void media_video_prepare_image(media_video_frame_t *frame)
{
    if (frame && frame->pixels_big_endian) {
        lv_draw_sw_rgb565_swap((void *)frame->image.data,frame->image.header.w*frame->image.header.h);
        frame->pixels_big_endian=false;
    }
}

void media_video_prepare_direct(media_video_frame_t *frame)
{
    if (frame && !frame->pixels_big_endian) {
        lv_draw_sw_rgb565_swap((void *)frame->image.data, frame->image.header.w * frame->image.header.h);
        frame->pixels_big_endian = true;
    }
}
int64_t media_video_position_us(void)
{
    video_t *v=current;
    if(!v) return 0;
    int64_t offset = media_video_frame_time(&v->info, v->first_frame);
    if(!atomic_load(&v->started)) return offset;
    int64_t now=atomic_load(&v->pause)?atomic_load(&v->pause_at_us):esp_timer_get_time();
    int64_t elapsed=now-atomic_load(&v->start_us)-atomic_load(&v->paused_total_us);
    if (elapsed < 0) elapsed = 0;
    // Wall-clock time is scaled by the speed factor, so the playhead, the
    // timeline and the "next frame is due" test all stay on one clock.
    return offset + elapsed * atomic_load(&v->rate_milli) / 1000;
}

void media_video_set_rate(float rate)
{
    video_t *v = current;
    if (!v) return;
    int milli = (int)(rate * 1000.0f + 0.5f);
    if (milli < 500) milli = 500;
    if (milli > 2000) milli = 2000;
    int old = atomic_load(&v->rate_milli);
    if (!old) old = 1000;
    if (milli == old) return;
    if (atomic_load(&v->started)) {
        // Rebase the start of the window so the playhead does not jump: the
        // position before and after the change has to be the same number.
        int64_t now = atomic_load(&v->pause) ? atomic_load(&v->pause_at_us) : esp_timer_get_time();
        int64_t elapsed = now - atomic_load(&v->start_us) - atomic_load(&v->paused_total_us);
        if (elapsed < 0) elapsed = 0;
        atomic_store(&v->start_us, now - elapsed * old / milli);
    }
    atomic_store(&v->rate_milli, milli);
    ESP_LOGI(TAG, "RATE %.2fx", milli / 1000.0);
}

float media_video_rate(void)
{
    int milli = current ? atomic_load(&current->rate_milli) : 1000;
    return milli > 0 ? milli / 1000.0f : 1.0f;
}
void media_video_pause(bool pause)
{
    video_t *v=current;
    if(!v || !atomic_load(&v->started) || pause==atomic_load(&v->pause)) return;
    int64_t now=esp_timer_get_time();
    if(pause) { atomic_store(&v->pause_at_us,now); atomic_store(&v->pause,true); }
    else { atomic_fetch_add(&v->paused_total_us,now-atomic_load(&v->pause_at_us)); atomic_store(&v->pause,false); }
    if(v->audio_count) v->audio.mute(pause);
    if (!pause) xEventGroupSetBits(v->events, 1);
}
bool media_video_paused(void) { return current && atomic_load(&current->pause); }
bool media_video_finished(void)
{
    return current && atomic_load(&current->decode_eof) && atomic_load(&current->audio_eof) &&
        !uxQueueMessagesWaiting(current->ready_frames) && current->shown+atomic_load(&current->dropped)==current->video_count-current->first_frame &&
        media_video_position_us()>=(int64_t)media_video_frame_time(&current->info, current->video_count);
}
esp_err_t media_video_error(void) { return current?atomic_load(&current->error):ESP_ERR_INVALID_STATE; }
void media_video_presented(uint32_t index,int64_t time_us)
{
    video_t *v=current;
    if(!v) return;
    int64_t now=esp_timer_get_time();
    if(!v->shown) v->first_present_us=now;
    else if (now - v->last_present_us > v->max_gap_us) v->max_gap_us = now - v->last_present_us;
    v->last_present_us=now; v->shown++;
    v->present_sum_us+=time_us;
    if(time_us>v->present_max_us) v->present_max_us=time_us;
    if(media_video_position_us()>(int64_t)media_video_frame_time(&v->info, index+1)) v->late++;
}
void media_video_dropped(void)
{
    if (current) atomic_fetch_add(&current->dropped, 1);
}
void media_video_log_result(void)
{
    video_t *v=current;
    if(!v) return;
    int64_t active_us=v->last_present_us-v->first_present_us-atomic_load(&v->paused_total_us);
    float fps=v->shown>1 && active_us>0?(v->shown-1)*1000000.0f/active_us:0;
    ESP_LOGI(TAG,"VIDEO_RESULT source=%u decoded=%u shown=%u dropped=%u late=%u fps=%.3f rate=%.2f gap_max_ms=%.2f decode_avg_ms=%.2f decode_max_ms=%.2f present_avg_ms=%.2f present_max_ms=%.2f read_avg_ms=%.2f read_max_ms=%.2f sync=local_clock TE=unconnected",
        v->video_count,atomic_load(&v->decoded),v->shown,atomic_load(&v->dropped),v->late,fps,
        atomic_load(&v->rate_milli)/1000.0,v->max_gap_us/1000.0,
        atomic_load(&v->decoded)?v->decode_sum_us/(1000.0*atomic_load(&v->decoded)):0,
        v->decode_max_us/1000.0,v->shown?v->present_sum_us/(1000.0*v->shown):0,v->present_max_us/1000.0,
        v->read_sum_us/(1000.0*(v->video_count-v->first_frame)),v->read_max_us/1000.0);
}
