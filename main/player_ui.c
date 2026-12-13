// main/player_ui.c
// 自研随身听界面，三页：
//   列表页：曲目列表（正在播放的曲目高亮），OK 播放，长按 OK 进设置
//   播放页：渐变封面 + 歌名 + 进度 + 倍速状态，OK 暂停，上/下 切歌，长按 OK 返回
//   设置页：倍速 / 音量 / 亮度，上/下 选项目，OK 切数值，长按 OK 返回
// 控件一次建好，按键只改文本与样式；刷新由 LVGL 定时器驱动，且只在值变化时才写 label，
// 否则 5 次/秒的重绘会抢走播放任务的 CPU，I2S 直接断音。
#include "player_ui.h"

#include <stdio.h>
#include <string.h>

#include "bsp_display.h"
#include "bsp_pins.h"      // BSP_LCD_W / BSP_LCD_H
#include "lvgl.h"
#include "player.h"
#include "settings.h"

// 16px：GB2312 一级全覆盖，用于所有动态文本（歌名）。
// 24px：只含界面固定用字（几十个字形，很小），用于页面标题。
// 重新生成见 docs 或 tools：npx lv_font_conv --font C:\Windows\Fonts\simhei.ttf
//   --range 0x20-0x7F --symbols "<要用的字>" --size 24 --bpp 4 --format lvgl
//   --no-compress --lv-include lvgl.h --lv-font-name ui_font_cjk24 -o main/ui_font_cjk24.c
LV_FONT_DECLARE(ui_font_cjk16);
LV_FONT_DECLARE(ui_font_cjk24);
#define F_16     (&ui_font_cjk16)
#define F_24     (&ui_font_cjk24)
#define F_14     (&lv_font_montserrat_14)
#define F_28     (&lv_font_montserrat_28)

#define ROWS        5
#define ROW_W       208
#define ROW_H       36
#define ROW_Y0      86
#define ROW_STEP    40
#define SAFE_X      16

#define C_BG        0x0B0E13
#define C_CARD      0x161D27
#define C_ACCENT    0xFFB020
#define C_ACCENT2   0x7B5CFF
#define C_TEXT      0xF2F6FA
#define C_DIM       0x7A8794
#define C_TRACK     0x232C38

enum { PAGE_LIST, PAGE_PLAYER, PAGE_SET };
enum { SET_SPEED, SET_VOLUME, SET_BRIGHT, SET_COUNT };

static const uint16_t SPEEDS[] = { 50, 75, 100, 125, 150, 175, 200 };
static const uint16_t VOLUMES[] = { 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
static const uint16_t BRIGHTS[] = { 30, 40, 50, 60, 70, 80, 90, 100 };

static lv_obj_t *s_list_page;
static lv_obj_t *s_player_page;
static lv_obj_t *s_set_page;

static lv_obj_t *s_rows[ROWS];
static lv_obj_t *s_row_marks[ROWS];
static lv_obj_t *s_row_nums[ROWS];
static lv_obj_t *s_row_names[ROWS];
static lv_obj_t *s_row_times[ROWS];
static lv_obj_t *s_count_label;
static lv_obj_t *s_speed_label;
static lv_obj_t *s_battery_label;

static lv_obj_t *s_idx_label;
static lv_obj_t *s_title;
static lv_obj_t *s_bar;
static lv_obj_t *s_time_now;
static lv_obj_t *s_time_all;
static lv_obj_t *s_state;

static lv_obj_t *s_set_rows[SET_COUNT];
static lv_obj_t *s_set_marks[SET_COUNT];
static lv_obj_t *s_set_names[SET_COUNT];
static lv_obj_t *s_set_values[SET_COUNT];
static int s_set_last[SET_COUNT + 1] = { -1, -1, -1, -1 };

static int s_page = PAGE_LIST;
static int s_sel;
static int s_top;
static int s_set_sel;

static void fmt_time(char *buf, size_t len, uint32_t ms)
{
    const uint32_t total = ms / 1000;
    snprintf(buf, len, "%u:%02u", (unsigned)(total / 60), (unsigned)(total % 60));
}

static void fmt_speed(char *buf, size_t len, uint16_t pct)
{
    const int whole = pct / 100;
    const int frac = pct % 100;
    if (frac == 0) {
        snprintf(buf, len, "%d.0x", whole);
    } else if (frac % 10 == 0) {
        snprintf(buf, len, "%d.%dx", whole, frac / 10);
    } else {
        snprintf(buf, len, "%d.%02dx", whole, frac);
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color,
                            lv_text_align_t align, int x, int y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_obj_align(label, LV_ALIGN_TOP_LEFT, x, y);
    return label;
}

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, w, h);
    lv_obj_align(card, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(card, radius, 0);
    return card;
}

static void style_page(lv_obj_t *page)
{
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, BSP_LCD_W, BSP_LCD_H);
    lv_obj_align(page, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_CLICKABLE);
}

static void build_list_page(lv_obj_t *scr)
{
    s_list_page = lv_obj_create(scr);
    style_page(s_list_page);

    lv_obj_t *title = make_label(s_list_page, F_24, lv_color_hex(C_ACCENT), LV_TEXT_ALIGN_LEFT,
                                 SAFE_X, 18);
    lv_label_set_text(title, "随身听");

    s_battery_label = make_label(s_list_page, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_RIGHT,
                                 0, 28);
    lv_obj_set_width(s_battery_label, 56);
    lv_obj_align(s_battery_label, LV_ALIGN_TOP_RIGHT, -SAFE_X, 30);
    lv_label_set_text(s_battery_label, "--");

    s_count_label = make_label(s_list_page, F_16, lv_color_hex(C_DIM), LV_TEXT_ALIGN_LEFT,
                               SAFE_X + 2, 56);
    lv_label_set_text(s_count_label, "");

    s_speed_label = make_label(s_list_page, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_RIGHT,
                               0, 58);
    lv_obj_set_width(s_speed_label, 56);
    lv_obj_align(s_speed_label, LV_ALIGN_TOP_RIGHT, -SAFE_X, 58);
    lv_label_set_text(s_speed_label, "");

    for (int i = 0; i < ROWS; i++) {
        lv_obj_t *row = make_card(s_list_page, SAFE_X, ROW_Y0 + i * ROW_STEP, ROW_W, ROW_H, 12);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
        s_rows[i] = row;

        s_row_marks[i] = make_card(row, 7, 9, 3, 18, 2);
        lv_obj_set_style_bg_color(s_row_marks[i], lv_color_hex(C_ACCENT), 0);

        s_row_nums[i] = make_label(row, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_LEFT, 18, 10);
        lv_label_set_text(s_row_nums[i], "");

        s_row_names[i] = make_label(row, F_16, lv_color_hex(C_TEXT), LV_TEXT_ALIGN_LEFT, 44, 9);
        lv_obj_set_width(s_row_names[i], 112);
        lv_label_set_long_mode(s_row_names[i], LV_LABEL_LONG_DOT);
        lv_label_set_text(s_row_names[i], "");

        s_row_times[i] = make_label(row, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_RIGHT, 0, 11);
        lv_obj_set_width(s_row_times[i], 44);
        lv_obj_align(s_row_times[i], LV_ALIGN_TOP_RIGHT, -10, 11);
        lv_label_set_text(s_row_times[i], "");
    }

    lv_obj_t *hint = make_label(s_list_page, F_16, lv_color_hex(C_DIM), LV_TEXT_ALIGN_CENTER,
                                0, 292);
    lv_label_set_text(hint, "OK 播放   长按 设置");
    lv_obj_set_width(hint, BSP_LCD_W);
}

static void build_player_page(lv_obj_t *scr)
{
    s_player_page = lv_obj_create(scr);
    style_page(s_player_page);
    lv_obj_add_flag(s_player_page, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *head = make_label(s_player_page, F_24, lv_color_hex(C_ACCENT), LV_TEXT_ALIGN_CENTER,
                                0, 16);
    lv_label_set_text(head, "正在播放");
    lv_obj_set_width(head, BSP_LCD_W);

    s_idx_label = make_label(s_player_page, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_CENTER,
                             0, 50);
    lv_obj_set_width(s_idx_label, BSP_LCD_W);
    lv_label_set_text(s_idx_label, "");

    // 封面区：没有图片资源，用渐变圆角块 + 中央音符符号，比纯文字有层次
    lv_obj_t *cover = make_card(s_player_page, 20, 74, 200, 92, 16);
    lv_obj_set_style_bg_color(cover, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_bg_grad_color(cover, lv_color_hex(C_ACCENT2), 0);
    lv_obj_set_style_bg_grad_dir(cover, LV_GRAD_DIR_HOR, 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);

    lv_obj_t *note = make_label(cover, F_28, lv_color_hex(C_BG), LV_TEXT_ALIGN_CENTER, 0, 0);
    lv_label_set_text(note, LV_SYMBOL_AUDIO);
    lv_obj_align(note, LV_ALIGN_CENTER, 0, 0);

    s_title = make_label(s_player_page, F_16, lv_color_hex(C_TEXT), LV_TEXT_ALIGN_CENTER,
                         16, 174);
    lv_obj_set_width(s_title, 208);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_title, "");

    s_bar = lv_bar_create(s_player_page);
    lv_obj_set_size(s_bar, 200, 8);
    lv_obj_align(s_bar, LV_ALIGN_TOP_LEFT, 20, 232);
    lv_bar_set_range(s_bar, 0, 1000);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(C_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    s_time_now = make_label(s_player_page, F_14, lv_color_hex(C_TEXT), LV_TEXT_ALIGN_LEFT,
                            20, 246);
    lv_label_set_text(s_time_now, "0:00");

    s_time_all = make_label(s_player_page, F_14, lv_color_hex(C_DIM), LV_TEXT_ALIGN_RIGHT,
                            0, 246);
    lv_obj_set_width(s_time_all, 60);
    lv_obj_align(s_time_all, LV_ALIGN_TOP_RIGHT, -20, 246);
    lv_label_set_text(s_time_all, "0:00");

    s_state = make_label(s_player_page, F_16, lv_color_hex(C_ACCENT), LV_TEXT_ALIGN_CENTER,
                         0, 264);
    lv_obj_set_width(s_state, BSP_LCD_W);
    lv_label_set_text(s_state, "");

    lv_obj_t *hint = make_label(s_player_page, F_16, lv_color_hex(C_DIM), LV_TEXT_ALIGN_CENTER,
                                0, 292);
    lv_label_set_text(hint, "OK 暂停/继续  长按 返回");
    lv_obj_set_width(hint, BSP_LCD_W);
}

static void build_set_page(lv_obj_t *scr)
{
    static const char *names[SET_COUNT] = { "倍速", "音量", "亮度" };

    s_set_page = lv_obj_create(scr);
    style_page(s_set_page);
    lv_obj_add_flag(s_set_page, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *head = make_label(s_set_page, F_24, lv_color_hex(C_ACCENT), LV_TEXT_ALIGN_CENTER,
                                0, 16);
    lv_label_set_text(head, "设置");
    lv_obj_set_width(head, BSP_LCD_W);

    for (int i = 0; i < SET_COUNT; i++) {
        lv_obj_t *row = make_card(s_set_page, SAFE_X, 88 + i * 58, ROW_W, 48, 14);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
        s_set_rows[i] = row;

        s_set_marks[i] = make_card(row, 7, 15, 3, 18, 2);
        lv_obj_set_style_bg_color(s_set_marks[i], lv_color_hex(C_ACCENT), 0);

        s_set_names[i] = make_label(row, F_16, lv_color_hex(C_TEXT), LV_TEXT_ALIGN_LEFT, 20, 15);
        lv_label_set_text(s_set_names[i], names[i]);

        s_set_values[i] = make_label(row, F_16, lv_color_hex(C_ACCENT), LV_TEXT_ALIGN_RIGHT,
                                     0, 15);
        lv_obj_set_width(s_set_values[i], 90);
        lv_obj_align(s_set_values[i], LV_ALIGN_TOP_RIGHT, -16, 15);
        lv_label_set_text(s_set_values[i], "");
    }

    lv_obj_t *hint = make_label(s_set_page, F_16, lv_color_hex(C_DIM), LV_TEXT_ALIGN_CENTER,
                                0, 292);
    lv_label_set_text(hint, "OK 切换  长按 返回");
    lv_obj_set_width(hint, BSP_LCD_W);
}

// ---------------------------------------------------------------------------
// 刷新（只在 LVGL 任务里跑，且值不变就不写 label）
// ---------------------------------------------------------------------------

static int s_last_sel = -2;
static int s_last_top = -2;
static int s_last_n = -2;
static int s_last_play = -2;
static int s_last_spd = -1;

static void refresh_list(void)
{
    const int n = player_count();
    int playing = -1;
    player_state_t st;
    player_get_state(&st);
    playing = st.index;

    if (n > 0) {
        if (s_sel >= n) {
            s_sel = n - 1;
        }
        if (s_sel < 0) {
            s_sel = 0;
        }
        if (s_sel < s_top) {
            s_top = s_sel;
        }
        if (s_sel >= s_top + ROWS) {
            s_top = s_sel - ROWS + 1;
        }
        if (s_top > n - 1) {
            s_top = n > ROWS ? n - ROWS : 0;
        }
        if (s_top < 0) {
            s_top = 0;
        }
    } else {
        s_sel = 0;
        s_top = 0;
    }

    const int spd = settings_speed_pct();
    if (spd != s_last_spd) {
        char sp[8];
        fmt_speed(sp, sizeof(sp), (uint16_t)spd);
        lv_label_set_text(s_speed_label, sp);
        s_last_spd = spd;
    }

    if (s_sel == s_last_sel && s_top == s_last_top && n == s_last_n && playing == s_last_play) {
        return;
    }
    s_last_sel = s_sel;
    s_last_top = s_top;
    s_last_n = n;
    s_last_play = playing;

    if (n > 0) {
        lv_label_set_text_fmt(s_count_label, "共 %d 首", n);
    } else {
        lv_label_set_text(s_count_label, "曲库为空，先烧录 assets");
    }

    for (int i = 0; i < ROWS; i++) {
        const int idx = s_top + i;
        if (idx < 0 || idx >= n) {
            lv_obj_add_flag(s_rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_rows[i], LV_OBJ_FLAG_HIDDEN);

        const bool active = (idx == s_sel);
        const bool is_playing = (idx == playing) && (st.playing || st.paused);
        lv_obj_set_style_bg_opa(s_rows[i], active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_opa(s_row_marks[i], active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);

        char num[12];
        snprintf(num, sizeof(num), "%d", idx + 1);
        lv_label_set_text(s_row_nums[i], num);

        lv_label_set_text(s_row_names[i], player_name(idx));
        lv_obj_set_style_text_color(s_row_names[i],
                                    lv_color_hex(is_playing ? C_ACCENT : (active ? C_TEXT : C_DIM)),
                                    0);
        char t[8];
        fmt_time(t, sizeof(t), player_dur_ms(idx));
        lv_label_set_text(s_row_times[i], t);
        lv_obj_set_style_text_color(s_row_times[i],
                                    lv_color_hex(is_playing ? C_ACCENT : C_DIM), 0);
    }
}

static int s_last_idx = -2;
static int s_last_sec = -1;
static int s_last_dur_s = -1;
static int s_last_state = -1;
static int s_last_speed = -1;

static void refresh_player(void)
{
    player_state_t st;
    player_get_state(&st);

    char buf[32];
    if (st.index != s_last_idx) {
        lv_label_set_text(s_title, st.index >= 0 ? player_name(st.index) : "");
        snprintf(buf, sizeof(buf), "%d / %d", st.index >= 0 ? st.index + 1 : 0, st.count);
        lv_label_set_text(s_idx_label, buf);
        s_last_idx = st.index;
    }

    const uint32_t dur = st.dur_ms;
    uint32_t pos = st.pos_ms;
    if (pos > dur) {
        pos = dur;
    }
    // 进度条每 200ms 走一小格（面积小，重绘便宜）；文字只在整秒变化时才写。
    lv_bar_set_value(s_bar, dur ? (int32_t)(pos * 1000 / dur) : 0, LV_ANIM_OFF);

    char t[16];
    const int sec = (int)(pos / 1000);
    if (sec != s_last_sec) {
        fmt_time(t, sizeof(t), pos);
        lv_label_set_text(s_time_now, t);
        s_last_sec = sec;
    }
    const int dur_s = (int)(dur / 1000);
    if (dur_s != s_last_dur_s) {
        fmt_time(t, sizeof(t), dur);
        lv_label_set_text(s_time_all, t);
        s_last_dur_s = dur_s;
    }

    const int state = st.count == 0 ? 0 : (st.playing ? 1 : (st.paused ? 2 : 3));
    const int spd = st.speed_pct;
    if (state == s_last_state && spd == s_last_speed) {
        return;
    }
    s_last_state = state;
    s_last_speed = spd;

    char sp[8];
    fmt_speed(sp, sizeof(sp), (uint16_t)spd);
    if (state == 0) {
        lv_label_set_text(s_state, "没有曲目");
        lv_obj_set_style_text_color(s_state, lv_color_hex(C_DIM), 0);
    } else if (state == 1) {
        snprintf(buf, sizeof(buf), "播放中  %s", sp);
        lv_label_set_text(s_state, buf);
        lv_obj_set_style_text_color(s_state, lv_color_hex(C_ACCENT), 0);
    } else if (state == 2) {
        snprintf(buf, sizeof(buf), "已暂停  %s", sp);
        lv_label_set_text(s_state, buf);
        lv_obj_set_style_text_color(s_state, lv_color_hex(C_TEXT), 0);
    } else {
        snprintf(buf, sizeof(buf), "未播放  %s", sp);
        lv_label_set_text(s_state, buf);
        lv_obj_set_style_text_color(s_state, lv_color_hex(C_DIM), 0);
    }
}

static void refresh_set(void)
{
    char buf[16];
    // 只在选中项/数值变化时写控件：设置页也在播放时刷新，全量重绘会断音
    if (s_set_sel != s_set_last[SET_COUNT]) {
        for (int i = 0; i < SET_COUNT; i++) {
            const bool active = (i == s_set_sel);
            lv_obj_set_style_bg_opa(s_set_rows[i], active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_set_style_bg_opa(s_set_marks[i], active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(s_set_names[i], lv_color_hex(active ? C_TEXT : C_DIM), 0);
        }
        s_set_last[SET_COUNT] = s_set_sel;
    }

    if (settings_speed_pct() != s_set_last[SET_SPEED]) {
        fmt_speed(buf, sizeof(buf), settings_speed_pct());
        lv_label_set_text(s_set_values[SET_SPEED], buf);
        s_set_last[SET_SPEED] = settings_speed_pct();
    }
    if (settings_volume() != s_set_last[SET_VOLUME]) {
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)settings_volume());
        lv_label_set_text(s_set_values[SET_VOLUME], buf);
        s_set_last[SET_VOLUME] = settings_volume();
    }
    if (settings_brightness() != s_set_last[SET_BRIGHT]) {
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)settings_brightness());
        lv_label_set_text(s_set_values[SET_BRIGHT], buf);
        s_set_last[SET_BRIGHT] = settings_brightness();
    }
}

static void show_page(int page)
{
    s_page = page;
    lv_obj_add_flag(s_list_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_player_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_set_page, LV_OBJ_FLAG_HIDDEN);
    if (page == PAGE_LIST) {
        lv_obj_remove_flag(s_list_page, LV_OBJ_FLAG_HIDDEN);
        refresh_list();
    } else if (page == PAGE_PLAYER) {
        lv_obj_remove_flag(s_player_page, LV_OBJ_FLAG_HIDDEN);
        refresh_player();
    } else {
        lv_obj_remove_flag(s_set_page, LV_OBJ_FLAG_HIDDEN);
        refresh_set();
    }
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_page == PAGE_LIST) {
        refresh_list();
    } else if (s_page == PAGE_PLAYER) {
        refresh_player();
    } else {
        refresh_set();
    }
}

// ---------------------------------------------------------------------------
// 设置项：在候选值里找最接近的，再切到下一个
// ---------------------------------------------------------------------------

static int next_step(const uint16_t *steps, int n, int cur)
{
    int best = 0;
    for (int i = 0; i < n; i++) {
        if (steps[i] <= cur) {
            best = i;
        }
    }
    return (best + 1) % n;
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

esp_err_t player_ui_init(void)
{
    // LVGL 任务已在跑：建控件必须持锁。
    if (!bsp_lvgl_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    build_list_page(scr);
    build_player_page(scr);
    build_set_page(scr);
    show_page(PAGE_LIST);
    lv_timer_create(tick_cb, 200, NULL);
    bsp_lvgl_unlock();
    return ESP_OK;
}

void player_ui_move(int dir)
{
    if (!bsp_lvgl_lock(200)) {
        return;
    }
    if (s_page == PAGE_PLAYER) {
        if (dir > 0) {
            player_next();
        } else {
            player_prev();
        }
    } else if (s_page == PAGE_SET) {
        s_set_sel += dir;
        if (s_set_sel < 0) {
            s_set_sel = 0;
        } else if (s_set_sel >= SET_COUNT) {
            s_set_sel = SET_COUNT - 1;
        }
        refresh_set();
    } else if (player_count() > 0) {
        s_sel += dir;
        if (s_sel < 0) {
            s_sel = 0;
        } else if (s_sel >= player_count()) {
            s_sel = player_count() - 1;
        }
        refresh_list();
    }
    bsp_lvgl_unlock();
}

void player_ui_confirm(void)
{
    if (!bsp_lvgl_lock(200)) {
        return;
    }
    if (s_page == PAGE_PLAYER) {
        player_toggle();
    } else if (s_page == PAGE_SET) {
        if (s_set_sel == SET_SPEED) {
            const int i = next_step(SPEEDS, (int)(sizeof(SPEEDS) / sizeof(SPEEDS[0])),
                                    settings_speed_pct());
            settings_set_speed_pct(SPEEDS[i]);
            player_set_speed((float)SPEEDS[i] / 100.0f);
        } else if (s_set_sel == SET_VOLUME) {
            const int i = next_step(VOLUMES, (int)(sizeof(VOLUMES) / sizeof(VOLUMES[0])),
                                    settings_volume());
            settings_set_volume((uint8_t)VOLUMES[i]);
            player_set_volume((uint8_t)VOLUMES[i]);
        } else {
            const int i = next_step(BRIGHTS, (int)(sizeof(BRIGHTS) / sizeof(BRIGHTS[0])),
                                    settings_brightness());
            settings_set_brightness((uint8_t)BRIGHTS[i]);
            bsp_display_backlight((uint8_t)BRIGHTS[i]);
        }
        refresh_set();
    } else if (player_count() > 0) {
        if (player_play(s_sel) == ESP_OK) {
            show_page(PAGE_PLAYER);
        }
    }
    bsp_lvgl_unlock();
}

void player_ui_long_confirm(void)
{
    if (!bsp_lvgl_lock(200)) {
        return;
    }
    if (s_page == PAGE_LIST) {
        s_set_sel = 0;
        show_page(PAGE_SET);
    } else {
        show_page(PAGE_LIST);
    }
    bsp_lvgl_unlock();
}

void player_ui_set_battery(const char *text)
{
    if (!s_battery_label) {
        return;
    }
    if (!bsp_lvgl_lock(200)) {
        return;
    }
    lv_label_set_text(s_battery_label, text ? text : "--");
    bsp_lvgl_unlock();
}
