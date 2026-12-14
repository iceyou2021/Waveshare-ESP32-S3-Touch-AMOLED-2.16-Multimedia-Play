#include "reader_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"
#include "nvs.h"
#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define TAG "reader"
#define PATH_MAX_LEN 512
#define MAX_BOOKS 48
#define TEXT_WINDOW (16 * 1024)
enum { BODY_Y = 78, FOOTER_Y = 448, MAX_LINE_CHARS = 22, MAX_PAGE_LINES = 14 };
static const struct { const lv_font_t *font; unsigned size, columns; } reader_fonts[] = {
    {&ui_font_chat, 18, 22}, {&ui_font_reader_22, 22, 18}, {&ui_font_reader_26, 26, 16},
};
static uint8_t font_index = 1;
// Extra pixels between lines. The page height is derived from this, so changing
// it repaginates the book instead of only spacing the current page out.
static const int reader_gaps[] = {1, 4, 8};
static uint8_t gap_index = 1;
// The reader used to be dark-only. A page of text on a dark panel at night is
// easier on the eyes with a warm paper tone, so the palette is a setting now.
static const struct { uint32_t bg, body, dim; const char *name; } reader_themes[] = {
    {0x0d1015, 0xdbe4ec, 0x8b97a6, "深色"},
    {0xf3ede2, 0x2c2620, 0x8a7f6d, "米色"},
    {0xe9ecf0, 0x23282e, 0x7b848f, "浅灰"},
    {0x121a14, 0xd8e3d2, 0x80917e, "墨绿"},
};
static uint8_t theme_index;

static lv_obj_t *page;                  // list screen or reading screen
static lv_obj_t *title_label, *body_label, *footer_label;
static lv_obj_t *settings_layer;        // the "阅读设置" overlay, NULL when closed
static char (*books)[PATH_MAX_LEN];     // full paths of the found files
static int book_count;

static FILE *book;
static uint32_t book_size, window_no, window_start, window_end;
static bool has_bom;
static char *text;
static uint32_t text_len;
static uint32_t *line_off;
static uint32_t reading_offset;
static uint32_t bookmark_offset;        // 0 means "no bookmark in this book"
static int line_count, page_index;
static char book_path[PATH_MAX_LEN];
static char page_buffer[MAX_PAGE_LINES * (MAX_LINE_CHARS * 4 + 1) + 1];

static int line_gap(void) { return reader_gaps[gap_index]; }

static int page_lines(void)
{
    int height = lv_font_get_line_height(reader_fonts[font_index].font) + line_gap();
    return LV_MIN(MAX_PAGE_LINES, (FOOTER_Y - BODY_Y + line_gap()) / height);
}

static uint32_t page_offset(void)
{
    return line_count ? line_off[LV_MIN(page_index * page_lines(), line_count - 1)] : 0;
}

static void restore_offset(uint32_t offset)
{
    int line = 0;
    while (line + 1 < line_count && line_off[line + 1] <= offset) ++line;
    page_index = line / page_lines();
}

static uint32_t color_bg(void) { return reader_themes[theme_index].bg; }

static lv_obj_t *label_at(lv_obj_t *parent, const char *text, int x, int y,
                          const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void format_page(void);

static void free_book(void)
{
    if (book) fclose(book);
    book = NULL;
    free(text);
    free(line_off);
    text = NULL;
    line_off = NULL;
    text_len = 0;
    line_count = 0;
    page_index = 0;
}

// NVS keys are limited to 15 characters. Hash the full path so books
// with the same name in different folders keep independent positions.
static void hash_key(char key[16], char prefix)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)book_path; *p; ++p) {
        hash ^= *p;
        hash *= UINT64_C(1099511628211);
    }
    snprintf(key, 16, "%c%014" PRIx64, prefix, hash & UINT64_C(0x00ffffffffffffff));
}

static void book_key(char key[16]) { hash_key(key, 'r'); }
// A bookmark is a second, independent slot per book: "b" instead of "r".
static void bookmark_key(char key[16]) { hash_key(key, 'b'); }

static void save_bookmark(void)
{
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READWRITE, &handle) != ESP_OK) return;
    char key[16];
    bookmark_key(key);
    if (nvs_set_u32(handle, key, bookmark_offset) == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
}

static uint32_t load_bookmark(void)
{
    uint32_t offset = 0;
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READONLY, &handle) == ESP_OK) {
        char key[16];
        bookmark_key(key);
        nvs_get_u32(handle, key, &offset);
        nvs_close(handle);
    }
    return offset;
}

static void save_position(void)
{
    if (!book || !line_count) return;
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READWRITE, &handle) != ESP_OK) return;
    char key[16];
    book_key(key);
    if (nvs_set_u32(handle, key, reading_offset) == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
}

static void build_lines(void)
{
    int count = 0;
    uint32_t index = 0;
    while (index < text_len) {
        line_off[count++] = index;
        unsigned used = 0;
        while (index < text_len) {
            unsigned char lead = (unsigned char)text[index];
            if (lead == '\n' || lead == '\r') {
                ++index;
                if (lead == '\r' && index < text_len && text[index] == '\n') ++index;
                break;
            }
            if (used == reader_fonts[font_index].columns) break;
            int step = 1;
            if (lead >= 0xf0) step = 4;
            else if (lead >= 0xe0) step = 3;
            else if (lead >= 0xc0) step = 2;
            index = LV_MIN(text_len, index + (uint32_t)step);
            ++used;
        }
    }
    line_count = count;
}

static uint32_t window_boundary(uint32_t position)
{
    if (position == 0) return has_bom ? 3 : 0;
    if (position >= book_size) return book_size;
    if (fseek(book, position - 1, SEEK_SET)) return position;
    int previous = fgetc(book);
    int byte = fgetc(book);
    // Preserve UTF-8 characters and Windows line endings across windows.
    while (position < book_size && byte != EOF &&
           ((byte & 0xc0) == 0x80 || (previous == '\r' && byte == '\n'))) {
        ++position;
        previous = byte;
        byte = fgetc(book);
    }
    return position;
}

static bool load_window(uint32_t number)
{
    uint32_t start = window_boundary(number * TEXT_WINDOW);
    uint32_t end = window_boundary((number + 1) * TEXT_WINDOW);
    if (end <= start || end - start > TEXT_WINDOW + 4 || fseek(book, start, SEEK_SET)) return false;
    if (fread(text, 1, end - start, book) != end - start) return false;
    window_no = number;
    window_start = start;
    window_end = end;
    text_len = end - start;
    build_lines();
    return line_count > 0;
}

static void format_page(void)
{
    if (!line_count) {
        lv_label_set_text(body_label, "");
        lv_label_set_text(footer_label, "");
        return;
    }
    int rows = page_lines();
    int first = page_index * rows;
    if (first >= line_count) {
        page_index = (line_count - 1) / rows;
        first = page_index * rows;
    }
    size_t used = 0;
    for (int row = 0; row < rows && first + row < line_count; ++row) {
        uint32_t start = line_off[first + row];
        uint32_t end = (first + row + 1 < line_count) ? line_off[first + row + 1] : text_len;
        for (uint32_t i = start; i < end && used + 2 < sizeof(page_buffer); ++i) {
            if (text[i] == '\n' || text[i] == '\r') break;
            page_buffer[used++] = text[i];
        }
        if (row + 1 < rows && first + row + 1 < line_count) page_buffer[used++] = '\n';
    }
    page_buffer[used] = 0;
    lv_label_set_text(body_label, page_buffer);
    int pages = (line_count + rows - 1) / rows;
    if (book_size <= TEXT_WINDOW) {
        lv_label_set_text_fmt(footer_label, "%d / %d", page_index + 1, pages);
    } else {
        uint32_t end = first + rows < line_count ? line_off[first + rows] : text_len;
        lv_label_set_text_fmt(footer_label, "阅读进度 %u%%",
                              (unsigned)(((uint64_t)window_start + end) * 100 / book_size));
    }
}

static void open_book(const char *path);

static void store_u8(const char *key, uint8_t value)
{
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READWRITE, &handle) != ESP_OK) return;
    if (nvs_set_u8(handle, key, value) == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
}

static void set_font_size(int index)
{
    font_index = (uint8_t)index;
    build_lines();
    restore_offset(reading_offset - window_start);
    lv_obj_set_style_text_font(body_label, reader_fonts[font_index].font, 0);
    format_page();
    store_u8("reader_font", font_index);
}

static void set_line_gap(int index)
{
    gap_index = (uint8_t)index;
    lv_obj_set_style_text_line_space(body_label, line_gap(), 0);
    restore_offset(reading_offset - window_start);
    format_page();
    store_u8("reader_gap", gap_index);
}

// Jump to a byte position, loading whichever 16 KB window holds it.
static bool seek_to(uint32_t target)
{
    if (!book_size) return false;
    if (target >= book_size) target = book_size - 1;
    if (!load_window(target / TEXT_WINDOW)) return false;
    reading_offset = LV_MAX(target, window_start);
    restore_offset(reading_offset - window_start);
    format_page();
    save_position();
    return true;
}

static void apply_theme(void)
{
    lv_obj_set_style_bg_color(page, lv_color_hex(reader_themes[theme_index].bg), 0);
    if (body_label) lv_obj_set_style_text_color(body_label,
        lv_color_hex(reader_themes[theme_index].body), 0);
    if (footer_label) lv_obj_set_style_text_color(footer_label,
        lv_color_hex(reader_themes[theme_index].dim), 0);
    if (title_label) lv_obj_set_style_text_color(title_label,
        lv_color_hex(reader_themes[theme_index].dim), 0);
    store_u8("reader_bg", theme_index);
}

static void settings_close(void)
{
    if (!settings_layer) return;
    lv_obj_t *old = settings_layer;
    settings_layer = NULL;
    lv_obj_delete(old);
}

static void settings_dismissed(lv_event_t *event)
{
    (void)event;
    settings_close();
}

static lv_obj_t *reader_pill(lv_obj_t *parent, int x, int y, int w, const char *text,
                             bool active, lv_event_cb_t callback, void *user_data)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, 40);
    lv_obj_set_style_radius(button, 14, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(active ? 0x2f7fbf : 0x1c2430), 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x3a8fd0), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    ui_input_attach(button);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);
    lv_obj_center(label_at(button, text, 0, 0, &ui_font_20, active ? 0xffffff : 0xdbe7f2));
    return button;
}

static void settings_row_label(lv_obj_t *card, const char *text, int y)
{
    label_at(card, text, 18, y + 11, &ui_font_16, 0x8b97a6);
}

// --- setting callbacks ------------------------------------------------------
// Every callback rebuilds the sheet so the highlighted pill follows the state.

static void settings_rebuild(void);

static void font_chosen(lv_event_t *event)
{
    set_font_size((int)(intptr_t)lv_event_get_user_data(event));
    settings_rebuild();
}

static void gap_chosen(lv_event_t *event)
{
    set_line_gap((int)(intptr_t)lv_event_get_user_data(event));
    settings_rebuild();
}

static void theme_chosen(lv_event_t *event)
{
    theme_index = (uint8_t)(intptr_t)lv_event_get_user_data(event);
    apply_theme();
    settings_rebuild();
}

static void bookmark_set(lv_event_t *event)
{
    (void)event;
    bookmark_offset = reading_offset ? reading_offset : 1;
    save_bookmark();
    settings_rebuild();
}

static void bookmark_jump(lv_event_t *event)
{
    (void)event;
    if (!bookmark_offset) return;
    settings_close();
    seek_to(bookmark_offset);
}

static void percent_jump(lv_event_t *event)
{
    unsigned percent = (unsigned)(intptr_t)lv_event_get_user_data(event);
    settings_close();
    seek_to((uint32_t)((uint64_t)book_size * percent / 100));
}

static void settings_open(void)
{
    settings_close();
    lv_obj_t *veil = lv_obj_create(page);
    lv_obj_remove_style_all(veil);
    lv_obj_set_pos(veil, 0, 0);
    lv_obj_set_size(veil, 480, 480);
    lv_obj_set_style_bg_color(veil, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(veil, LV_OPA_70, 0);
    lv_obj_add_flag(veil, LV_OBJ_FLAG_CLICKABLE);
    ui_input_attach(veil);
    lv_obj_add_event_cb(veil, settings_dismissed, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(veil);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 30, 44);
    lv_obj_set_size(card, 420, 392);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x141a22), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    label_at(card, "阅读设置", 20, 14, &ui_font_20, 0xdbe7f2);

    settings_row_label(card, "字号", 56);
    for (int i = 0; i < (int)(sizeof(reader_fonts) / sizeof(reader_fonts[0])); ++i) {
        char text[8];
        snprintf(text, sizeof(text), "%u", reader_fonts[i].size);
        reader_pill(card, 92 + i * 100, 52, 92, text, font_index == i,
                    font_chosen, (void *)(intptr_t)i);
    }

    settings_row_label(card, "行距", 112);
    static const char *gap_names[] = {"紧", "标准", "松"};
    for (int i = 0; i < 3; ++i)
        reader_pill(card, 92 + i * 100, 108, 92, gap_names[i], gap_index == i,
                    gap_chosen, (void *)(intptr_t)i);

    settings_row_label(card, "底色", 168);
    for (int i = 0; i < (int)(sizeof(reader_themes) / sizeof(reader_themes[0])); ++i)
        reader_pill(card, 92 + i * 74, 164, 68, reader_themes[i].name, theme_index == i,
                    theme_chosen, (void *)(intptr_t)i);

    settings_row_label(card, "书签", 224);
    reader_pill(card, 92, 220, 140, bookmark_offset ? "更新书签" : "标记书签", false,
                bookmark_set, NULL);
    reader_pill(card, 242, 220, 140, "跳到书签", false, bookmark_jump, NULL);

    settings_row_label(card, "跳转", 284 + 0);
    for (int i = 0; i < 5; ++i) {
        char text[8];
        snprintf(text, sizeof(text), "%d%%", (i + 1) * 20);
        reader_pill(card, 92 + i * 62, 280, 56, text, false,
                    percent_jump, (void *)(intptr_t)((i + 1) * 20));
    }

    lv_obj_t *hint = label_at(card, "点击空白处关闭", 0, 350, &ui_font_16, 0x6f7b89);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 356);

    settings_layer = veil;
}

static void settings_rebuild(void)
{
    settings_open();
}

static void settings_clicked(lv_event_t *event)
{
    (void)event;
    settings_open();
}

static void turn(int direction)
{
    int rows = page_lines();
    int pages = (line_count + rows - 1) / rows;
    int next = page_index + direction;
    if (next < 0) {
        if (!window_no || !load_window(window_no - 1)) return;
        page_index = (line_count - 1) / rows;
    } else if (next >= pages) {
        if (window_end >= book_size || !load_window(window_no + 1)) return;
        page_index = 0;
    } else {
        page_index = next;
    }
    reading_offset = window_start + page_offset();
    format_page();
    if (page_index % 10 == 0) save_position();
}

static void body_clicked(lv_event_t *event)
{
    lv_indev_t *indev = lv_indev_active();
    lv_point_t point = {0};
    if (indev) lv_indev_get_point(indev, &point);
    turn(point.x < 240 ? -1 : 1);
}

static void close_reader(void)
{
    save_position();
    free_book();
    settings_layer = NULL;   // the sheet lives on `page` and dies with it
    book_path[0] = 0;
    bookmark_offset = 0;
    lv_obj_t *old = page;
    page = NULL;
    title_label = body_label = footer_label = NULL;
    if (old) {
        ui_nav_pop(old);
        ui_nav_forget(old);
        lv_obj_delete(old);
    }
}

// The reader owns a real screen. An object layered on top of the home screen
// is not composited on this panel, so the page would stay invisible.
static lv_obj_t *new_page(void)
{
    lv_obj_t *old = page;
    page = NULL;
    title_label = body_label = footer_label = NULL;
    page = lv_obj_create(NULL);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(color_bg()), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    if (old) {
        // Build the replacement first: open_book() calls this while the book list
        // is still the active screen, so deleting it up front left the display
        // without a valid screen until the new page was loaded.
        ui_nav_forget(old);
        lv_obj_delete(old);
    }
    return page;
}

static void back_clicked(lv_event_t *event) { close_reader(); }

static void make_back(void)
{
    lv_obj_t *back = lv_button_create(page);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x1c2430), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *glyph = label_at(back, LV_SYMBOL_LEFT, 0, 0, &ui_font_20, 0xdbe7f2);
    lv_obj_center(glyph);
}

static void book_clicked(lv_event_t *event)
{
    open_book((const char *)lv_event_get_user_data(event));
}

static void open_book(const char *path)
{
    free_book();
    snprintf(book_path, sizeof(book_path), "%s", path);
    book = fopen(path, "rb");
    if (!book) goto unavailable;
    if (fseek(book, 0, SEEK_END)) goto unavailable;
    long size = ftell(book);
    if (size <= 0) goto unavailable;
    rewind(book);
    unsigned char bom[3];
    has_bom = fread(bom, 1, sizeof(bom), book) == sizeof(bom) &&
              bom[0] == 0xef && bom[1] == 0xbb && bom[2] == 0xbf;
    book_size = (uint32_t)size;
    text = heap_caps_malloc(TEXT_WINDOW + 4, MALLOC_CAP_SPIRAM);
    line_off = heap_caps_malloc((TEXT_WINDOW + 4) * sizeof(*line_off), MALLOC_CAP_SPIRAM);
    if (!text || !line_off) goto unavailable;

    uint32_t resume = has_bom ? 3 : 0;
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READONLY, &handle) == ESP_OK) {
        char key[16];
        book_key(key);
        if (nvs_get_u32(handle, key, &resume) != ESP_OK) {
            char stored[PATH_MAX_LEN];
            size_t length = sizeof(stored);
            uint32_t legacy;
            if (nvs_get_str(handle, "book_path", stored, &length) == ESP_OK &&
                strcmp(stored, path) == 0 && nvs_get_u32(handle, "book_pos", &legacy) == ESP_OK)
                resume += LV_MIN(legacy, book_size);
        }
        nvs_close(handle);
    }
    bookmark_offset = load_bookmark();
    resume = LV_MIN(resume, book_size - 1);
    if (!load_window(resume / TEXT_WINDOW)) goto unavailable;
    reading_offset = LV_MAX(resume, window_start);
    restore_offset(reading_offset - window_start);

    new_page();

    // Page-turn surface goes in first so every later widget paints on top of it;
    // the labels are not clickable, so their taps fall through to this layer.
    lv_obj_t *surface = lv_obj_create(page);
    lv_obj_remove_style_all(surface);
    lv_obj_set_pos(surface, 0, 0);
    lv_obj_set_size(surface, 480, 480);
    lv_obj_set_style_bg_opa(surface, LV_OPA_TRANSP, 0);
    lv_obj_set_ext_click_area(surface, 0);
    ui_input_attach(surface);
    lv_obj_add_event_cb(surface, body_clicked, LV_EVENT_CLICKED, NULL);

    const char *name = strrchr(path, '/');
    title_label = label_at(page, name ? name + 1 : path, 88, 26, &ui_font_20,
                           reader_themes[theme_index].dim);
    lv_obj_set_width(title_label, 236);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);

    make_back();
    lv_obj_t *font_button = lv_button_create(page);
    lv_obj_remove_style_all(font_button);
    lv_obj_set_pos(font_button, 340, 16);
    lv_obj_set_size(font_button, 116, 46);
    lv_obj_set_style_radius(font_button, 16, 0);
    lv_obj_set_style_bg_color(font_button, lv_color_hex(0x1c2430), 0);
    lv_obj_set_style_bg_color(font_button, lv_color_hex(0x24303f), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(font_button, LV_OPA_COVER, 0);
    ui_input_attach(font_button);
    lv_obj_add_event_cb(font_button, settings_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_center(label_at(font_button, "阅读设置", 0, 0, &ui_font_16, 0xdbe7f2));

    body_label = lv_label_create(page);
    lv_obj_set_pos(body_label, 24, BODY_Y);
    lv_obj_set_width(body_label, 432);
    lv_obj_set_style_text_font(body_label, reader_fonts[font_index].font, 0);
    lv_obj_set_style_text_color(body_label, lv_color_hex(reader_themes[theme_index].body), 0);
    lv_obj_set_style_text_line_space(body_label, line_gap(), 0);
    lv_label_set_long_mode(body_label, LV_LABEL_LONG_CLIP);

    footer_label = label_at(page, "", 0, FOOTER_Y, &ui_font_16, reader_themes[theme_index].dim);
    lv_obj_align(footer_label, LV_ALIGN_TOP_MID, 0, FOOTER_Y);

    format_page();
    lv_screen_load(page);
    ESP_LOGI(TAG, "opened %s bytes=%" PRIu32 " offset=%" PRIu32, path, book_size, reading_offset);
    return;

unavailable:
    free_book();
    ESP_LOGW(TAG, "cannot read %s", path);
    if (!page) close_reader();
}

static void scan_dir(const char *directory)
{
    DIR *dir = opendir(directory);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) && book_count < MAX_BOOKS) {
        const char *name = entry->d_name;
        size_t length = strlen(name);
        if (length < 5 || name[0] == '.') continue;
        if (strcasecmp(name + length - 4, ".txt") != 0) continue;
        snprintf(books[book_count], PATH_MAX_LEN, "%s/%s", directory, name);
        ++book_count;
    }
    closedir(dir);
}

static void begin_reader(void)
{
    if (page) close_reader();
    ui_nav_push();
    nvs_handle_t handle;
    if (nvs_open("media", NVS_READONLY, &handle) == ESP_OK) {
        uint8_t stored;
        if (nvs_get_u8(handle, "reader_font", &stored) == ESP_OK &&
            stored < sizeof(reader_fonts) / sizeof(reader_fonts[0]))
            font_index = stored;
        if (nvs_get_u8(handle, "reader_gap", &stored) == ESP_OK && stored < 3)
            gap_index = stored;
        if (nvs_get_u8(handle, "reader_bg", &stored) == ESP_OK &&
            stored < sizeof(reader_themes) / sizeof(reader_themes[0]))
            theme_index = stored;
        nvs_close(handle);
    }
}

void reader_ui_open_file(const char *path)
{
    begin_reader();
    open_book(path);
}

void reader_ui_open(void)
{
    begin_reader();
    if (!books) books = heap_caps_malloc(sizeof(*books) * MAX_BOOKS, MALLOC_CAP_SPIRAM);
    book_count = 0;
    if (books) {
        scan_dir("/sdcard");
        scan_dir("/sdcard/books");
        scan_dir("/sdcard/txt");
    }

    new_page();

    // The list screen wears the reading theme as well, so its heading has to
    // follow it: a fixed near-white title disappeared on the warm paper
    // background (the dark rows stayed readable, the title did not).
    label_at(page, "阅读", 88, 21, &ui_font_28, reader_themes[theme_index].body);
    make_back();

    if (!book_count) {
        label_at(page, "SD 卡里没有找到 txt 文件", 24, 200, &ui_font_16,
                 reader_themes[theme_index].dim);
        lv_screen_load(page);
        ESP_LOGW(TAG, "no books found, page=%p", page);
        return;
    }

    lv_obj_t *list = lv_obj_create(page);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 16, 84);
    lv_obj_set_size(list, 448, 380);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    for (int i = 0; i < book_count; ++i) {
        const char *name = strrchr(books[i], '/');
        lv_obj_t *row = lv_button_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 448, 62);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x18202b), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x24303f), LV_STATE_PRESSED);
        ui_input_attach(row);
        lv_obj_add_event_cb(row, book_clicked, LV_EVENT_CLICKED, books[i]);
        lv_obj_t *text_label = label_at(row, name ? name + 1 : books[i], 20, 0, &ui_font_20, 0xdbe4ec);
        lv_obj_set_width(text_label, 400);
        lv_label_set_long_mode(text_label, LV_LABEL_LONG_DOT);
        lv_obj_align(text_label, LV_ALIGN_LEFT_MID, 20, 0);
    }
    lv_screen_load(page);
    ESP_LOGI(TAG, "list page=%p books=%d children=%d", page, book_count,
             (int)lv_obj_get_child_count(page));
}

void reader_ui_close(void) { close_reader(); }

bool reader_ui_active(void) { return page != NULL; }
