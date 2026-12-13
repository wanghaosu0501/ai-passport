// main/main.c
// 随身听固件启动编排：I2C → 显示 → LVGL → 播放器 → 界面 → 背光 → 电池 → 按键。
// 三键语义（三页：列表 / 播放 / 设置）：
//   上/下   列表页移动选中项；播放页上一首/下一首；设置页切换项目
//   OK      列表页播放选中项；播放页暂停/继续；设置页切换数值
//   长按OK  列表页进设置；播放页/设置页返回列表
#include <stdio.h>

#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "player.h"
#include "player_ui.h"
#include "settings.h"

static const char *TAG = "app";

// 背光固定 80%：屏幕小、电池供电，100% 太耗电，60% 以下户外偏暗。
#define APP_BRIGHTNESS 80
#define BATTERY_PERIOD_MS (30 * 1000)

// 按键回调运行在 BSP 的 esp_timer 任务里：只做 O(1) 的界面操作，禁止阻塞。
// 上/下在按下瞬间响应（降低感知延迟），OK 用单击/长按区分，避免一次按键触发两次。
static void on_button(bsp_btn_t btn, bsp_btn_ev_t ev, void *user)
{
    (void)user;
    switch (ev) {
    case BSP_BTN_PRESS:
        if (btn == BSP_BTN_UP) {
            player_ui_move(-1);
        } else if (btn == BSP_BTN_DOWN) {
            player_ui_move(+1);
        }
        break;
    case BSP_BTN_CLICK:
        if (btn == BSP_BTN_OK) {
            player_ui_confirm();
        }
        break;
    case BSP_BTN_LONG:
        if (btn == BSP_BTN_OK) {
            player_ui_long_confirm();
        }
        break;
    default:
        break;
    }
}

// 电池只用于右上角显示：读不到就是 "--"，不影响播放。
static void refresh_battery(void)
{
    char text[16];
    const int soc = bsp_battery_soc();
    if (soc < 0) {
        snprintf(text, sizeof(text), "--");
    } else {
        snprintf(text, sizeof(text), "%d%%", soc);
    }
    player_ui_set_battery(text);
}

void app_main(void)
{
    ESP_LOGI(TAG, "AI Passport 随身听启动（ESP32-C3 / 8MB / 无 PSRAM）");

    // 设置最先读：音量/亮度/倍速都是掉电保存的，后续按这些值初始化硬件
    settings_init();

    if (bsp_i2c_init() != ESP_OK) {
        ESP_LOGW(TAG, "I2C0 初始化失败（电池/音频会降级）");
    }
    if (bsp_display_init() != ESP_OK) {
        ESP_LOGE(TAG, "显示初始化失败，停在 bring-up 阶段");
        return;
    }
    if (!bsp_lvgl_init()) {
        ESP_LOGE(TAG, "LVGL 初始化失败");
        return;
    }

    // 播放器先起：界面创建时就能按真实曲目数量建列表。
    esp_err_t err = player_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "播放器不可用：%s（界面显示无曲目）", esp_err_to_name(err));
    }
    // 掉电保存的音量与倍速在播放器起来后就生效
    player_set_volume(settings_volume());
    player_set_speed((float)settings_speed_pct() / 100.0f);
    player_ui_init();
    // 首帧由 LVGL 任务异步刷出；背光在界面建好后才开，避免上电白屏。
    bsp_display_backlight(settings_brightness());

    if (bsp_battery_init() != ESP_OK) {
        ESP_LOGW(TAG, "电池不可用（右上角显示 --）");
    }
    refresh_battery();

    if (bsp_button_init(on_button, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "按键初始化失败（界面只能看不能操作）");
    }

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(BATTERY_PERIOD_MS));
        refresh_battery();
    }
}
