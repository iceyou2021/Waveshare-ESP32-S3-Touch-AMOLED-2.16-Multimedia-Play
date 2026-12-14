#include "files_ui.h"
#include "media_ui.h"
#include "reader_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "esp_vfs_fat.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PATH_SIZE = 512, PAGE_ROWS = 5 };
static lv_obj_t *page, *rows, *path_label, *status_label, *dialog, *input;
static char root_dir[PATH_SIZE], directory[PATH_SIZE], selected[PATH_SIZE];
static char entries[PAGE_ROWS][PATH_SIZE], query[96];
static unsigned page_no;
static int filter;

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, int x, int y, int width,
                       const lv_font_t *font, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_pos(obj, x, y);
    if (width) {
        lv_obj_set_width(obj, width);
        lv_label_set_long_mode(obj, LV_LABEL_LONG_DOT);
    }
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, text);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                        lv_event_cb_t callback, void *data)
{
    lv_obj_t *obj = box(parent, x, y, w, h, 0x203048);
    lv_obj_set_style_radius(obj, 13, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x34516d), LV_STATE_PRESSED);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    ui_input_attach(obj);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, data);
    lv_obj_center(label(obj, text, 0, 0, 0, &ui_font_16, 0xedf3fa));
    return obj;
}

static void render(void);

static void close_dialog(void)
{
    if (dialog) lv_obj_delete(dialog);
    dialog = input = NULL;
}

void files_ui_close(void)
{
    if (page) lv_obj_delete(page);
    page = rows = path_label = status_label = dialog = input = NULL;
}

static void dismiss(lv_event_t *event) { close_dialog(); }

static void back(lv_event_t *event)
{
    if (!strcmp(directory, root_dir)) {
        files_ui_close();
        return;
    }
    *strrchr(directory, '/') = '\0';
    query[0] = '\0';
    page_no = 0;
    render();
}

static void open_selected(lv_event_t *event)
{
    close_dialog();
    const char *ext = strrchr(selected, '.');
    if (ext && !strcasecmp(ext, ".txt")) {
        reader_ui_open_file(selected);
        if (reader_ui_active()) files_ui_close();
        else lv_label_set_text(status_label, "无法打开文件");
    } else if (media_ui_play_path(selected)) {
        files_ui_close();
    } else {
        lv_label_set_text(status_label, "无法打开文件，请重新扫描后重试");
    }
}

static void remove_selected(lv_event_t *event)
{
    struct stat info;
    bool ok = stat(selected, &info) == 0 && S_ISREG(info.st_mode) && unlink(selected) == 0;
    close_dialog();
    if (ok) {
        // A deleted track must not stay in the music resume record.
        media_ui_resume_rename(selected, NULL);
        media_ui_rescan();
        page_no = 0;
        render();
    }
    lv_label_set_text(status_label, ok ? "文件已删除" : "删除失败");
}

static void ask_delete(lv_event_t *event)
{
    close_dialog();
    dialog = box(page, 0, 0, 480, 480, 0x101a28);
    label(dialog, "永久删除这个文件？", 28, 82, 424, &ui_font_24, 0xffae91);
    lv_obj_t *name_area = box(dialog, 28, 141, 424, 166, 0x101a28);
    lv_obj_add_flag(name_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(name_area, LV_DIR_VER);
    lv_obj_t *name = label(name_area, basename_of(selected), 0, 0, 416, &ui_font_chat, 0xedf3fa);
    lv_label_set_long_mode(name, LV_LABEL_LONG_WRAP);
    button(dialog, "取消", 28, 340, 200, 52, dismiss, NULL);
    button(dialog, "确认删除", 252, 340, 200, 52, remove_selected, NULL);
}

static bool match_name(const char *name)
{
    size_t length = strlen(query);
    if (!length) return true;
    for (; *name; ++name)
        if (!strncasecmp(name, query, length)) return true;
    return false;
}

static void apply_input(lv_event_t *event)
{
    bool rename_file = lv_event_get_user_data(event) != NULL;
    const char *value = lv_textarea_get_text(input);
    if (!rename_file) {
        snprintf(query, sizeof(query), "%s", value);
        page_no = 0;
        close_dialog();
        render();
        return;
    }
    if (!value[0] || value[0] == '.' || value[0] == ' ' ||
        value[strlen(value) - 1] == ' ' || strpbrk(value, "/\\:*?<>|\"\r\n")) {
        lv_textarea_set_placeholder_text(input, "请输入有效文件名");
        lv_textarea_set_text(input, "");
        return;
    }
    const char *name = basename_of(selected);
    const char *extension = strrchr(name, '.');
    char target[PATH_SIZE];
    int length = snprintf(target, sizeof(target), "%.*s%s%s", (int)(name - selected),
                          selected, value, extension ? extension : "");
    struct stat info;
    bool unchanged = !strcmp(target, selected);
    bool ok = length > 0 && length < sizeof(target) &&
              (unchanged || (stat(target, &info) != 0 && rename(selected, target) == 0));
    close_dialog();
    if (ok && !unchanged) {
        // Keep the resume record pointing at the renamed track.
        media_ui_resume_rename(selected, target);
        media_ui_rescan();
        page_no = 0;
        render();
    }
    lv_label_set_text(status_label, ok ? "文件名已保存" : "重命名失败，文件名可能已存在");
}

static void keyboard_ready(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_READY) apply_input(event);
    else close_dialog();
}

static void edit_text(bool rename_file)
{
    close_dialog();
    dialog = box(page, 0, 0, 480, 480, 0x101a28);
    label(dialog, rename_file ? "重命名（保留后缀）" : "搜索文件名",
          24, 25, 430, &ui_font_24, 0xedf3fa);
    input = lv_textarea_create(dialog);
    lv_obj_set_pos(input, 24, 88);
    lv_obj_set_size(input, 432, 57);
    lv_obj_set_style_text_font(input, &ui_font_chat, 0);
    lv_textarea_set_one_line(input, true);
    lv_textarea_set_max_length(input, rename_file ? 100 : sizeof(query) - 1);
    lv_textarea_set_placeholder_text(input, rename_file ? "输入新文件名" : "字母或数字，留空显示全部");
    if (!rename_file) lv_textarea_set_text(input, query);
    void *mode = rename_file ? page : NULL;
    button(dialog, "取消", 24, 160, 202, 46, dismiss, NULL);
    button(dialog, "确定", 254, 160, 202, 46, apply_input, mode);
    lv_obj_t *keyboard = lv_keyboard_create(dialog);
    lv_obj_set_size(keyboard, 480, 244);
    lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(keyboard, input);
    lv_obj_add_event_cb(keyboard, keyboard_ready, LV_EVENT_READY, mode);
    lv_obj_add_event_cb(keyboard, keyboard_ready, LV_EVENT_CANCEL, mode);
}

static void search(lv_event_t *event) { edit_text(false); }
static void rename_clicked(lv_event_t *event) { edit_text(true); }

static void choose(lv_event_t *event)
{
    const char *path = lv_event_get_user_data(event);
    struct stat info;
    if (stat(path, &info)) {
        lv_label_set_text(status_label, "文件已不可用");
        return;
    }
    if (S_ISDIR(info.st_mode)) {
        snprintf(directory, sizeof(directory), "%s", path);
        query[0] = '\0';
        page_no = 0;
        render();
        return;
    }
    snprintf(selected, sizeof(selected), "%s", path);
    dialog = box(page, 0, 0, 480, 480, 0x101a28);
    label(dialog, basename_of(selected), 24, 74, 432, &ui_font_chat, 0xedf3fa);
    lv_label_set_text_fmt(label(dialog, "", 24, 112, 432, &ui_font_16, 0x9aabc2),
                          "%lu KB", (unsigned long)((info.st_size + 1023ULL) / 1024));
    const char *ext = strrchr(selected, '.');
    bool openable = media_ui_file_kind(selected) || (ext && !strcasecmp(ext, ".txt"));
    if (openable)
        button(dialog, "打开", 24, 169, 432, 55, open_selected, NULL);
    button(dialog, "重命名", 24, 244, 206, 54, rename_clicked, NULL);
    button(dialog, "删除", 250, 244, 206, 54, ask_delete, NULL);
    button(dialog, "返回列表", 24, 326, 432, 54, dismiss, NULL);
}

static void page_step(lv_event_t *event)
{
    if (lv_event_get_user_data(event)) ++page_no;
    else if (page_no) --page_no;
    render();
}

static void refresh(lv_event_t *event)
{
    media_ui_rescan();
    page_no = 0;
    render();
}

static bool add_row(const char *path, bool is_dir, unsigned *matched, unsigned *shown)
{
    if (!match_name(basename_of(path))) return false;
    if ((*matched)++ < page_no * PAGE_ROWS) return false;
    if (*shown == PAGE_ROWS) return true;
    unsigned row = (*shown)++;
    snprintf(entries[row], sizeof(entries[row]), "%s", path);
    lv_obj_t *item = button(rows, "", 0, row * 55, 432, 49, choose, entries[row]);
    label(item, is_dir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE, 13, 13, 0,
          &ui_font_16, is_dir ? 0x79c6df : 0x8aa4c3);
    label(item, basename_of(path), 44, 11, 374, &ui_font_chat, 0xedf3fa);
    return false;
}

static void render(void)
{
    if (rows) lv_obj_delete(rows);
    rows = box(page, 24, 140, 432, 322, 0x0b111a);
    lv_label_set_text_fmt(path_label, "%s%s%s", directory + strlen("/sdcard"),
                          query[0] ? "  /  " : "", query);
    if (!query[0] && !strcmp(directory, "/sdcard")) lv_label_set_text(path_label, "TF 卡根目录");
    uint64_t total, free_bytes;
    if (esp_vfs_fat_info("/sdcard", &total, &free_bytes) == ESP_OK)
        lv_label_set_text_fmt(status_label, "可用 %lu / %lu MB",
                              (unsigned long)(free_bytes >> 20), (unsigned long)(total >> 20));
    else lv_label_set_text(status_label, "存储卡不可用");
    unsigned matched = 0, shown = 0;
    bool more = false;
    if (filter > 0 && query[0] && !strcmp(directory, "/sdcard")) {
        int kind;
        const char *path;
        for (unsigned i = 0; (path = media_ui_indexed_path(i, &kind)); ++i) {
            if (kind == filter && add_row(path, false, &matched, &shown)) {
                more = true;
                break;
            }
        }
    } else {
        DIR *dir = opendir(directory);
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir))) {
                if (entry->d_name[0] == '.' || !strcasecmp(entry->d_name, "System Volume Information"))
                    continue;
                bool is_dir = entry->d_type == DT_DIR;
                if (!is_dir && filter > 0 && media_ui_file_kind(entry->d_name) != filter) continue;
                char path[PATH_SIZE];
                int length = snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
                if (length <= 0 || length >= sizeof(path)) continue;
                if (add_row(path, is_dir, &matched, &shown)) {
                    more = true;
                    break;
                }
            }
            closedir(dir);
        }
    }
    if (!shown) label(rows, "没有找到文件", 12, 30, 405, &ui_font_20, 0x9aabc2);
    lv_obj_t *previous = button(rows, LV_SYMBOL_LEFT, 0, 276, 100, 46, page_step, NULL);
    lv_obj_t *next = button(rows, LV_SYMBOL_RIGHT, 332, 276, 100, 46, page_step, page);
    if (!page_no) lv_obj_add_flag(previous, LV_OBJ_FLAG_HIDDEN);
    if (!more) lv_obj_add_flag(next, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *number = label(rows, "", 0, 284, 0, &ui_font_16, 0x9aabc2);
    lv_label_set_text_fmt(number, "%u", page_no + 1);
    lv_obj_align(number, LV_ALIGN_BOTTOM_MID, 0, -10);
}

void files_ui_open(int kind, const char *root)
{
    files_ui_close();
    filter = kind;
    snprintf(root_dir, sizeof(root_dir), "%s", root);
    snprintf(directory, sizeof(directory), "%s", root);
    query[0] = '\0';
    page_no = 0;
    page = box(lv_screen_active(), 0, 0, 480, 480, 0x0b111a);
    lv_obj_t *back_button = button(page, LV_SYMBOL_LEFT, 24, 16, 46, 46, back, NULL);
    lv_obj_set_ext_click_area(back_button, 12);
    const char *title = !strcmp(root, "/sdcard/recordings") ? "录音文件" :
        kind == MEDIA_PHOTO ? "查找图片" : kind == MEDIA_VIDEO ? "查找视频" :
        kind == MEDIA_MUSIC ? "查找音乐" : "文件管理";
    label(page, title, 88, 21, 188, &ui_font_24, 0xedf3fa);
    button(page, "搜索", 324, 16, 67, 46, search, NULL);
    button(page, LV_SYMBOL_REFRESH, 405, 16, 51, 46, refresh, NULL);
    path_label = label(page, "", 24, 73, 432, &ui_font_chat, 0xedf3fa);
    status_label = label(page, "", 24, 106, 432, &ui_font_16, 0x9aabc2);
    render();
}
