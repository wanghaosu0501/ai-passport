// components/player/include/music_assets.h
// assets 分区（label="assets"）只读映射 + 曲库头解析。
// 布局由 tools/pack_music.py 生成，两端字段必须一致：
//   header 16 B: "AIP1" | ver:u16 | count:u16 | sample_rate:u16
//                | frame_bytes:u16 | frame_ms:u16 | codec:u16
//   track  72 B: name[64] | offset:u32 | frames:u32   （offset 相对分区起点）
//   payload    : 各曲音频帧首尾相接，帧长固定 frame_bytes
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUSIC_MAGIC "AIP1"
#define MUSIC_NAME_LEN 64

// header.codec：0 = LC3，1 = Opus
#define MUSIC_CODEC_LC3  0
#define MUSIC_CODEC_OPUS 1

typedef struct {
    char     magic[4];
    uint16_t version;
    uint16_t count;
    uint16_t sample_rate;
    uint16_t frame_bytes;
    uint16_t frame_ms;
    uint16_t codec;
} music_header_t;

typedef struct {
    char     name[MUSIC_NAME_LEN];
    uint32_t offset;
    uint32_t frames;
} music_track_t;

// mmap 分区并校验头；失败返回错误码（不阻塞启动，界面显示"无曲目"）。
esp_err_t music_assets_mount(void);

int             music_assets_count(void);
const music_header_t *music_assets_header(void);
const char     *music_assets_name(int i);
const music_track_t *music_assets_track(int i);
const uint8_t  *music_assets_track_data(int i);  // 第 i 首第一帧的地址

#ifdef __cplusplus
}
#endif
