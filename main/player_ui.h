// main/player_ui.h
// 随身听界面：曲目列表页 + 播放页。所有函数都可从按键回调调用，内部自行加 LVGL 锁。
#pragma once

#include "esp_err.h"

// 建界面（必须先 bsp_lvgl_init() 成功）。内部起 200ms 刷新定时器。
esp_err_t player_ui_init(void);

void player_ui_move(int dir);        // 列表页：移动选中项；播放页：上一首/下一首
void player_ui_confirm(void);        // 列表页：播放选中项并进入播放页；播放页：暂停/继续
void player_ui_long_confirm(void);   // 播放页：返回列表页
void player_ui_set_battery(const char *text);   // 右上角状态，如 "86%"
