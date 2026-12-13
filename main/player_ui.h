// main/player_ui.h
// 随身听界面：曲目列表页 + 播放页 + 设置页。所有函数都可从按键回调调用，内部自行加 LVGL 锁。
#pragma once

#include "esp_err.h"

// 建界面（必须先 bsp_lvgl_init() 成功）。内部起 200ms 刷新定时器。
// 开机时会读取上次的断点，把列表选中项定位到那首曲目。
esp_err_t player_ui_init(void);

void player_ui_click_updown(int dir);   // 单击上/下：列表移动 / 播放页切歌 / 设置页选行
void player_ui_long_updown(int dir);    // 长按上/下：列表收藏 / 播放页 ±10 秒 / 设置页无
void player_ui_confirm(void);           // 列表播放（有断点则续播）/ 播放页暂停 / 设置页切值
void player_ui_long_confirm(void);      // 列表进设置 / 播放页与设置页返回列表
void player_ui_set_battery(const char *text);   // 右上角状态，如 "86%"
