#include "game_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "esp_log.h"
#include "esp_random.h"
#include "lvgl.h"
#include <stdio.h>

#define TAG "game"
#define TILE 88
#define GAP 8
#define BOARD_X 52
#define BOARD_Y 96

static lv_obj_t *page;
static lv_obj_t *tiles[16], *tile_labels[16];
static lv_obj_t *score_label, *status_label;
static int board[16];
static unsigned score;
static bool finished;

static uint32_t tile_color(int value)
{
    switch (value) {
        case 0: return 0x1b2431;
        case 2: return 0x2c3a4a;
        case 4: return 0x38506a;
        case 8: return 0x2f6f8f;
        case 16: return 0x2b8aa8;
        case 32: return 0x2a9f8c;
        case 64: return 0x4aa96b;
        case 128: return 0xb99a48;
        case 256: return 0xc48337;
        case 512: return 0xc8603a;
        case 1024: return 0xc2464a;
        default: return 0xb83a86;
    }
}

static void refresh_tiles(void)
{
    for (int i = 0; i < 16; ++i) {
        int value = board[i];
        lv_obj_set_style_bg_color(tiles[i], lv_color_hex(tile_color(value)), 0);
        if (!value) {
            lv_label_set_text(tile_labels[i], "");
        } else {
            lv_label_set_text_fmt(tile_labels[i], "%d", value);
            lv_obj_set_style_text_color(tile_labels[i],
                                        lv_color_hex(value <= 4 ? 0xdbe4ec : 0x14202c), 0);
            lv_obj_set_style_text_font(tile_labels[i],
                                       value >= 1000 ? &ui_font_24 : &ui_font_28, 0);
        }
    }
    lv_label_set_text_fmt(score_label, "分数 %u", score);
}

static void spawn_tile(void)
{
    int empty[16], count = 0;
    for (int i = 0; i < 16; ++i)
        if (!board[i]) empty[count++] = i;
    if (!count) return;
    board[empty[esp_random() % (uint32_t)count]] = (esp_random() % 10) ? 2 : 4;
}

static bool moves_left(void)
{
    for (int i = 0; i < 16; ++i) {
        if (!board[i]) return true;
        int row = i / 4, column = i % 4;
        if (column < 3 && board[i] == board[i + 1]) return true;
        if (row < 3 && board[i] == board[i + 4]) return true;
    }
    return false;
}

// Returns false when the swipe changed nothing.
static bool move_board(int direction)
{
    bool moved = false;
    unsigned gained = 0;
    for (int line = 0; line < 4; ++line) {
        int value[4], index[4];
        for (int k = 0; k < 4; ++k) {
            int row, column;
            switch (direction) {
                case 0: row = line; column = k; break;        // left
                case 1: row = line; column = 3 - k; break;    // right
                case 2: row = k; column = line; break;        // up
                default: row = 3 - k; column = line; break;   // down
            }
            index[k] = row * 4 + column;
            value[k] = board[index[k]];
        }
        int packed[4] = {0, 0, 0, 0}, count = 0;
        for (int k = 0; k < 4; ++k)
            if (value[k]) packed[count++] = value[k];
        for (int k = 0; k < 3; ++k) {
            if (packed[k] && packed[k] == packed[k + 1]) {
                packed[k] *= 2;
                gained += (unsigned)packed[k];
                packed[k + 1] = 0;
            }
        }
        int result[4] = {0, 0, 0, 0}, written = 0;
        for (int k = 0; k < 4; ++k)
            if (packed[k]) result[written++] = packed[k];
        for (int k = 0; k < 4; ++k) {
            if (value[k] != result[k]) moved = true;
            board[index[k]] = result[k];
        }
    }
    if (!moved) return false;
    score += gained;
    return true;
}

static void restart(void)
{
    for (int i = 0; i < 16; ++i) board[i] = 0;
    score = 0;
    finished = false;
    lv_label_set_text(status_label, "");
    spawn_tile();
    spawn_tile();
    refresh_tiles();
}

static void swipe(lv_event_t *event)
{
    if (finished) {
        restart();
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    lv_point_t point = {0};
    if (indev) lv_indev_get_point(indev, &point);
    static lv_point_t start;
    static bool tracking;
    if (lv_event_get_code(event) == LV_EVENT_PRESSED) {
        start = point;
        tracking = true;
        return;
    }
    if (!tracking) return;
    tracking = false;
    int dx = point.x - start.x, dy = point.y - start.y;
    if (abs(dx) < 40 && abs(dy) < 40) return;  // tap, not a swipe
    int direction = abs(dx) > abs(dy) ? (dx > 0 ? 1 : 0) : (dy > 0 ? 3 : 2);
    if (!move_board(direction)) return;
    spawn_tile();
    refresh_tiles();
    for (int i = 0; i < 16; ++i)
        if (board[i] >= 2048) {
            lv_label_set_text(status_label, "达成 2048！");
            break;
        }
    if (!moves_left()) {
        finished = true;
        lv_label_set_text(status_label, "无路可走 · 点一下重开");
    }
}

static void back_clicked(lv_event_t *event)
{
    game_ui_close();
}

void game_ui_open(void)
{
    if (page) game_ui_close();
    // A real screen swap. Covering the home screen with a child object is not
    // composited on this panel, so the board would never appear.
    ui_nav_push();
    page = lv_obj_create(NULL);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0d1015), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
    ui_input_attach(page);
    lv_obj_add_event_cb(page, swipe, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(page, swipe, LV_EVENT_RELEASED, NULL);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "2048");
    lv_obj_set_pos(title, 88, 21);
    lv_obj_set_style_text_font(title, &ui_font_28, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xe4eef7), 0);

    score_label = lv_label_create(page);
    lv_label_set_text(score_label, "分数 0");
    lv_obj_align(score_label, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_set_style_text_font(score_label, &ui_font_16, 0);
    lv_obj_set_style_text_color(score_label, lv_color_hex(0x8fb6cf), 0);

    lv_obj_t *back = lv_button_create(page);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x1c2430), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *glyph = lv_label_create(back);
    lv_label_set_text(glyph, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(glyph, &ui_font_16, 0);
    lv_obj_set_style_text_color(glyph, lv_color_hex(0xdbe7f2), 0);
    lv_obj_center(glyph);

    for (int i = 0; i < 16; ++i) {
        int row = i / 4, column = i % 4;
        lv_obj_t *tile = lv_obj_create(page);
        lv_obj_remove_style_all(tile);
        lv_obj_set_pos(tile, BOARD_X + column * (TILE + GAP), BOARD_Y + row * (TILE + GAP));
        lv_obj_set_size(tile, TILE, TILE);
        lv_obj_set_style_radius(tile, 14, 0);
        lv_obj_set_style_bg_color(tile, lv_color_hex(tile_color(0)), 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        tiles[i] = tile;
        lv_obj_t *label = lv_label_create(tile);
        lv_label_set_text(label, "");
        lv_obj_set_style_text_font(label, &ui_font_28, 0);
        lv_obj_center(label);
        tile_labels[i] = label;
    }

    status_label = lv_label_create(page);
    lv_label_set_text(status_label, "");
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_text_font(status_label, &ui_font_16, 0);
    lv_obj_set_style_text_color(status_label, lv_color_hex(0xd8b26a), 0);

    lv_obj_t *hint = lv_label_create(page);
    lv_label_set_text(hint, "滑动合并相同数字");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_obj_set_style_text_font(hint, &ui_font_12, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x5e6c7c), 0);

    restart();
    lv_screen_load(page);
    ESP_LOGI(TAG, "2048 started screen=%p", page);
}

void game_ui_close(void)
{
    if (!page) return;
    lv_obj_t *old = page;
    page = NULL;
    score_label = status_label = NULL;
    for (int i = 0; i < 16; ++i) tiles[i] = NULL, tile_labels[i] = NULL;
    ui_nav_pop(old);
    ui_nav_forget(old);
    lv_obj_delete(old);
}

bool game_ui_active(void) { return page != NULL; }
