#include "media_music_seek.h"
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

typedef struct {
    FILE *file;
    bool mp3, initialized;
    long offset, length, cursor;
    unsigned header_size;
    uint8_t header[44];
    uint32_t target_ms;
    bool (*active)(void);
    void (*set_skip)(int64_t);
} seek_stream_t;

static unsigned le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = value >> (8 * i);
}

static bool read_at(FILE *file, long pos, void *out, size_t length)
{
    return !fseek(file, pos, SEEK_SET) && fread(out, 1, length, file) == length;
}

static bool wav_window(seek_stream_t *s)
{
    uint8_t chunk[16], format[16];
    if (!read_at(s->file, 0, chunk, 12) || memcmp(chunk, "RIFF", 4) || memcmp(chunk + 8, "WAVE", 4))
        return false;
    bool have_format = false;
    for (long pos = 12; pos <= s->length - 8 && s->active();) {
        if (!read_at(s->file, pos, chunk, 8)) return false;
        uint32_t bytes = le32(chunk + 4);
        uint64_t end = (uint64_t)pos + 8 + bytes;
        if (end > s->length) return false;
        if (!memcmp(chunk, "fmt ", 4) && bytes >= sizeof(format)) {
            have_format = read_at(s->file, pos + 8, format, sizeof(format));
        } else if (!memcmp(chunk, "data", 4) && have_format) {
            unsigned channels = le16(format + 2), align = le16(format + 12);
            uint32_t rate = le32(format + 4);
            if (le16(format) != 1 || le16(format + 14) != 16 ||
                channels < 1 || channels > 2 || align != channels * 2 ||
                rate < 8000 || rate > 48000 || bytes < align) return false;
            uint64_t skip = (uint64_t)s->target_ms * rate / 1000 * align;
            if (skip >= bytes) skip = (bytes / align - 1) * align;
            bytes -= skip;
            bytes -= bytes % align;
            if (bytes > INT32_MAX - sizeof(s->header)) return false;
            memcpy(s->header, "RIFF", 4);
            put32(s->header + 4, 36 + bytes);
            memcpy(s->header + 8, "WAVEfmt ", 8);
            put32(s->header + 16, 16);
            memcpy(s->header + 20, format, 16);
            memcpy(s->header + 36, "data", 4);
            put32(s->header + 40, bytes);
            s->header_size = sizeof(s->header);
            s->offset = pos + 8 + skip;
            s->length = s->header_size + bytes;
            s->set_skip(0);
            return true;
        }
        pos = end + (bytes & 1);
    }
    return false;
}

static unsigned mp3_frame(const uint8_t *p, unsigned *duration_us)
{
    static const unsigned rates[] = {44100, 48000, 32000};
    static const uint16_t high[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const uint16_t low[] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
    unsigned version = (p[1] >> 3) & 3, rate_id = (p[2] >> 2) & 3;
    if (p[0] != 0xff || (p[1] & 0xe6) != 0xe2 || version == 1 || rate_id == 3) return 0;
    unsigned bitrate = (version == 3 ? high : low)[p[2] >> 4];
    if (!bitrate) return 0;
    unsigned rate = rates[rate_id] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    *duration_us = (version == 3 ? 1152000000 : 576000000) / rate;
    return (version == 3 ? 144000 : 72000) * bitrate / rate + ((p[2] >> 1) & 1);
}

static void mp3_window(seek_stream_t *s)
{
    // Start slightly before the target to rebuild the MP3 bit reservoir.
    int64_t target = (int64_t)s->target_ms * 1000 - 600000;
    if (target <= 0) return;
    uint8_t tag[10];
    if (!read_at(s->file, 0, tag, sizeof(tag))) return;
    long pos = 0;
    if (!memcmp(tag, "ID3", 3)) {
        pos = 10 + ((tag[6] & 127) << 21) + ((tag[7] & 127) << 14) +
              ((tag[8] & 127) << 7) + (tag[9] & 127);
        if (tag[3] == 4 && (tag[5] & 0x10)) pos += 10;
    }
    enum { BLOCK = 16384 };
    uint8_t *buffer = heap_caps_malloc(BLOCK, MALLOC_CAP_SPIRAM);
    if (!buffer) return;
    long block_at = -1, first = pos;
    size_t available = 0;
    int64_t elapsed = 0;
    while (pos <= s->length - 4 && s->active()) {
        if (block_at < 0 || pos - block_at + 4 > available) {
            if (fseek(s->file, pos, SEEK_SET)) break;
            available = fread(buffer, 1, BLOCK, s->file);
            if (available < 4) break;
            block_at = pos;
        }
        unsigned duration;
        unsigned bytes = mp3_frame(buffer + pos - block_at, &duration);
        if (!bytes || bytes > s->length - pos) {
            if (elapsed || pos - first >= 4096) break;
            ++pos;
            continue;
        }
        if (elapsed + duration >= target) {
            s->offset = pos;
            s->length -= pos;
            s->set_skip((int64_t)s->target_ms * 1000 - elapsed);
            break;
        }
        elapsed += duration;
        pos += bytes;
    }
    free(buffer);
}

static void initialize(seek_stream_t *s)
{
    if (s->initialized) return;
    s->initialized = true;
    if (fseek(s->file, 0, SEEK_END)) return;
    s->length = ftell(s->file);
    if (s->length <= 0) return;
    if (s->mp3) mp3_window(s);
    else wav_window(s);
    if (!s->active()) s->length = 0;
    fseek(s->file, s->offset, SEEK_SET);
}

static int stream_seek(void *ctx, long offset, int whence)
{
    seek_stream_t *s = ctx;
    initialize(s);
    int64_t pos = offset;
    if (whence == SEEK_CUR) pos += s->cursor;
    else if (whence == SEEK_END) pos += s->length;
    else if (whence != SEEK_SET) return -1;
    if (pos < 0 || pos > s->length) return -1;
    long source = s->offset + (pos > s->header_size ? pos - s->header_size : 0);
    if (fseek(s->file, source, SEEK_SET)) return -1;
    s->cursor = pos;
    return 0;
}

static size_t stream_read(void *ctx, void *buffer, size_t bytes)
{
    seek_stream_t *s = ctx;
    initialize(s);
    if (s->cursor >= s->length) return 0;
    if (bytes > s->length - s->cursor) bytes = s->length - s->cursor;
    size_t copied = 0;
    if (s->cursor < s->header_size) {
        copied = s->header_size - s->cursor;
        if (copied > bytes) copied = bytes;
        memcpy(buffer, s->header + s->cursor, copied);
    }
    if (copied < bytes) copied += fread((uint8_t *)buffer + copied, 1, bytes - copied, s->file);
    s->cursor += copied;
    return copied;
}

static long stream_tell(void *ctx) { return ((seek_stream_t *)ctx)->cursor; }
static int stream_eof(void *ctx)
{
    seek_stream_t *s = ctx;
    return s->initialized && s->cursor >= s->length;
}

static void stream_close(void *ctx)
{
    seek_stream_t *s = ctx;
    fclose(s->file);
    free(s);
}

audio_stream_io_handle_t media_music_seek_stream(FILE *file, bool mp3, uint32_t position_ms,
                                                bool (*active)(void), void (*set_skip)(int64_t))
{
    seek_stream_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    *s = (seek_stream_t){.file = file, .mp3 = mp3, .target_ms = position_ms,
                         .active = active, .set_skip = set_skip};
    static const audio_stream_io_ops_t ops = {
        .read = stream_read, .seek = stream_seek, .tell = stream_tell, .eof = stream_eof, .close = stream_close,
    };
    audio_stream_io_handle_t io = audio_stream_io_create(&ops, s);
    if (!io) free(s);
    return io;
}
