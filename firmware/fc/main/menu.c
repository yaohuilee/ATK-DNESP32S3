#include "menu.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "display.h"
#include "esp_heap_caps.h"
#include "fc_game.h"
#include "fc_roms.h"

enum {
    FONT_BYTES = 34, GLYPH_HEIGHT = 16,
    MARGIN = 8, BAR_HEIGHT = 28, CONTENT_TOP = MARGIN + BAR_HEIGHT + MARGIN,
    LEFT = MARGIN + 8, RIGHT = FC_WIDTH - LEFT, PANEL_WIDTH = FC_WIDTH - 2 * MARGIN,
    FOOTER_TOP = FC_HEIGHT - MARGIN - BAR_HEIGHT,
    HEADER_TEXT_Y = MARGIN + (BAR_HEIGHT - GLYPH_HEIGHT) / 2,
    FOOTER_TEXT_Y = FOOTER_TOP + (BAR_HEIGHT - GLYPH_HEIGHT) / 2,
    SPEAKER_WIDTH = 16,
    ROW_HEIGHT = 22, ROW_PITCH = 26,
};
enum { BACKGROUND = 0x1107, HEADER = 0x196c, SELECTED = 0x04d0, CARD = 0x21ab,
       WHITE = 0xffff, MUTED = 0xae17, ALERT = 0xf568 };
static uint16_t *pixels;
static unsigned brightness;
extern const uint8_t font_start[] asm("_binary_font16_bin_start");
extern const uint8_t font_end[] asm("_binary_font16_bin_end");

esp_err_t menu_init(void)
{
    pixels = heap_caps_malloc(FC_WIDTH * FC_HEIGHT * sizeof(*pixels), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return pixels ? ESP_OK : ESP_ERR_NO_MEM;
}

static void fill(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t color)
{
    const uint16_t value = __builtin_bswap16(display_dim_rgb565(color, brightness));
    for (unsigned row = y; row < y + h; ++row) {
        for (unsigned col = x; col < x + w; ++col) pixels[row * FC_WIDTH + col] = value;
    }
}

static const uint8_t *find_glyph(uint32_t code)
{
    size_t low = 0, high = ((uintptr_t)font_end - (uintptr_t)font_start) / FONT_BYTES;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const uint8_t *record = font_start + middle * FONT_BYTES;
        const unsigned key = record[0] | (record[1] << 8);
        if (key == code) return record + 2;
        if (key < code) low = middle + 1;
        else high = middle;
    }
    return NULL;
}

// Text consists of fixed UTF-8 labels and archive IDs validated as ASCII.
static uint32_t next_codepoint(const char **text)
{
    const unsigned first = (uint8_t)*(*text)++;
    if (first < 0x80) return first;
    unsigned remaining = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
    uint32_t code = first & (0x3f >> remaining);
    while (remaining-- && **text) code = (code << 6) | ((uint8_t)*(*text)++ & 0x3f);
    return code;
}

static void text_at(unsigned x, unsigned y, unsigned right, const char *text, uint16_t color)
{
    const uint16_t value = __builtin_bswap16(display_dim_rgb565(color, brightness));
    while (*text) {
        const uint32_t code = next_codepoint(&text);
        const unsigned width = code < 0x80 ? 8 : 16;
        if (x + width > right) break;
        const uint8_t *glyph = find_glyph(code);
        if (!glyph) glyph = find_glyph('?');
        if (glyph) {
            for (unsigned row = 0; row < GLYPH_HEIGHT; ++row) {
                const unsigned mask = (glyph[2 * row] << 8) | glyph[2 * row + 1];
                for (unsigned col = 0; col < width; ++col) {
                    if (mask & (0x8000U >> col)) pixels[(y + row) * FC_WIDTH + x + col] = value;
                }
            }
        }
        x += width;
    }
}

static void text_right(unsigned left, unsigned right, unsigned y, const char *text, uint16_t color)
{
    unsigned width = 0;
    for (const char *cursor = text; *cursor;) {
        width += next_codepoint(&cursor) < 0x80 ? 8 : 16;
    }
    if (width <= right - left) text_at(right - width, y, right, text, color);
}

static void draw_frame(const char *title, bool keyboard_present)
{
    brightness = display_brightness_level();
    fill(0, 0, FC_WIDTH, FC_HEIGHT, BACKGROUND);
    fill(MARGIN, MARGIN, PANEL_WIDTH, BAR_HEIGHT, HEADER);
    fill(MARGIN, FOOTER_TOP, PANEL_WIDTH, BAR_HEIGHT, HEADER);
    text_at(LEFT, HEADER_TEXT_Y, FC_WIDTH / 2, title, WHITE);
    text_right(FC_WIDTH / 2, RIGHT, HEADER_TEXT_Y, keyboard_present ? "键盘已连接" : "请接USB键盘", MUTED);
}

static void draw_speaker(unsigned x, unsigned y, speaker_state_t speaker)
{
    const uint16_t color = speaker.muted ? MUTED : WHITE;
    fill(x, y + 5, 4, 6, color);
    for (unsigned i = 0; i < 4; ++i) {
        fill(x + 4 + i, y + 5 - i, 1, 6 + 2 * i, color);
    }
    if (speaker.muted) {
        for (unsigned i = 0; i < 5; ++i) {
            fill(x + 10 + i, y + 5 + i, 1, 1, color);
            fill(x + 14 - i, y + 5 + i, 1, 1, color);
        }
    } else {
        const unsigned waves = (speaker.level + 1) / 2;
        for (unsigned wave = 0; wave < waves; ++wave) {
            const unsigned wave_x = x + 10 + 2 * wave;
            const unsigned height = 6 + 4 * wave - (speaker.level == 2 * wave + 1 ? 2 : 0);
            const unsigned top = y + (GLYPH_HEIGHT - height) / 2;
            fill(wave_x, top + 1, 1, height - 2, color);
            fill(wave_x - 1, top, 1, 1, color);
            fill(wave_x - 1, top + height - 1, 1, 1, color);
        }
    }
}

static const char *title_for(const char *id)
{
    if (strcmp(id, "contra") == 0) return "魂斗罗";
    if (strcmp(id, "mario") == 0) return "超级马力欧兄弟";
    if (strcmp(id, "battle-city") == 0) return "坦克大战";
    if (strcmp(id, "legend-of-kage") == 0) return "影子传说";
    if (strcmp(id, "double-dragon-2") == 0) return "双截龙2";
    if (strcmp(id, "double-dragon-3") == 0) return "双截龙3";
    if (strcmp(id, "tetris") == 0) return "俄罗斯方块";
    if (strcmp(id, "green-beret") == 0) return "绿色兵团";
    if (strcmp(id, "jackal") == 0) return "赤色要塞";
    if (strcmp(id, "saint-seiya") == 0) return "圣斗士星矢 黄金传说";
    if (strcmp(id, "lagrange-point") == 0) return "拉格朗日点";
    return id;
}

esp_err_t menu_draw_pause(unsigned selected, fc_pause_item_t item, bool confirming, bool replace_save,
                          bool delete_confirm, fc_exit_item_t exit_item, fc_state_notice_t notice)
{
    const bool pending = notice == FC_STATE_SAVING || notice == FC_STATE_LOADING ||
                         notice == FC_STATE_DELETING || notice == FC_STATE_EXITING;
    if (!pending && !fc_game_pause_frame(pixels)) return ESP_OK;
    static const char *const labels[] = {"恢复", "重置", "保存", "加载", "退出"};
    static const char *const failure_labels[] = {"重试保存", "返回暂停菜单", "放弃进度并退出"};
    enum {
        PANEL_X = 40, PANEL_Y = MARGIN, PAUSE_WIDTH = FC_WIDTH - 2 * PANEL_X,
        INNER_X = PANEL_X + MARGIN, INNER_Y = PANEL_Y + MARGIN,
        INNER_WIDTH = PAUSE_WIDTH - 2 * MARGIN, PAUSE_HEADER_HEIGHT = 42,
        TEXT_LEFT = INNER_X + MARGIN, TEXT_RIGHT = INNER_X + INNER_WIDTH - MARGIN,
        ROWS_TOP = INNER_Y + PAUSE_HEADER_HEIGHT + MARGIN,
        PAUSE_FOOTER_TOP = ROWS_TOP + (FC_PAUSE_ITEMS - 1) * ROW_PITCH + ROW_HEIGHT + MARGIN,
        PAUSE_FOOTER_HEIGHT = 24,
        PAUSE_HEIGHT = PAUSE_FOOTER_TOP + PAUSE_FOOTER_HEIGHT + MARGIN - PANEL_Y,
    };
    _Static_assert(PANEL_Y + PAUSE_HEIGHT == FC_HEIGHT - MARGIN, "Pause panel must have even vertical margins");
    brightness = display_brightness_level();
    fill(PANEL_X, PANEL_Y, PAUSE_WIDTH, PAUSE_HEIGHT, BACKGROUND);
    fill(INNER_X, INNER_Y, INNER_WIDTH, PAUSE_HEADER_HEIGHT, HEADER);
    const bool exit_failed = notice == FC_STATE_EXIT_FAILED;
    text_at(TEXT_LEFT, INNER_Y + 3, TEXT_RIGHT, exit_failed ? "卡带存档失败" : "游戏暂停",
            exit_failed ? ALERT : WHITE);
    fc_rom_info_t info;
    if (fc_rom_info(selected, &info) == ESP_OK) {
        text_at(TEXT_LEFT, INNER_Y + 23, TEXT_RIGHT, title_for(info.id), MUTED);
    }
    const fc_slot_t slot = fc_game_state_slot();
    const unsigned rows = exit_failed ? sizeof(failure_labels) / sizeof(failure_labels[0]) : FC_PAUSE_ITEMS;
    for (unsigned i = 0; i < rows; ++i) {
        const unsigned row = ROWS_TOP + i * ROW_PITCH;
        const bool available = exit_failed || ((i != FC_PAUSE_SAVE || fc_game_state_supported()) &&
                                              (i != FC_PAUSE_LOAD || slot == FC_SLOT_READY));
        fill(INNER_X, row, INNER_WIDTH, ROW_HEIGHT, i == (exit_failed ? (unsigned)exit_item : (unsigned)item) ?
             SELECTED : CARD);
        const char *label = exit_failed ? failure_labels[i] : labels[i];
        if (!pending && !exit_failed && confirming && i == FC_PAUSE_EXIT) {
            label = replace_save ? "< 写回卡带 >" : "< 保留原卡带 >";
        }
        const unsigned text_y = row + (ROW_HEIGHT - GLYPH_HEIGHT) / 2;
        text_at(TEXT_LEFT, text_y, TEXT_RIGHT, label, available ? WHITE : MUTED);
        if (!exit_failed && i == FC_PAUSE_LOAD) {
            static const char *const slot_labels[] = {"空槽", "可加载", "旧版存档", "存档损坏", "无法读取"};
            text_right(TEXT_LEFT + 40, TEXT_RIGHT, text_y, slot_labels[slot], MUTED);
        }
    }
    const char *footer = "Enter 确认/Esc 恢复";
    if (exit_failed) {
        footer = "Enter 确认/Esc 返回";
    } else if (pending) {
        if (notice == FC_STATE_SAVING) footer = "正在保存";
        if (notice == FC_STATE_LOADING) footer = "正在加载";
        if (notice == FC_STATE_DELETING) footer = "正在删除";
        if (notice == FC_STATE_EXITING) footer = "正在退出";
    } else if (delete_confirm) {
        footer = "Enter 删除/Esc 取消";
    } else if (confirming) {
        if (item == FC_PAUSE_SAVE) footer = "Enter 覆盖/Esc 取消";
        if (item == FC_PAUSE_RESET) footer = "Enter 重置/Esc 取消";
        if (item == FC_PAUSE_EXIT) footer = "Enter 退出/Esc 取消";
    } else if (item == FC_PAUSE_SAVE || item == FC_PAUSE_LOAD) {
        if (slot != FC_SLOT_EMPTY && slot != FC_SLOT_UNKNOWN) {
            footer = "Enter 确认/Del 删除";
        }
        switch (notice) {
        case FC_STATE_SAVED: footer = "即时存档已保存"; break;
        case FC_STATE_LOADED: footer = "已加载/Esc 恢复"; break;
        case FC_STATE_DELETED: footer = "已删除即时存档"; break;
        case FC_STATE_FULL: footer = slot == FC_SLOT_EMPTY ? "即时存档空间不足" : "空间不足/Del 删除"; break;
        case FC_STATE_FAILED: footer = "即时存档操作失败"; break;
        default: break;
        }
    }
    fill(INNER_X, PAUSE_FOOTER_TOP, INNER_WIDTH, PAUSE_FOOTER_HEIGHT, HEADER);
    text_at(TEXT_LEFT, PAUSE_FOOTER_TOP + (PAUSE_FOOTER_HEIGHT - GLYPH_HEIGHT) / 2, TEXT_RIGHT, footer, WHITE);
    return display_frame(pixels);
}

esp_err_t menu_draw(unsigned selected, bool keyboard_present, bool game_failed, bool save_failed, speaker_state_t speaker)
{
    const unsigned count = fc_rom_count();
    const unsigned first = selected / FC_MENU_PAGE_SIZE * FC_MENU_PAGE_SIZE;
    const unsigned column = RIGHT - 88;
    draw_frame("FC 游戏库", keyboard_present);
    if (!count) {
        text_at(LEFT, CONTENT_TOP + 3, RIGHT, "未找到游戏库", ALERT);
        text_at(LEFT, CONTENT_TOP + ROW_PITCH + 3, RIGHT, "请写入 fc_roms 镜像", MUTED);
    }
    for (unsigned row = 0; row < FC_MENU_PAGE_SIZE && first + row < count; ++row) {
        const unsigned index = first + row;
        const unsigned y = CONTENT_TOP + row * ROW_PITCH;
        const unsigned text_y = y + (ROW_HEIGHT - GLYPH_HEIGHT) / 2;
        const bool highlighted = index == selected;
        fill(MARGIN, y, PANEL_WIDTH, ROW_HEIGHT, highlighted ? SELECTED : CARD);
        fc_rom_info_t info;
        if (fc_rom_info(index, &info) != ESP_OK) {
            text_at(LEFT, text_y, RIGHT, "游戏条目损坏", ALERT);
            continue;
        }
        text_at(LEFT, text_y, column - 8, title_for(info.id), info.supported ? WHITE : MUTED);
        char status[16];
        snprintf(status, sizeof(status), "Mapper %u", info.mapper);
        text_right(column, RIGHT, text_y, info.supported ? status : "不支持", MUTED);
    }
    char position[16];
    snprintf(position, sizeof(position), "%u/%u", count ? selected + 1 : 0, count);
    enum { STATUS_LEFT = 88, STATUS_RIGHT = 200, SPEAKER_X = RIGHT - SPEAKER_WIDTH };
    text_at(LEFT, FOOTER_TEXT_Y, STATUS_LEFT - MARGIN, "F1 帮助", WHITE);
    text_right(STATUS_RIGHT + MARGIN, SPEAKER_X - MARGIN, FOOTER_TEXT_Y, position, MUTED);
    draw_speaker(SPEAKER_X, FOOTER_TEXT_Y, speaker);
    if (game_failed) {
        text_at(STATUS_LEFT, FOOTER_TEXT_Y, STATUS_RIGHT, "游戏启动失败", ALERT);
    } else if (save_failed) {
        text_at(STATUS_LEFT, FOOTER_TEXT_Y, STATUS_RIGHT, "卡带存档失败", ALERT);
    } else if (count) {
        fc_rom_info_t info;
        if (fc_rom_info(selected, &info) == ESP_OK && !info.supported) {
            text_at(STATUS_LEFT, FOOTER_TEXT_Y, STATUS_RIGHT, "当前卡带不支持", ALERT);
        }
    }
    return display_frame(pixels);
}

typedef struct {
    const char *keys;
    const char *action;
} help_row_t;

static unsigned draw_help_group(unsigned y, const char *title, const help_row_t *rows, unsigned count)
{
    enum { LINE_PITCH = 16, VERTICAL_PADDING = 1, ACTION_X = 144 };
    const unsigned height = 2 * VERTICAL_PADDING + (count + 1) * LINE_PITCH;
    fill(MARGIN, y, PANEL_WIDTH, height, CARD);
    text_at(LEFT, y + VERTICAL_PADDING, RIGHT, title, MUTED);
    for (unsigned row = 0; row < count; ++row) {
        const unsigned text_y = y + VERTICAL_PADDING + (row + 1) * LINE_PITCH;
        text_at(LEFT, text_y, ACTION_X, rows[row].keys, WHITE);
        text_at(ACTION_X, text_y, RIGHT, rows[row].action, WHITE);
    }
    return height;
}

esp_err_t menu_draw_help(bool keyboard_present)
{
    static const help_row_t library_rows[] = {
        {"方向键", "上下选择/左右翻页"},
        {"Enter", "启动所选游戏"},
    };
    static const help_row_t game_rows[] = {
        {"方向键/Z/X/Tab", "移动/A/B/SELECT"},
        {"Enter/Esc", "再按开始/暂停游戏"},
        {"-/+", "调节耳机音量"},
        {"F2/F3", "屏幕调暗/调亮"},
        {"F5/F6/F7", "喇叭减/加/静音"},
    };
    draw_frame("操作帮助", keyboard_present);
    const unsigned library_height = draw_help_group(CONTENT_TOP, "游戏库", library_rows,
                                                    sizeof(library_rows) / sizeof(library_rows[0]));
    draw_help_group(CONTENT_TOP + library_height + MARGIN, "游戏内", game_rows,
                    sizeof(game_rows) / sizeof(game_rows[0]));
    text_at(LEFT, FOOTER_TEXT_Y, RIGHT, "F1/Esc 返回游戏库", WHITE);
    return display_frame(pixels);
}
