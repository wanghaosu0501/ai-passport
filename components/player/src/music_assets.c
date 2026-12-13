// components/player/src/music_assets.c
// 曲库只在启动时 mmap 一次，之后每一帧都直接从 flash 读，不复制、不占堆。
#include "music_assets.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"

// 容器布局是 PC 打包脚本与固件之间的唯一契约，尺寸对不上就整库读错。
_Static_assert(sizeof(music_header_t) == 16, "曲库头必须 16 字节（见 tools/pack_music.py）");
_Static_assert(sizeof(music_track_t) == 72, "曲目项必须 72 字节（name 64 + offset + frames）");
_Static_assert(offsetof(music_track_t, offset) == MUSIC_NAME_LEN, "name 字段长度与脚本不一致");

static const char *TAG = "music";

static const uint8_t *s_base;
static size_t s_size;
static const music_header_t *s_hdr;
static const music_track_t *s_tracks;
static int s_count;

esp_err_t music_assets_mount(void)
{
    if (s_hdr) {
        return ESP_OK;
    }

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "assets");
    if (!part) {
        ESP_LOGW(TAG, "没有 assets 分区（分区表没刷？）");
        return ESP_ERR_NOT_FOUND;
    }

    esp_partition_mmap_handle_t handle;
    esp_err_t err = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA,
                                       (const void **)&s_base, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mmap 失败: %s", esp_err_to_name(err));
        return err;
    }
    s_size = part->size;

    if (s_size < sizeof(music_header_t)) {
        ESP_LOGW(TAG, "分区太小: %u B", (unsigned)s_size);
        return ESP_ERR_INVALID_SIZE;
    }
    const music_header_t *h = (const music_header_t *)s_base;
    if (memcmp(h->magic, MUSIC_MAGIC, 4) != 0 || h->version != 1) {
        ESP_LOGW(TAG, "曲库头无效（先跑 tools/pack_music.py 并烧 assets）");
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (h->count == 0 || h->frame_bytes == 0 || h->frame_ms == 0) {
        ESP_LOGW(TAG, "曲库头字段为 0: count=%u frame=%u/%ums",
                 (unsigned)h->count, (unsigned)h->frame_bytes, (unsigned)h->frame_ms);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (h->frame_bytes > 400) {  // LC3 单帧上限，同时兜住损坏的头
        ESP_LOGW(TAG, "帧长异常: %u B", (unsigned)h->frame_bytes);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t table = sizeof(music_header_t) + sizeof(music_track_t) * (size_t)h->count;
    if (table > s_size) {
        ESP_LOGW(TAG, "曲目表越界: %u 首", (unsigned)h->count);
        return ESP_ERR_INVALID_SIZE;
    }

    const music_track_t *t = (const music_track_t *)(s_base + sizeof(music_header_t));
    for (int i = 0; i < h->count; i++) {
        size_t end = (size_t)t[i].offset + (size_t)t[i].frames * h->frame_bytes;
        if (t[i].offset < table || end > s_size) {
            ESP_LOGW(TAG, "第 %d 首越界: off=%u frames=%u", i,
                     (unsigned)t[i].offset, (unsigned)t[i].frames);
            return ESP_ERR_INVALID_SIZE;
        }
    }

    s_hdr = h;
    s_tracks = t;
    s_count = h->count;
    ESP_LOGI(TAG, "曲库就绪：%d 首 / %u Hz / %u 字节每 %u ms 帧 / %u KB",
             s_count, (unsigned)h->sample_rate, (unsigned)h->frame_bytes,
             (unsigned)h->frame_ms, (unsigned)(s_size / 1024));
    return ESP_OK;
}

int music_assets_count(void)
{
    return s_count;
}

const music_header_t *music_assets_header(void)
{
    return s_hdr;
}

const char *music_assets_name(int i)
{
    if (i < 0 || i >= s_count) {
        return "";
    }
    return s_tracks[i].name;
}

const music_track_t *music_assets_track(int i)
{
    if (i < 0 || i >= s_count) {
        return NULL;
    }
    return &s_tracks[i];
}

const uint8_t *music_assets_track_data(int i)
{
    if (i < 0 || i >= s_count) {
        return NULL;
    }
    return s_base + s_tracks[i].offset;
}
