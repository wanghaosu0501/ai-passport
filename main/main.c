// main/main.c
// 随身听固件启动编排：I2C → 显示 → LVGL → 播放器 → 界面 → 背光 → 电池 → 按键。
// 三键语义（三页：列表 / 播放 / 设置）：
//   单击上/下  列表页移动选中项；播放页上一首/下一首；设置页切换项目
//   长按上/下  列表页收藏/取消收藏；播放页快退/快进 10 秒；设置页无
//   单击OK     列表页播放选中项（有断点则续播）；播放页暂停/继续；设置页切换数值
//   长按OK     列表页进设置；播放页/设置页返回列表
// 另外两件事也在这里：无操作 30 秒自动息屏（任意键只负责点亮），
// 以及睡眠定时到点后暂停并息屏；断点每 120 秒 / 切歌 / 暂停时写入 NVS。
#include <stdio.h>

#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "player.h"
#include "player_ui.h"
#include "settings.h"

static const char *TAG = "app";

// 背光固定 80%：屏幕小、电池供电，100% 太耗电，60% 以下户外偏暗。
#define APP_BRIGHTNESS 80
#define BATTERY_PERIOD_US   (30LL * 1000 * 1000)
#define DIM_AFTER_US        (30LL * 1000 * 1000)   // 无操作 30 秒息屏
#define SAVE_PERIOD_US      (120LL * 1000 * 1000)  // 断点最多每 2 分钟落盘一次

static int64_t s_last_act_us;
static bool s_dimmed;
static bool s_wake_swallow;   // 点亮屏幕的那一次按键不再执行动作

// 睡眠定时按"实际播放时长"累计，暂停就清零
static int64_t s_play_acc_us;
static int s_prev_playing;

// 断点落盘去重
static int s_saved_idx = -2;
static int64_t s_saved_us = -SAVE_PERIOD_US;

static void note_activity(void)
{
    s_last_act_us = esp_timer_get_time();
}

static void screen_wake(void)
{
    s_dimmed = false;
    bsp_display_backlight(settings_brightness());
}

// 按键回调运行在 BSP 的 esp_timer 任务里：只做 O(1) 的界面操作，禁止阻塞。
// 界面函数内部自己加 LVGL 锁；播放器接口只改标志位，因此这里不会卡住按键任务。
static void on_button(bsp_btn_t btn, bsp_btn_ev_t ev, void *user)
{
    (void)user;

    if (ev == BSP_BTN_PRESS) {
        note_activity();
        if (s_dimmed) {
            screen_wake();
            s_wake_swallow = true;   // 这次按键只用来点亮，不触发播放/翻页
        }
        return;
    }
    if (ev == BSP_BTN_RELEASE) {
        return;
    }
    if (s_wake_swallow) {
        if (ev == BSP_BTN_CLICK || ev == BSP_BTN_LONG) {
            s_wake_swallow = false;
        }
        return;
    }
    note_activity();

    const int dir = (btn == BSP_BTN_UP) ? -1 : +1;
    switch (ev) {
    case BSP_BTN_CLICK:
        if (btn == BSP_BTN_OK) {
            player_ui_confirm();
        } else {
            player_ui_click_updown(dir);
        }
        break;
    case BSP_BTN_LONG:
        if (btn == BSP_BTN_OK) {
            player_ui_long_confirm();
        } else {
            player_ui_long_updown(dir);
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

static void save_resume(const player_state_t *st)
{
    if (st->index < 0) {
        return;
    }
    settings_set_last(st->index, st->pos_ms);
    s_saved_idx = st->index;
    s_saved_us = esp_timer_get_time();
}

static void app_tick(void)
{
    const int64_t now = esp_timer_get_time();
    player_state_t st;
    player_get_state(&st);

    // --- 睡眠定时：累计播放时长到点就停 ---
    const int sleep_min = settings_sleep_min();
    if (st.playing) {
        s_play_acc_us += 1000 * 1000;
        if (sleep_min > 0 && s_play_acc_us >= (int64_t)sleep_min * 60LL * 1000LL * 1000LL) {
            ESP_LOGI(TAG, "睡眠定时 %d 分钟到点，暂停并息屏", sleep_min);
            save_resume(&st);
            player_stop();
            s_play_acc_us = 0;
            player_ui_long_confirm();   // 回列表页，夜里亮着播放页没必要
            if (!s_dimmed) {
                s_dimmed = true;
                bsp_display_backlight(0);
            }
        }
    } else {
        s_play_acc_us = 0;
    }

    // --- 无操作自动息屏（播放继续，背光关掉；设置页可以关掉这个行为）---
    if (!s_dimmed && settings_autodim() && now - s_last_act_us > DIM_AFTER_US) {
        s_dimmed = true;
        bsp_display_backlight(0);
    }

    // --- 断点：切歌、暂停瞬间、以及播放中每 2 分钟各存一次 ---
    if (st.index >= 0) {
        const bool track_changed = (st.index != s_saved_idx);
        const bool just_paused = (!st.playing && s_prev_playing);
        const bool periodic = (st.playing && now - s_saved_us > SAVE_PERIOD_US);
        if (track_changed || just_paused || periodic) {
            save_resume(&st);
        }
    }
    s_prev_playing = st.playing;
}

void app_main(void)
{
    ESP_LOGI(TAG, "AI Passport 随身听启动（ESP32-C3 / 8MB / 无 PSRAM）");

    // 设置最先读：音量/亮度/倍速/模式/断点都是掉电保存的，后续按这些值初始化硬件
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
    // 掉电保存的音量、倍速、播放模式在播放器起来后就生效
    player_set_volume(settings_volume());
    player_set_speed((float)settings_speed_pct() / 100.0f);
    player_set_mode(settings_play_mode());

    // 收藏清单打到日志：PC 端 tools/fetch_music.py 可以照着这个口味找免费授权的歌
    int fav_n = 0;
    for (int i = 0; i < player_count(); i++) {
        if (settings_fav(i)) {
            ESP_LOGI(TAG, "收藏[%d] %s", i, player_name(i));
            fav_n++;
        }
    }
    if (fav_n == 0) {
        ESP_LOGI(TAG, "收藏：暂无（列表页长按上/下 可标记）");
    }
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

    note_activity();
    int64_t last_batt_us = esp_timer_get_time();
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const int64_t now = esp_timer_get_time();
        if (now - last_batt_us >= BATTERY_PERIOD_US) {
            refresh_battery();
            last_batt_us = now;
        }
        app_tick();
    }
}
