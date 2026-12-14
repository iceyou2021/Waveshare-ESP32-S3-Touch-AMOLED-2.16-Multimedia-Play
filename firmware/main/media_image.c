#include "media_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "png.h"

static const char *TAG = "image";

// One phone photo is 3-8 MB and 12 megapixels, and the panel is 480x480.
// Decoding that at full size would need a 24 MB RGB565 buffer, so the decoder
// is asked to decimate while it decodes: the largest side ends up around 480
// and the buffer stays well under a megabyte. The decoder only manages 1/8 and
// wants both sides to be multiples of 8, so jpeg_pick_scale() searches that
// grid instead of aiming for the exact target.
//
// That fitted frame is what the slideshow shows, but it is not enough to zoom
// into: a 1080x1600 photo arrives as 488x720, so enlarging it on screen only
// magnifies a buffer whose detail was already thrown away. media_image_load_detail()
// decodes the same file again at the size the zoom needs, and the viewer swaps
// it in while a picture is being examined.
enum {
    // The fitted decode, the one the slideshow and the fitted view use.
    PHOTO_TARGET = 480,
    IMAGE_MAX_BYTES = 6 * 1024 * 1024,
    // Reject a nonsense header before anything is allocated. 64 MP is well
    // beyond any camera that would be used with this board.
    IMAGE_MAX_PIXELS = 64 * 1024 * 1024,
    // Full-resolution decodes (PNG, and the JPEG fallback when the decoder
    // refuses a scale) have to fit in PSRAM next to the video buffers, so they
    // stay capped at one megapixel.
    FULL_DECODE_MAX_PIXELS = 1024 * 1024,
};

void media_image_free(media_image_t *image)
{
    free(image->pixels);
    memset(image, 0, sizeof(*image));
}

// --- EXIF ------------------------------------------------------------------
// Phones store the sensor orientation in the first IFD of APP1 and leave the
// pixels as the sensor saw them. Without this a portrait shot is shown on its
// side, which is exactly what a straight dump of the card used to do.

static unsigned tag16(const uint8_t *p, bool little)
{
    return little ? ((unsigned)p[1] << 8 | p[0]) : ((unsigned)p[0] << 8 | p[1]);
}

static uint32_t tag32(const uint8_t *p, bool little)
{
    return little ? ((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0])
                  : ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]);
}

static int jpeg_orientation(const uint8_t *data, size_t size)
{
    if (size < 4 || data[0] != 0xff || data[1] != 0xd8) return 1;
    size_t p = 2;
    while (p + 4 <= size) {
        if (data[p] != 0xff) break;
        unsigned marker = data[p + 1];
        // Standalone markers carry no length field.
        if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
            p += 2;
            continue;
        }
        if (marker == 0xda || marker == 0xd9) break;   // image data starts here
        unsigned length = (unsigned)data[p + 2] << 8 | data[p + 3];
        if (length < 2 || p + 2 + length > size) break;
        if (marker == 0xe1 && length >= 8 && !memcmp(data + p + 4, "Exif\0\0", 6)) {
            const uint8_t *tiff = data + p + 10;
            size_t room = length - 8;
            bool little;
            if (tiff[0] == 'I' && tiff[1] == 'I') little = true;
            else if (tiff[0] == 'M' && tiff[1] == 'M') little = false;
            else break;
            if (room < 8 || tag16(tiff + 2, little) != 42) break;
            uint32_t ifd = tag32(tiff + 4, little);
            if (ifd + 2 > room) break;
            unsigned count = tag16(tiff + ifd, little);
            for (unsigned i = 0; i < count; ++i) {
                size_t entry = (size_t)ifd + 2 + (size_t)i * 12;
                if (entry + 12 > room) break;
                if (tag16(tiff + entry, little) == 0x0112) {
                    unsigned value = tag16(tiff + entry + 8, little);
                    return value >= 1 && value <= 8 ? (int)value : 1;
                }
            }
            break;
        }
        p += 2 + length;
    }
    return 1;
}

// 1 = as stored, 2 = flip x, 3 = 180, 4 = flip y, 5 = transpose, 6 = 90 CW,
// 7 = transverse, 8 = 270 CW. 5-8 swap the axes, so they need a second buffer;
// the old one is released once the rotated copy is complete.
static bool orient_rgb565(uint8_t **pixels, unsigned *width, unsigned *height, int orientation)
{
    if (orientation <= 1 || orientation > 8) return true;
    unsigned w = *width, h = *height;
    if (!w || !h) return false;
    bool swap = orientation >= 5;
    unsigned dw = swap ? h : w, dh = swap ? w : h;
    uint16_t *dst = heap_caps_malloc((size_t)dw * dh * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!dst) return false;
    const uint16_t *src = (const uint16_t *)*pixels;
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            unsigned dx, dy;
            switch (orientation) {
                case 2: dx = w - 1 - x; dy = y; break;
                case 3: dx = w - 1 - x; dy = h - 1 - y; break;
                case 4: dx = x; dy = h - 1 - y; break;
                case 5: dx = y; dy = x; break;
                case 6: dx = h - 1 - y; dy = x; break;
                case 7: dx = h - 1 - y; dy = w - 1 - x; break;
                default: dx = y; dy = w - 1 - x; break;   // 8
            }
            dst[(size_t)dy * dw + dx] = src[(size_t)y * w + x];
        }
    }
    free(*pixels);
    *pixels = (uint8_t *)dst;
    *width = dw;
    *height = dh;
    return true;
}

// --- JPEG ------------------------------------------------------------------

static void jpeg_io_reset(jpeg_dec_io_t *io, uint8_t *encoded, size_t size)
{
    io->inbuf = encoded;
    io->inbuf_len = (int)size;
    io->inbuf_remain = 0;
    io->outbuf = NULL;
    io->out_size = 0;
}

// The decoder decimates while it decodes, which is much cheaper than decoding
// at full size and shrinking afterwards, but it is picky in two ways: it only
// goes down to an eighth of the frame, and both dimensions have to be multiples
// of 8. A 4000x3000 shot therefore cannot be asked for at 480x360 -- the
// smallest thing it will accept is 504x376 -- so the target is a search on the
// 8-pixel grid upwards from `target`, keeping whichever pair stays closest to
// the original aspect ratio (512x384 for that 4:3 frame, exact).
//
// `target` is the wanted longest side. Returning false means "the frame is
// already that small, decode it 1:1", which is what the fitted decode does for
// small pictures and what the detail decode does for any picture at all.
static bool jpeg_pick_scale(unsigned w, unsigned h, unsigned target,
                            jpeg_resolution_t *scale, unsigned *out_w, unsigned *out_h)
{
    unsigned longest = w > h ? w : h;
    if (longest <= target) return false;
    unsigned floor_w = (w + 7) / 8, floor_h = (h + 7) / 8;   // the 1/8 limit
    // `target` is the longest side, but the search below walks the width, and a
    // portrait photo's width is not its longest side: asking a 1080x1600 frame
    // for "960" has to start at 648, or the result comes out 1000x1480 - half
    // again as many pixels as were wanted, and a 1.5:1 downscale on screen where
    // a 1:1 copy was the point.
    unsigned start = w >= h ? target : (unsigned)((uint64_t)target * w / h);
    if (start < floor_w) start = (floor_w + 7) & ~7u;
    start &= ~7u;

    unsigned best_w = 0, best_h = 0, best_err = 0xffffffffu;
    for (unsigned tw = start; tw <= start + 64 && tw <= w; tw += 8) {
        unsigned th = (unsigned)((uint64_t)tw * h / w) & ~7u;
        if (th < floor_h) th = (floor_h + 7) & ~7u;
        if (th < 8 || th > h) continue;
        uint64_t lhs = (uint64_t)tw * h, rhs = (uint64_t)th * w;
        unsigned err = (unsigned)((lhs > rhs ? lhs - rhs : rhs - lhs) * 1000 /
                                  ((uint64_t)w * h));
        if (err < best_err) { best_err = err; best_w = tw; best_h = th; }
    }
    if (!best_w || !best_h) return false;
    scale->width = (uint16_t)best_w;
    scale->height = (uint16_t)best_h;
    *out_w = best_w;
    *out_h = best_h;
    return true;
}

// Bring the wanted longest side down until the frame fits the pixel budget, so
// a detail decode of a 12 megapixel photo asks for something PSRAM can hold
// rather than failing outright.
static unsigned target_for_pixels(unsigned w, unsigned h, unsigned target, uint64_t max_pixels)
{
    unsigned longest = w > h ? w : h;
    if (target > longest) target = longest;
    while (target > 64) {
        unsigned tw = w >= h ? target : (unsigned)((uint64_t)target * w / h);
        unsigned th = w >= h ? (unsigned)((uint64_t)target * h / w) : target;
        if ((uint64_t)tw * th <= max_pixels) break;
        target = target * 7 / 8;
    }
    return target;
}

static esp_err_t decode_jpeg(uint8_t *encoded, size_t size, media_image_t *image,
                             unsigned target, uint64_t max_pixels)
{
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_io_t io;
    jpeg_dec_header_info_t info;

    // Probe with a throwaway decoder just to learn the frame size, because the
    // scale has to be part of the configuration before the real decoder is
    // opened. Keeping the probe handle after closing it is what rebooted the
    // board on every start in the first build: the decode then ran on freed
    // memory and jumped into garbage.
    jpeg_dec_handle_t probe = NULL;
    jpeg_io_reset(&io, encoded, size);
    if (jpeg_dec_open(&config, &probe) != JPEG_ERR_OK) return ESP_FAIL;
    jpeg_error_t result = jpeg_dec_parse_header(probe, &io, &info);
    jpeg_dec_close(probe);
    if (result != JPEG_ERR_OK || !info.width || !info.height) return ESP_ERR_NOT_SUPPORTED;
    if ((uint64_t)info.width * info.height > IMAGE_MAX_PIXELS) return ESP_ERR_NOT_SUPPORTED;

    target = target_for_pixels(info.width, info.height, target, max_pixels);
    unsigned out_w = info.width, out_h = info.height;
    bool scale_ok = jpeg_pick_scale(info.width, info.height, target, &config.scale, &out_w, &out_h);

    jpeg_dec_handle_t decoder = NULL;
    jpeg_dec_header_info_t frame;
    if (scale_ok) {
        jpeg_io_reset(&io, encoded, size);
        if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK) {
            decoder = NULL;
        } else if (jpeg_dec_parse_header(decoder, &io, &frame) != JPEG_ERR_OK) {
            jpeg_dec_close(decoder);
            decoder = NULL;
        }
        if (!decoder) {
            // A refused scale is not fatal: retry at full size when that fits,
            // otherwise give up rather than blow the PSRAM budget.
            ESP_LOGW(TAG, "jpeg scale %ux%u refused", config.scale.width, config.scale.height);
            out_w = info.width;
            out_h = info.height;
            config.scale.width = config.scale.height = 0;
        }
    }
    if (!decoder) {
        // The 1:1 frame is the fallback, so it is the pixel budget that decides
        // whether it can be afforded at all.
        if ((uint64_t)out_w * out_h > max_pixels) return ESP_ERR_NOT_SUPPORTED;
        jpeg_io_reset(&io, encoded, size);
        if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK) return ESP_FAIL;
        if (jpeg_dec_parse_header(decoder, &io, &frame) != JPEG_ERR_OK) {
            jpeg_dec_close(decoder);
            return ESP_ERR_NOT_SUPPORTED;
        }
    }

    esp_err_t err = ESP_FAIL;
    int output_size = 0;
    if (jpeg_dec_get_outbuf_len(decoder, &output_size) != JPEG_ERR_OK || output_size <= 0) goto done;
    size_t need = (size_t)out_w * out_h * 2;
    // Headroom so a decoder that pads the last row cannot run past the buffer.
    // The old 32 bytes per row plus 4 KB was conservative enough to push a 3x
    // frame just past PSRAM's largest contiguous block; the decoder reports its
    // exact output length above, so a few bytes per row is ample slack.
    size_t alloc = ((size_t)output_size > need ? (size_t)output_size : need) + (size_t)out_h * 4 + 2048;
    ESP_LOGI(TAG, "jpeg %ux%u -> %ux%u out_len=%d alloc=%u", info.width, info.height, out_w,
             out_h, output_size, (unsigned)alloc);
    image->pixels = heap_caps_aligned_alloc(16, alloc, MALLOC_CAP_SPIRAM);
    if (!image->pixels) {
        ESP_LOGW(TAG, "decode alloc %u failed: free=%u largest=%u", (unsigned)alloc,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        err = ESP_ERR_NO_MEM; goto done;
    }
    io.outbuf = image->pixels;
    if (jpeg_dec_process(decoder, &io) != JPEG_ERR_OK) goto done;
    err = ESP_OK;
done:
    if (decoder) jpeg_dec_close(decoder);
    if (err != ESP_OK) { media_image_free(image); return err; }

    // Believe the byte count over the requested size: if the decoder rounded
    // the frame to its block grid, the width has to match its rows or the
    // picture comes out skewed.
    size_t produced = io.out_size > 0 ? (size_t)io.out_size : (size_t)output_size;
    if (produced >= 2) {
        size_t pixels = produced / 2;
        if (pixels != (size_t)out_w * out_h) {
            unsigned fit_w = 0, fit_h = 0, best = 0xffffffffu;
            unsigned from = out_w > 32 ? out_w - 32 : 8;
            for (unsigned cw = from; cw <= out_w + 32; cw += 8) {
                if (!cw || pixels % cw) continue;
                unsigned ch = (unsigned)(pixels / cw);
                if (ch > out_h + 32 || (out_h > 32 && ch + 32 < out_h)) continue;
                unsigned delta = ch > out_h ? ch - out_h : out_h - ch;
                if (delta < best) { best = delta; fit_w = cw; fit_h = ch; }
            }
            if (!fit_w) {
                ESP_LOGW(TAG, "jpeg unexpected output %u bytes for %ux%u", (unsigned)produced,
                         out_w, out_h);
                media_image_free(image);
                return ESP_FAIL;
            }
            ESP_LOGI(TAG, "jpeg frame fitted to %ux%u", fit_w, fit_h);
            out_w = fit_w;
            out_h = fit_h;
        }
    }

    int orientation = jpeg_orientation(encoded, size);
    unsigned width = out_w, height = out_h;
    if (!orient_rgb565(&image->pixels, &width, &height, orientation)) {
        media_image_free(image);
        return ESP_ERR_NO_MEM;
    }
    if (orientation > 1)
        ESP_LOGI(TAG, "exif orientation=%d rotated to %ux%u", orientation, width, height);
    image->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    image->descriptor.header.w = width;
    image->descriptor.header.h = height;
    image->descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
    image->descriptor.header.stride = width * 2;
    image->descriptor.data_size = (uint32_t)width * height * 2;
    image->descriptor.data = image->pixels;
    return ESP_OK;
}

// --- PNG -------------------------------------------------------------------

static esp_err_t decode_png(uint8_t *encoded, size_t size, media_image_t *image)
{
    png_image png = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&png, encoded, size)) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (!png.width || !png.height || (uint64_t)png.width * png.height > FULL_DECODE_MAX_PIXELS) goto done;
    // The panel only ever takes RGB565. Decoding to ARGB8888 kept 4 bytes per
    // pixel alive for as long as the picture was on screen (and made every
    // repaint blend it), so the conversion happens once, here.
    //
    // Dropping the alpha channel is only safe if the background is supplied:
    // PNG stores the colour of a transparent pixel and encoders leave whatever
    // they like there. A picture padded with a transparent border (very common
    // for images exported for a fixed canvas) then shows that hidden noise as
    // coloured stripes along the edges. Compositing against the viewer backdrop
    // makes those margins look exactly like the ones a letterboxed JPEG has.
    static const png_color backdrop = {0x10, 0x15, 0x1e};
    png.format = PNG_FORMAT_RGB;
    size_t rgb_size = PNG_IMAGE_SIZE(png);
    uint8_t *rgb = heap_caps_malloc(rgb_size, MALLOC_CAP_SPIRAM);
    if (!rgb) { err = ESP_ERR_NO_MEM; goto done; }
    if (!png_image_finish_read(&png, &backdrop, rgb, 0, NULL)) { free(rgb); goto done; }
    size_t count = (size_t)png.width * png.height;
    image->pixels = heap_caps_aligned_alloc(16, count * 2, MALLOC_CAP_SPIRAM);
    if (!image->pixels) { free(rgb); err = ESP_ERR_NO_MEM; goto done; }
    uint16_t *dst = (uint16_t *)image->pixels;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p = rgb + i * 3;
        dst[i] = (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
    }
    free(rgb);
    image->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    image->descriptor.header.w = png.width;
    image->descriptor.header.h = png.height;
    image->descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
    image->descriptor.header.stride = png.width * 2;
    image->descriptor.data_size = (uint32_t)count * 2;
    image->descriptor.data = image->pixels;
    err = ESP_OK;
done:
    png_image_free(&png);
    if (err != ESP_OK) media_image_free(image);
    return err;
}

// The companion poses are cut-out artwork: their transparent margins are part
// of the drawing, not padding. The RGB565 path above has to composite them
// onto a fixed dark backdrop, which is exactly the black rectangle the user
// sees around the character. Keep the alpha channel for these small PNGs and
// let LVGL blend the character over the room background instead.
//
// libpng's simplified API produces RGBA bytes in memory order; LVGL's
// ARGB8888 buffer is laid out as blue/green/red/alpha on this little-endian
// target, so the channels are swapped while copying.
esp_err_t media_image_decode_alpha(uint8_t *encoded, size_t size, media_image_t *image)
{
    png_image png = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&png, encoded, size)) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (!png.width || !png.height || (uint64_t)png.width * png.height > FULL_DECODE_MAX_PIXELS) goto done;
    png.format = PNG_FORMAT_RGBA;
    size_t rgba_size = PNG_IMAGE_SIZE(png);
    uint8_t *rgba = heap_caps_malloc(rgba_size, MALLOC_CAP_SPIRAM);
    if (!rgba) { err = ESP_ERR_NO_MEM; goto done; }
    if (!png_image_finish_read(&png, NULL, rgba, 0, NULL)) { free(rgba); goto done; }
    size_t count = (size_t)png.width * png.height;
    image->pixels = heap_caps_aligned_alloc(16, count * 4, MALLOC_CAP_SPIRAM);
    if (!image->pixels) { free(rgba); err = ESP_ERR_NO_MEM; goto done; }
    uint8_t *dst = (uint8_t *)image->pixels;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *src = rgba + i * 4;
        dst[i * 4 + 0] = src[2];
        dst[i * 4 + 1] = src[1];
        dst[i * 4 + 2] = src[0];
        dst[i * 4 + 3] = src[3];
    }
    free(rgba);
    image->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    image->descriptor.header.w = png.width;
    image->descriptor.header.h = png.height;
    image->descriptor.header.cf = LV_COLOR_FORMAT_ARGB8888;
    image->descriptor.header.stride = png.width * 4;
    image->descriptor.data_size = (uint32_t)count * 4;
    image->descriptor.data = image->pixels;
    err = ESP_OK;
done:
    png_image_free(&png);
    if (err != ESP_OK) media_image_free(image);
    return err;
}

static esp_err_t media_image_decode_ex(uint8_t *encoded, size_t size, media_image_t *image,
                                       unsigned target, uint64_t max_pixels)
{
    memset(image, 0, sizeof(*image));
    if (size < 8 || size > IMAGE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    if (encoded[0] == 0xff && encoded[1] == 0xd8) return decode_jpeg(encoded, size, image, target, max_pixels);
    if (!png_sig_cmp(encoded, 0, 8)) return decode_png(encoded, size, image);
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t media_image_decode(uint8_t *encoded, size_t size, media_image_t *image)
{
    return media_image_decode_ex(encoded, size, image, PHOTO_TARGET, FULL_DECODE_MAX_PIXELS);
}

static esp_err_t load_with(uint8_t *encoded, size_t size, media_image_t *image,
                           unsigned target, uint64_t max_pixels, const char *what)
{
    esp_err_t result = ESP_FAIL;
    int64_t start = esp_timer_get_time();
    if (size) result = media_image_decode_ex(encoded, size, image, target, max_pixels);
    ESP_LOGI(TAG, "%s result=%s size=%ux%u bytes=%u time_ms=%.2f", what, esp_err_to_name(result),
             image->descriptor.header.w, image->descriptor.header.h,
             (unsigned)image->descriptor.data_size, (esp_timer_get_time() - start) / 1000.0);
    return result;
}

// Read the file into PSRAM and decode it. Both the fitted decode and the detail
// decode go through here; the two differ only in how large a frame they ask for.
static esp_err_t load_file(const char *path, media_image_t *image, unsigned target,
                           uint64_t max_pixels, const char *what)
{
    memset(image, 0, sizeof(*image));
    struct stat info;
    if (stat(path, &info) || info.st_size <= 0 || info.st_size > IMAGE_MAX_BYTES)
        return ESP_ERR_INVALID_SIZE;
    size_t size = (size_t)info.st_size;
    uint8_t *encoded = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!encoded) return ESP_ERR_NO_MEM;
    FILE *file = fopen(path, "rb");
    if (!file) { free(encoded); return ESP_FAIL; }
    size_t read = fread(encoded, 1, size, file);
    fclose(file);
    esp_err_t result = load_with(encoded, read == size ? size : 0, image, target, max_pixels, what);
    free(encoded);
    return result;
}

esp_err_t media_image_load(const char *path, media_image_t *image)
{
    return load_file(path, image, PHOTO_TARGET, FULL_DECODE_MAX_PIXELS, "decode");
}

esp_err_t media_image_load_detail(const char *path, media_image_t *image, unsigned target_side)
{
    // load_file() reads the whole encoded file into PSRAM before the decoder
    // asks for its output buffer. Counting only the free heap overcommits by
    // the file size - 1.2 MB for a phone photo - which is why the 3x decode
    // kept failing with NO_MEM even with over 4 MB apparently free. Subtract
    // the file first, then split what remains between the output buffer and
    // headroom. target_for_pixels() trims the frame to that budget; the size
    // it lands on is still within the zoom's 1:1 tolerance, so the viewport
    // hands over to a sharp, unscaled copy instead of stretching the old one.
    size_t spare = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t encoded = 0;
    struct stat info;
    if (stat(path, &info) == 0 && info.st_size > 0 && info.st_size <= IMAGE_MAX_BYTES)
        encoded = (size_t)info.st_size;
    uint64_t usable = spare > encoded + 768 * 1024 ? spare - encoded - 512 * 1024 : 0;
    uint64_t pixels = MEDIA_IMAGE_DETAIL_PIXELS;
    uint64_t afford = usable / 2;
    if (afford < pixels) pixels = afford;
    if (pixels < 128 * 1024) return ESP_ERR_NO_MEM;
    return load_file(path, image, target_side, pixels, "detail decode");
}
