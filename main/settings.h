// main/settings.h
// 用户设置与播放状态存 NVS：音量 / 亮度 / 倍速 / 播放模式 / 睡眠定时 / 收藏 / 断点。
// 改值即写，量很小；读不到或越界就退回默认值，设置损坏不影响开机。
#pragma once

#include <stdbool.h>
#include <stdint.h>

void settings_init(void);

uint8_t  settings_volume(void);          // 10..100
void     settings_set_volume(uint8_t v);

uint8_t  settings_brightness(void);      // 30..100
void     settings_set_brightness(uint8_t v);

uint16_t settings_speed_pct(void);       // 50..200（100 = 1.0x）
void     settings_set_speed_pct(uint16_t v);

// 0 = 顺序循环，1 = 单曲循环，2 = 随机
uint8_t  settings_play_mode(void);
void     settings_set_play_mode(uint8_t mode);

// 睡眠定时（分钟）：0 = 关，可设 15 / 30 / 60
uint8_t  settings_sleep_min(void);
void     settings_set_sleep_min(uint8_t minutes);

// 自动息屏：无操作 30 秒关背光（默认开）
bool     settings_autodim(void);
void     settings_set_autodim(bool on);

// 收藏：曲目下标 0..31，存成一个 32 位掩码
bool     settings_fav(int index);
void     settings_set_fav(int index, bool on);

// 断点：上次听到哪首（-1 = 没有记录）、哪个位置
int      settings_last_index(void);
uint32_t settings_last_pos_ms(void);
void     settings_set_last(int index, uint32_t pos_ms);
