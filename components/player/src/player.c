// components/player/src/player.c
// 播放任务：按需取帧 → Opus 解码 → OLA 变速（音高不变）→ 阻塞写 I2S。
// 不碰 LVGL、不加锁等待；切歌/暂停/倍速只是改几个标志位，由任务下一轮读到。
#include "player.h"

#include <math.h>
#include <string.h>

#include "bsp_audio.h"
#include "esp_audio_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_lc3_dec.h"
#include "esp_log.h"
#include "esp_opus_dec.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "music_assets.h"

static const char *TAG = "player";

#define PLAYER_PRIO      5      // 高于 LVGL(4)：I2S DMA 只有几十毫秒，被界面重绘抢占就会断音
// 16KB：LC3 8KB 够，但 Opus 解码内部缓冲大得多，8KB 实测直接 Stack protection fault
#define PLAYER_STACK     16384
#define IDLE_DELAY_MS    20
#define PCM_MAX_SAMPLES  1024   // Opus 20ms@48kHz = 960 样本，LC3 10ms@32kHz = 320
// 停播后多久挂起 ES8311/I2S：功放常开，让 codec 与时钟一直跑纯属白耗电；
// 再短会频繁开关，而开关本身有静态噪声。
#define AUDIO_IDLE_OFF_US  (3LL * 1000 * 1000)

// --- 变速不变调（OLA）-----------------------------------------------------
// 每个分析窗 960 样本（20ms@48k），输出 480 样本；窗与窗 50% 重叠、用互补窗相加。
// 每产生 480 个输出样本，输入前进 480*倍速 个样本：
//   倍速 2.0 → 输入走得快 → 同一首歌更快放完，但每秒仍是 48k 样本，音高不变。
//   倍速 0.5 → 输入走得慢 → 拖慢播放。
// 这是最省 CPU 的做法：每 10ms 只做 480 次乘加 + 一次 2KB memmove。
#define OLA_WIN    960
#define OLA_OUT    480
// 需要同时容纳：一个分析窗 960 + 最大前进量 960 + 余量，给 4096 足够
#define OLA_BUF    4096

static esp_audio_dec_handle_t s_dec;
static int16_t s_pcm[PCM_MAX_SAMPLES];
static bool s_audio_ready;
static bool s_audio_suspended;
static bool s_task_started;
static uint8_t s_volume = 70;

static int16_t s_ola_buf[OLA_BUF];
static int s_ola_len;
static int32_t s_ola_tail[OLA_OUT];       // 上一窗右半边的加权重叠量（Q15 前）
static uint16_t s_win_h[OLA_OUT];         // 上升窗
static uint16_t s_win_t[OLA_OUT];         // 下降窗 = 1 - 上升窗
static float s_speed = 1.0f;
static float s_hop_frac;
static int s_ola_track = -2;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_cur = -1;
static uint32_t s_frame;
static bool s_playing;
static bool s_paused;
static uint8_t s_mode = 0;
// 跳转只在任务里落地：界面把目标帧写进这两个变量，任务下一轮先做 ola_reset 再解码，
// 否则跳过的那段残留窗会和新位置叠一起，听起来就是一声爆音。
static volatile bool s_seek_req;
static volatile uint32_t s_seek_frame;

static esp_err_t audio_ensure(void)
{
    if (s_audio_ready) {
        return ESP_OK;
    }
    const music_header_t *h = music_assets_header();
    if (!h) {
        return ESP_ERR_INVALID_STATE;
    }
    // I2S + ES8311 只在第一次播放时打开：平时不上电，省电也避免上电爆音。
    esp_err_t err = bsp_audio_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "音频初始化失败: %s", esp_err_to_name(err));
        return err;
    }
    if (s_audio_suspended) {
        err = bsp_audio_wake();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "音频唤醒失败: %s", esp_err_to_name(err));
            return err;
        }
        s_audio_suspended = false;
    }
    err = bsp_audio_set_format(h->sample_rate, 16, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "音频格式设置失败: %s", esp_err_to_name(err));
        return err;
    }
    bsp_audio_set_volume(s_volume);
    s_audio_ready = true;
    return ESP_OK;
}

static void ola_reset(void)
{
    s_ola_len = 0;
    s_hop_frac = 0;
    memset(s_ola_tail, 0, sizeof(s_ola_tail));
}

// 从缓冲区产出一段 480 样本；数据不够返回 0（调用方先补解码数据）
static int ola_produce(int16_t *out)
{
    const float step = (float)OLA_OUT * s_speed;
    const int hop = (int)(step + s_hop_frac);
    if (hop < 1 || s_ola_len < hop + OLA_WIN) {
        return 0;
    }
    s_hop_frac = step + s_hop_frac - (float)hop;

    for (int i = 0; i < OLA_OUT; i++) {
        const int32_t acc = s_ola_tail[i] + (int32_t)s_ola_buf[i] * s_win_h[i];
        int32_t v = acc >> 15;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        out[i] = (int16_t)v;
        s_ola_tail[i] = (int32_t)s_ola_buf[OLA_OUT + i] * s_win_t[i];
    }

    memmove(s_ola_buf, s_ola_buf + hop, (size_t)(s_ola_len - hop) * sizeof(int16_t));
    s_ola_len -= hop;
    return OLA_OUT;
}

// 解一帧并追加到 OLA 缓冲区；失败时补静音，保证时钟不断。
static void decode_append(const music_header_t *h, int track, uint32_t frame, int samples)
{
    if (s_ola_len + samples > OLA_BUF) {
        return;   // 理论上不会发生：产出循环保证缓冲不会被填满
    }
    int16_t tmp[PCM_MAX_SAMPLES];
    const uint8_t *src = music_assets_track_data(track) + (size_t)frame * h->frame_bytes;
    esp_audio_dec_in_raw_t raw = {
        .buffer = (uint8_t *)src,
        .len = h->frame_bytes,
        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
    };
    esp_audio_dec_out_frame_t out = { .buffer = (uint8_t *)tmp, .len = sizeof(tmp) };
    const esp_audio_err_t dr = esp_audio_dec_process(s_dec, &raw, &out);
    if (dr != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "解码失败 track=%d frame=%u err=%d", track, (unsigned)frame, (int)dr);
        memset(tmp, 0, (size_t)samples * sizeof(int16_t));
    } else {
        const int n = (int)(out.decoded_size / sizeof(int16_t));
        if (n > 0 && n != samples) {
            // 解码器给的样本数与帧时长不一致时才走这里（正常永远相等）
            samples = n;
        }
    }
    memcpy(s_ola_buf + s_ola_len, tmp, (size_t)samples * sizeof(int16_t));
    s_ola_len += samples;
}

static void player_task(void *arg)
{
    (void)arg;
    int64_t dec_us = 0;
    int dec_n = 0;
    int64_t last_active_us = esp_timer_get_time();

    for (;;) {
        int cur;
        bool run;
        uint32_t frame;
        taskENTER_CRITICAL(&s_mux);
        cur = s_cur;
        run = s_playing && !s_paused;
        frame = s_frame;
        taskEXIT_CRITICAL(&s_mux);

        if (s_seek_req) {
            taskENTER_CRITICAL(&s_mux);
            if (s_seek_req) {
                s_frame = s_seek_frame;
                s_seek_req = false;
                frame = s_frame;
            }
            taskEXIT_CRITICAL(&s_mux);
            ola_reset();
        }

        if (!run || cur < 0) {
            // 停播/暂停超过 3 秒就关掉音频链路（唯一持有者就是本任务，无并发开关）
            if (s_audio_ready && esp_timer_get_time() - last_active_us > AUDIO_IDLE_OFF_US) {
                bsp_audio_sleep();
                s_audio_ready = false;
                s_audio_suspended = true;
                ESP_LOGI(TAG, "空闲挂起音频链路");
            }
            vTaskDelay(pdMS_TO_TICKS(IDLE_DELAY_MS));
            continue;
        }

        if (!s_audio_ready && audio_ensure() != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        const music_header_t *h = music_assets_header();
        const music_track_t *t = music_assets_track(cur);
        if (!h || !t) {
            vTaskDelay(pdMS_TO_TICKS(IDLE_DELAY_MS));
            continue;
        }
        if (cur != s_ola_track) {
            ola_reset();     // 换歌：丢掉上一首残留的窗
            s_ola_track = cur;
        }
        if (frame >= t->frames) {
            // 一曲播完：按播放模式决定下一首
            const int n = music_assets_count();
            int next = cur;
            if (s_mode == 1) {
                next = cur;                       // 单曲循环：原地从头再来
            } else if (s_mode == 2 && n > 1) {
                const int r = (int)(esp_random() % (uint32_t)(n - 1));
                next = (r >= cur) ? r + 1 : r;    // 随机：跳过当前这首
            } else {
                next = (cur + 1) % n;             // 顺序：最后一首回到第一首
            }
            taskENTER_CRITICAL(&s_mux);
            if (s_cur == cur) {
                s_cur = next;
                s_frame = 0;
            }
            taskEXIT_CRITICAL(&s_mux);
            ola_reset();
            continue;
        }

        const int frame_samples = (int)(h->sample_rate * h->frame_ms / 1000);
        if (frame_samples <= 0 || frame_samples > PCM_MAX_SAMPLES) {
            ESP_LOGW(TAG, "帧样本数异常: %d", frame_samples);
            taskENTER_CRITICAL(&s_mux);
            s_playing = false;
            taskEXIT_CRITICAL(&s_mux);
            continue;
        }

        // 攒够一个 20ms 输出块（960 样本）：变速时每块要吃掉 960*倍速 个输入样本
        int got = 0;
        bool interrupted = false;
        while (got < frame_samples) {
            const int n = ola_produce(s_pcm + got);
            if (n > 0) {
                got += n;
                continue;
            }

            uint32_t f;
            int c2;
            bool r2;
            taskENTER_CRITICAL(&s_mux);
            c2 = s_cur;
            r2 = s_playing && !s_paused;
            f = s_frame;
            taskEXIT_CRITICAL(&s_mux);
            if (!r2 || c2 != cur || f >= t->frames) {
                interrupted = true;   // 中途切歌/暂停：这一块丢掉，下一轮重新来
                break;
            }

            const int64_t t0 = esp_timer_get_time();
            decode_append(h, cur, f, frame_samples);
            dec_us += esp_timer_get_time() - t0;

            taskENTER_CRITICAL(&s_mux);
            if (s_cur == cur) {
                s_frame = f + 1;
            }
            taskEXIT_CRITICAL(&s_mux);

            if (++dec_n >= 50) {
                // 实时率 = 这段时间的音频时长 / 解码耗时，>1 才跟得上
                const double rt = dec_us > 0
                    ? (double)dec_n * h->frame_ms * 1000.0 / (double)dec_us : 0.0;
                ESP_LOGI(TAG, "解码 %d 帧 %.1f ms，实时率 %.1fx，倍速 %.2fx",
                         dec_n, dec_us / 1000.0, rt, (double)s_speed);
                dec_us = 0;
                dec_n = 0;
            }
        }
        if (interrupted || got <= 0) {
            continue;
        }

        if (bsp_audio_write(s_pcm, (size_t)got * sizeof(int16_t)) != ESP_OK) {
            ESP_LOGW(TAG, "I2S 写失败，暂停");
            taskENTER_CRITICAL(&s_mux);
            s_paused = true;
            taskEXIT_CRITICAL(&s_mux);
            continue;
        }
        last_active_us = esp_timer_get_time();
    }
}

esp_err_t player_init(void)
{
    if (s_task_started) {
        return ESP_OK;
    }
    esp_err_t err = music_assets_mount();
    if (err != ESP_OK) {
        return err;
    }

    // 互补窗：w[i] 上升 + (1-w[i]) 下降 = 1，重叠相加后音量恒定、无嗡嗡声。
    for (int i = 0; i < OLA_OUT; i++) {
        const double w = 0.5 - 0.5 * cos(3.14159265358979 * (i + 0.5) / OLA_OUT);
        s_win_h[i] = (uint16_t)(w * 32767.0);
        s_win_t[i] = (uint16_t)((1.0 - w) * 32767.0);
    }

    const music_header_t *h = music_assets_header();
    esp_audio_err_t aerr = esp_audio_dec_register_default();
    if (aerr != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "解码器注册失败: %d", (int)aerr);
        return ESP_ERR_INVALID_STATE;
    }
    esp_lc3_dec_cfg_t lc3_cfg = {
        .sample_rate = h->sample_rate,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = (uint8_t)(h->frame_ms * 10),
        .nbyte = (uint16_t)h->frame_bytes,
        .is_cbr = true,
        .len_prefixed = false,
    };
    esp_opus_dec_cfg_t opus_cfg = {
        .sample_rate = h->sample_rate,
        .channel = 1,
        .frame_duration = (h->frame_ms == 20) ? ESP_OPUS_DEC_FRAME_DURATION_20_MS
                                             : ESP_OPUS_DEC_FRAME_DURATION_10_MS,
        .self_delimited = false,
    };
    // 编码类型写在曲库头里：LC3 与 Opus 两种曲库都能放
    const bool is_opus = (h->codec == MUSIC_CODEC_OPUS);
    esp_audio_dec_cfg_t dec_cfg = {
        .type = is_opus ? ESP_AUDIO_TYPE_OPUS : ESP_AUDIO_TYPE_LC3,
        .cfg = is_opus ? (void *)&opus_cfg : (void *)&lc3_cfg,
        .cfg_sz = is_opus ? sizeof(opus_cfg) : sizeof(lc3_cfg),
    };
    aerr = esp_audio_dec_open(&dec_cfg, &s_dec);
    if (aerr != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "解码器创建失败: %d（%s %u ms / %u Hz / %u B/帧）", (int)aerr,
                 is_opus ? "OPUS" : "LC3", (unsigned)h->frame_ms, (unsigned)h->sample_rate,
                 (unsigned)h->frame_bytes);
        return ESP_ERR_INVALID_STATE;
    }

    BaseType_t ok = xTaskCreate(player_task, "player", PLAYER_STACK, NULL, PLAYER_PRIO, NULL);
    if (!ok) {
        ESP_LOGE(TAG, "播放任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    s_task_started = true;
    ESP_LOGI(TAG, "播放器就绪：%s %u ms / %u Hz / %u B/帧，%d 首，倍速 %.2fx",
             is_opus ? "OPUS" : "LC3", (unsigned)h->frame_ms,
             (unsigned)h->sample_rate, (unsigned)h->frame_bytes, music_assets_count(),
             (double)s_speed);
    return ESP_OK;
}

int player_count(void)
{
    return music_assets_count();
}

const char *player_name(int i)
{
    return music_assets_name(i);
}

uint32_t player_dur_ms(int i)
{
    const music_header_t *h = music_assets_header();
    const music_track_t *t = music_assets_track(i);
    return (h && t) ? (uint32_t)t->frames * h->frame_ms : 0;
}

esp_err_t player_play(int i)
{
    if (i < 0 || i >= music_assets_count()) {
        return ESP_ERR_INVALID_ARG;
    }
    // 音频链路的开关只由播放任务做（它同时负责空闲 3 秒后挂起），这里只改状态位，
    // 避免 UI 任务和播放任务同时开关 codec。
    taskENTER_CRITICAL(&s_mux);
    if (s_cur != i) {
        s_cur = i;
        s_frame = 0;
    }
    s_playing = true;
    s_paused = false;
    taskEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

esp_err_t player_play_from(int i, uint32_t pos_ms)
{
    if (i < 0 || i >= music_assets_count()) {
        return ESP_ERR_INVALID_ARG;
    }
    const music_header_t *h = music_assets_header();
    const music_track_t *t = music_assets_track(i);
    uint32_t frame = (h && h->frame_ms) ? pos_ms / h->frame_ms : 0;
    if (t && frame >= t->frames) {
        frame = t->frames ? t->frames - 1 : 0;
    }
    taskENTER_CRITICAL(&s_mux);
    s_cur = i;
    s_frame = frame;
    s_seek_frame = frame;
    s_seek_req = true;     // 让任务清掉旧的重叠窗再接着解码
    s_playing = true;
    s_paused = false;
    taskEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

void player_seek_ms(uint32_t pos_ms)
{
    const music_header_t *h = music_assets_header();
    const int cur = s_cur;
    const music_track_t *t = music_assets_track(cur);
    if (!h || !h->frame_ms || !t) {
        return;
    }
    uint32_t frame = pos_ms / h->frame_ms;
    if (frame >= t->frames) {
        frame = t->frames ? t->frames - 1 : 0;
    }
    taskENTER_CRITICAL(&s_mux);
    if (s_cur == cur) {
        s_seek_frame = frame;
        s_seek_req = true;
    }
    taskEXIT_CRITICAL(&s_mux);
}

void player_set_mode(uint8_t mode)
{
    s_mode = mode > 2 ? 0 : mode;
}

void player_toggle(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_playing) {
        s_paused = !s_paused;
    }
    taskEXIT_CRITICAL(&s_mux);
}

static void player_step(int dir)
{
    const int n = music_assets_count();
    if (n <= 0) {
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    int cur = s_cur;
    cur = (cur < 0) ? (dir > 0 ? 0 : n - 1) : (cur + dir + n) % n;
    s_cur = cur;
    s_frame = 0;
    s_playing = true;
    s_paused = false;
    taskEXIT_CRITICAL(&s_mux);
}

void player_next(void)
{
    player_step(+1);
}

void player_prev(void)
{
    player_step(-1);
}

void player_stop(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_playing = false;
    s_paused = false;
    s_frame = 0;
    taskEXIT_CRITICAL(&s_mux);
}

void player_set_volume(uint8_t percent)
{
    s_volume = percent > 100 ? 100 : percent;
    bsp_audio_set_volume(s_volume);
}

void player_set_speed(float speed)
{
    if (speed < 0.5f) {
        speed = 0.5f;
    } else if (speed > 2.0f) {
        speed = 2.0f;
    }
    s_speed = speed;
    // 速度变了相位就对不上：清掉重叠量，避免旧窗与新速度叠加成爆音
    memset(s_ola_tail, 0, sizeof(s_ola_tail));
    s_hop_frac = 0;
}

float player_get_speed(void)
{
    return s_speed;
}

void player_get_state(player_state_t *out)
{
    if (!out) {
        return;
    }
    const music_header_t *h = music_assets_header();
    taskENTER_CRITICAL(&s_mux);
    out->index = s_cur;
    out->playing = s_playing && !s_paused;
    out->paused = s_paused;
    out->pos_ms = h ? s_frame * h->frame_ms : 0;
    taskEXIT_CRITICAL(&s_mux);
    out->count = music_assets_count();
    out->dur_ms = player_dur_ms(out->index);
    out->speed_pct = (uint16_t)(s_speed * 100.0f + 0.5f);
}
