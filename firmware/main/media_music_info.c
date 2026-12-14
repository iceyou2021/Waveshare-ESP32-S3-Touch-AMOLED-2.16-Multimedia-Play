#include "media_music_info.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

enum { TAG_LIMIT = 2 * 1024 * 1024 };

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static uint32_t synchsafe(const uint8_t *p)
{
    return ((uint32_t)(p[0] & 127) << 21) | ((uint32_t)(p[1] & 127) << 14) |
           ((uint32_t)(p[2] & 127) << 7) | (p[3] & 127);
}

static bool read_at(FILE *file, uint32_t offset, void *out, size_t bytes)
{
    return !fseek(file, offset, SEEK_SET) && fread(out, 1, bytes, file) == bytes;
}

static uint32_t wav_ms(FILE *file, uint32_t bytes)
{
    uint8_t header[16];
    if (!read_at(file, 0, header, 12) || memcmp(header, "RIFF", 4) || memcmp(header + 8, "WAVE", 4))
        return 0;
    uint32_t rate = 0, pcm = 0;
    for (uint32_t pos = 12; pos + 8 <= bytes && (!rate || !pcm);) {
        if (!read_at(file, pos, header, 8)) break;
        uint32_t length = le32(header + 4);
        uint64_t next = (uint64_t)pos + 8 + length + (length & 1);
        if (next > bytes) break;
        if (!memcmp(header, "data", 4)) pcm = length;
        else if (!memcmp(header, "fmt ", 4) && length >= 16 && read_at(file, pos + 8, header, 16))
            rate = le32(header + 8);
        pos = next;
    }
    return rate ? (uint64_t)pcm * 1000 / rate : 0;
}

static size_t deunsync(uint8_t *data, size_t length)
{
    size_t out = 0;
    for (size_t i = 0; i < length; ++i) {
        data[out++] = data[i];
        if (data[i] == 0xff && i + 1 < length && data[i + 1] == 0) ++i;
    }
    return out;
}

static void parse_apic(uint8_t *tag, size_t bytes, unsigned version, unsigned flags, media_image_t *cover)
{
    if (version == 3 && (flags & 0x80)) bytes = deunsync(tag, bytes);
    size_t pos = 0;
    if (flags & 0x40) {
        if (bytes < 4) return;
        uint32_t extended = version == 3 ? be32(tag) : synchsafe(tag);
        if (extended > bytes - 4 || extended < 4) return;
        pos = extended + (version == 3 ? 4 : 0);
    }
    for (; pos + 10 <= bytes;) {
        uint8_t *header = tag + pos;
        uint32_t length = version == 3 ? be32(header + 4) : synchsafe(header + 4);
        pos += 10;
        if (!length || length > bytes - pos) break;
        uint8_t *data = tag + pos;
        // Walk the tag with the frame size as stored: it counts the unsync
        // padding and any data-length indicator, so it must not be replaced by
        // a compacted length before advancing to the next frame.
        pos += length;
        if (memcmp(header, "APIC", 4) || length < 5) continue;
        if (version == 3) {
            // v2.3 flags: compression / encryption / grouping are unsupported.
            if (header[9] & 0xe0) continue;
        } else {
            // v2.4 format flags (second byte): grouping=0x40, compression=0x08,
            // encryption=0x04 are unsupported. 0x02 is unsynchronisation and
            // 0x01 is the data-length indicator - both are handled below, and
            // must NOT be treated as "unsupported" (that used to drop every
            // modern embedded cover).
            if (header[9] & 0x4c) continue;
            if (header[9] & 0x01) {
                // A synchsafe length of the unsynchronised frame body precedes
                // the APIC fields. Skip it so the MIME/description parse starts
                // at the real encoding byte.
                if (length < 4) continue;
                data += 4;
                length -= 4;
            }
            if ((header[9] & 0x02) || (flags & 0x80)) length = deunsync(data, length);
        }
        if (length < 5 || data[0] > 3) continue;
        unsigned encoding = data[0];
        const uint8_t *mime_end = memchr(data + 1, 0, length - 1);
        if (!mime_end || mime_end + 1 >= data + length) continue;
        size_t start = mime_end - data + 2;
        unsigned type = mime_end[1];
        if (cover->pixels && type != 3) continue;
        unsigned terminator = encoding == 1 || encoding == 2 ? 2 : 1;
        for (; start + terminator <= length; start += terminator) {
            if (data[start] || (terminator == 2 && data[start + 1])) continue;
            start += terminator;
            media_image_t decoded;
            if (media_image_decode(data + start, length - start, &decoded) == ESP_OK) {
                media_image_free(cover);
                *cover = decoded;
                if (type == 3) return;
            }
            break;
        }
    }
}

static uint32_t mp3_ms(FILE *file, uint32_t bytes, media_image_t *cover)
{
    uint32_t start = 0;
    uint8_t header[10];
    if (read_at(file, 0, header, sizeof(header)) && !memcmp(header, "ID3", 3)) {
        uint32_t size = synchsafe(header + 6);
        start = 10 + size + (header[3] == 4 && (header[5] & 0x10) ? 10 : 0);
        if (start >= bytes) return 0;
        if (size && size <= TAG_LIMIT && (header[3] == 3 || header[3] == 4)) {
            uint8_t *tag = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
            if (tag && read_at(file, 10, tag, size)) parse_apic(tag, size, header[3], header[5], cover);
            free(tag);
        }
    }
    uint8_t probe[2048];
    if (fseek(file, start, SEEK_SET)) return 0;
    size_t count = fread(probe, 1, sizeof(probe), file);
    const unsigned sample_rates[] = {44100, 48000, 32000};
    const unsigned rates_v1[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    const unsigned rates_v2[] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
    for (size_t i = 0; i + 4 <= count; ++i) {
        const uint8_t *frame = probe + i;
        if (frame[0] != 0xff || (frame[1] & 0xe6) != 0xe2) continue;
        unsigned version = (frame[1] >> 3) & 3, rate_id = (frame[2] >> 2) & 3;
        if (version == 1 || rate_id == 3) continue;
        unsigned bitrate = (version == 3 ? rates_v1 : rates_v2)[frame[2] >> 4];
        if (!bitrate) continue;
        unsigned rate = sample_rates[rate_id] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
        unsigned samples = version == 3 ? 1152 : 576;
        bool mono = (frame[3] >> 6) == 3;
        size_t xing = i + 4 + ((frame[1] & 1) ? 0 : 2) + (version == 3 ? (mono ? 17 : 32) : (mono ? 9 : 17));
        if (xing + 12 <= count && (!memcmp(probe + xing, "Xing", 4) || !memcmp(probe + xing, "Info", 4)) &&
            (be32(probe + xing + 4) & 1)) {
            uint32_t frames = be32(probe + xing + 8);
            if (frames) return (uint64_t)frames * samples * 1000 / rate;
        }
        if (i + 54 <= count && !memcmp(frame + 36, "VBRI", 4)) {
            uint32_t frames = be32(frame + 50);
            if (frames) return (uint64_t)frames * samples * 1000 / rate;
        }
        uint32_t audio_bytes = bytes - start - i;
        if (audio_bytes > 128 && read_at(file, bytes - 128, header, 3) && !memcmp(header, "TAG", 3))
            audio_bytes -= 128;
        return (uint64_t)audio_bytes * 8 / bitrate;
    }
    return 0;
}

uint32_t media_music_info(const char *path, uint32_t bytes, media_image_t *cover)
{
    const char *ext = strrchr(path, '.');
    FILE *file = fopen(path, "rb");
    uint32_t duration = 0;
    if (file) {
        duration = ext && !strcasecmp(ext, ".mp3") ? mp3_ms(file, bytes, cover) : wav_ms(file, bytes);
        fclose(file);
    }
    if (!cover->pixels && ext && ext - path < 500) {
        char sidecar[512];
        const char *formats[] = {".jpg", ".jpeg", ".png"};
        for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
            snprintf(sidecar, sizeof(sidecar), "%.*s%s", (int)(ext - path), path, formats[i]);
            if (media_image_load(sidecar, cover) == ESP_OK) break;
        }
    }
    return duration;
}

