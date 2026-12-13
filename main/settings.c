// main/settings.c
// NVS 里存三个数：音量、亮度、倍速。只用一个命名空间，键名固定，
// 读不到/越界就退回默认值，不因为设置损坏影响开机。
#include "settings.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";

#define NS_NAME  "listen"
#define DEF_VOL  70
#define DEF_BL    80
#define DEF_SPEED 100

static nvs_handle_t s_h;
static bool s_ready;
static uint8_t s_vol = DEF_VOL;
static uint8_t s_bl = DEF_BL;
static uint16_t s_speed = DEF_SPEED;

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
    if (nvs_get_u8(s_h, "vol", &v) == ESP_OK && v >= 10 && v <= 100) {
        s_vol = v;
    }
    if (nvs_get_u8(s_h, "bl", &b) == ESP_OK && b >= 30 && b <= 100) {
        s_bl = b;
    }
    if (nvs_get_u16(s_h, "speed", &sp) == ESP_OK && sp >= 50 && sp <= 200) {
        s_speed = sp;
    }
    ESP_LOGI(TAG, "设置：音量 %u%% / 亮度 %u%% / 倍速 %u.%02ux",
             (unsigned)s_vol, (unsigned)s_bl, (unsigned)(s_speed / 100),
             (unsigned)(s_speed % 100));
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
