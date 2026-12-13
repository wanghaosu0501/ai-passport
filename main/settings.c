// main/settings.c
// NVS 一个命名空间存全部设置：音量、亮度、倍速、播放模式、睡眠定时、收藏掩码、断点。
// 键名固定，读不到/越界就退回默认值，不因为设置损坏影响开机。
#include "settings.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";

#define NS_NAME  "listen"
#define DEF_VOL  70
#define DEF_BL    80
#define DEF_SPEED 100
#define DEF_MODE  0
#define DEF_SLEEP 0
#define DEF_AUTODIM 1
#define FAV_MASK_MAX 32   // 32 首以上不记录收藏（当前曲库 12 首，留足余量）

static nvs_handle_t s_h;
static bool s_ready;
static uint8_t s_vol = DEF_VOL;
static uint8_t s_bl = DEF_BL;
static uint16_t s_speed = DEF_SPEED;
static uint8_t s_mode = DEF_MODE;
static uint8_t s_sleep = DEF_SLEEP;
static bool s_autodim = DEF_AUTODIM;
static uint32_t s_fav;
static int s_last = -1;
static uint32_t s_last_pos;

static void commit(void)
{
    if (s_ready) {
        nvs_commit(s_h);
    }
}

void settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 初始化失败，用默认设置: %s", esp_err_to_name(err));
        return;
    }
    if (nvs_open(NS_NAME, NVS_READWRITE, &s_h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败，用默认设置");
        return;
    }
    s_ready = true;

    uint8_t v = 0;
    uint8_t b = 0;
    uint16_t sp = 0;
    uint8_t md = 0;
    uint8_t sl = 0;
    uint8_t dim = DEF_AUTODIM;
    uint32_t fav = 0;
    uint16_t last = 0;
    uint32_t pos = 0;

    if (nvs_get_u8(s_h, "vol", &v) == ESP_OK && v >= 10 && v <= 100) {
        s_vol = v;
    }
    if (nvs_get_u8(s_h, "bl", &b) == ESP_OK && b >= 30 && b <= 100) {
        s_bl = b;
    }
    if (nvs_get_u16(s_h, "speed", &sp) == ESP_OK && sp >= 50 && sp <= 200) {
        s_speed = sp;
    }
    if (nvs_get_u8(s_h, "mode", &md) == ESP_OK && md <= 2) {
        s_mode = md;
    }
    if (nvs_get_u8(s_h, "sleep", &sl) == ESP_OK &&
        (sl == 0 || sl == 15 || sl == 30 || sl == 60)) {
        s_sleep = sl;
    }
    if (nvs_get_u8(s_h, "dim", &dim) == ESP_OK && dim <= 1) {
        s_autodim = dim != 0;
    }
    if (nvs_get_u32(s_h, "fav", &fav) == ESP_OK) {
        s_fav = fav;
    }
    // last 用一个 u16 存：0xFFFF 表示没有断点，其余是曲目下标
    if (nvs_get_u16(s_h, "last", &last) == ESP_OK && last != 0xFFFF) {
        s_last = (int)last;
        if (nvs_get_u32(s_h, "pos", &pos) == ESP_OK) {
            s_last_pos = pos;
        }
    }
    ESP_LOGI(TAG, "设置：音量 %u%% / 亮度 %u%% / 倍速 %u.%02ux / 模式 %u / 睡眠 %u 分 / 息屏 %s / 收藏 0x%lx",
             (unsigned)s_vol, (unsigned)s_bl, (unsigned)(s_speed / 100),
             (unsigned)(s_speed % 100), (unsigned)s_mode, (unsigned)s_sleep,
             s_autodim ? "开" : "关", (unsigned long)s_fav);
}

uint8_t settings_volume(void)
{
    return s_vol;
}

void settings_set_volume(uint8_t v)
{
    if (v < 10) {
        v = 10;
    } else if (v > 100) {
        v = 100;
    }
    s_vol = v;
    if (s_ready) {
        nvs_set_u8(s_h, "vol", v);
        commit();
    }
}

uint8_t settings_brightness(void)
{
    return s_bl;
}

void settings_set_brightness(uint8_t v)
{
    if (v < 30) {
        v = 30;
    } else if (v > 100) {
        v = 100;
    }
    s_bl = v;
    if (s_ready) {
        nvs_set_u8(s_h, "bl", v);
        commit();
    }
}

uint16_t settings_speed_pct(void)
{
    return s_speed;
}

void settings_set_speed_pct(uint16_t v)
{
    if (v < 50) {
        v = 50;
    } else if (v > 200) {
        v = 200;
    }
    s_speed = v;
    if (s_ready) {
        nvs_set_u16(s_h, "speed", v);
        commit();
    }
}

uint8_t settings_play_mode(void)
{
    return s_mode;
}

void settings_set_play_mode(uint8_t mode)
{
    s_mode = mode > 2 ? DEF_MODE : mode;
    if (s_ready) {
        nvs_set_u8(s_h, "mode", s_mode);
        commit();
    }
}

uint8_t settings_sleep_min(void)
{
    return s_sleep;
}

void settings_set_sleep_min(uint8_t minutes)
{
    s_sleep = (minutes == 15 || minutes == 30 || minutes == 60) ? minutes : 0;
    if (s_ready) {
        nvs_set_u8(s_h, "sleep", s_sleep);
        commit();
    }
}

bool settings_autodim(void)
{
    return s_autodim;
}

void settings_set_autodim(bool on)
{
    s_autodim = on;
    if (s_ready) {
        nvs_set_u8(s_h, "dim", on ? 1 : 0);
        commit();
    }
}

bool settings_fav(int index)
{
    if (index < 0 || index >= FAV_MASK_MAX) {
        return false;
    }
    return (s_fav >> index) & 1u;
}

void settings_set_fav(int index, bool on)
{
    if (index < 0 || index >= FAV_MASK_MAX) {
        return;
    }
    const uint32_t bit = 1u << index;
    s_fav = on ? (s_fav | bit) : (s_fav & ~bit);
    if (s_ready) {
        nvs_set_u32(s_h, "fav", s_fav);
        commit();
    }
}

int settings_last_index(void)
{
    return s_last;
}

uint32_t settings_last_pos_ms(void)
{
    return s_last_pos;
}

void settings_set_last(int index, uint32_t pos_ms)
{
    if (index < 0) {
        s_last = -1;
        s_last_pos = 0;
        if (s_ready) {
            nvs_set_u16(s_h, "last", 0xFFFF);
            commit();
        }
        return;
    }
    s_last = index;
    s_last_pos = pos_ms;
    if (s_ready) {
        nvs_set_u16(s_h, "last", (uint16_t)index);
        nvs_set_u32(s_h, "pos", pos_ms);
        commit();
    }
}
