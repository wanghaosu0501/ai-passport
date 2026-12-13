// components/player/include/player.h
// 播放器：曲库帧 → 解码器 → bsp_audio(I2S/ES8311)。
// 所有对外函数只改标志位，解码与 I2S 写只在播放任务里发生，因此可从按键回调调用。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      index;    // 当前曲目下标，-1 = 未选
    int      count;    // 曲目总数
    bool     playing;  // 正在推进（暂停时为 false）
    bool     paused;
    uint32_t pos_ms;
    uint32_t dur_ms;
    uint16_t speed_pct;   // 当前倍速 x100（100 = 1.0x）
} player_state_t;

// 挂载曲库 + 建解码器 + 起播放任务（不动 I2S，首次播放时才开）
esp_err_t player_init(void);
int       player_count(void);
const char *player_name(int i);
uint32_t  player_dur_ms(int i);

esp_err_t player_play(int i);   // 从头播第 i 首；正在播则切过去
esp_err_t player_play_from(int i, uint32_t pos_ms);   // 从第 i 首的 pos 处接着播（断点续播）
void player_toggle(void);       // 暂停 / 继续
void player_next(void);
void player_prev(void);
void player_seek_ms(uint32_t pos_ms);   // 跳转当前曲目（超界自动夹到首尾）

// 一曲播完的行为：0 = 顺序循环，1 = 单曲循环，2 = 随机（不连续重复同一首）
void player_set_mode(uint8_t mode);
void player_stop(void);
void player_set_volume(uint8_t percent);   // 0..100，立即生效
void player_set_speed(float speed);        // 0.5..2.0，变速不变调，立即生效
float player_get_speed(void);
void player_get_state(player_state_t *out);

#ifdef __cplusplus
}
#endif
