// main/settings.h
// 用户设置（倍速 / 音量 / 亮度）存 NVS，掉电不丢。改值即写，量很小。
#pragma once

#include <stdint.h>

void settings_init(void);

uint8_t  settings_volume(void);          // 10..100
void     settings_set_volume(uint8_t v);

uint8_t  settings_brightness(void);      // 30..100
void     settings_set_brightness(uint8_t v);

uint16_t settings_speed_pct(void);       // 50..200（100 = 1.0x）
void     settings_set_speed_pct(uint16_t v);
