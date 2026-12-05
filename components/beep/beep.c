#include "beep.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "beep";

#define BEEP_BCLK  15
#define BEEP_LRCK  16
#define BEEP_DOUT  7
#define BEEP_RATE  44100
#define BEEP_FREQ  2093.0f      /* C7 */
#define BEEP_MS    100          /* 每声 100ms */
#define BEEP_GAP   140          /* 每两声之间 */
#define BEEP_CYCLE 1500         /* 响三声停一下，再继续，直到有人按停 */
/* 没人管的时候别无限响：约 2.8 分钟后自动停，省电也免得吵 */
#define BEEP_MAX_CYCLES 80

static i2s_chan_handle_t s_tx = NULL;
/* BUG-22：响铃/按键音/PCM 三个执行体共用 s_tx。
   用「使用计数 + 互斥锁」管通道：只有最后一个使用者才删通道，
   避免各自无条件 i2s_del_channel 造成二次删除/空句柄写。 */
static SemaphoreHandle_t s_i2s_lock = NULL;
static portMUX_TYPE s_i2s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_i2s_users = 0;
static volatile bool s_stop = false;
static bool s_tick_mute = false;
static volatile bool s_active = false;
static int s_vol = 80;

/* ---------------------------------------------------------------- 音量 */

static void vol_load(void)
{
    nvs_handle_t h;
    if (nvs_open("beep", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = 80;
    if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= 100) {
        s_vol = v;
    }
    nvs_close(h);
}

void beep_set_volume(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_vol = percent;

    nvs_handle_t h;
    if (nvs_open("beep", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vol", (uint8_t) percent);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "闹钟音量 %d%%", percent);
}

int beep_volume(void)
{
    return s_vol;
}

/* ---------------------------------------------------------------- I2S */

/* 锁住 s_tx 的创建/销毁（不覆盖播放过程，播放期间允许多人共用通道） */
static void i2s_take(void)
{
    if (s_i2s_lock == NULL) {
        /* 首次创建也要防并发：两个任务同时进这里会各建一把锁 */
        portENTER_CRITICAL(&s_i2s_mux);
        if (s_i2s_lock == NULL) {
            s_i2s_lock = xSemaphoreCreateMutex();
        }
        portEXIT_CRITICAL(&s_i2s_mux);
    }
    if (s_i2s_lock) {
        xSemaphoreTake(s_i2s_lock, portMAX_DELAY);
    }
}

static void i2s_give(void)
{
    if (s_i2s_lock) {
        xSemaphoreGive(s_i2s_lock);
    }
}

/* 归还通道使用计数；计数归零才真正 disable + delete（BUG-22） */
static void release_i2s(void)
{
    i2s_take();
    if (s_i2s_users > 0) {
        s_i2s_users--;
    }
    if (s_i2s_users == 0 && s_tx != NULL) {
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    i2s_give();
}

static bool ensure_init(void)
{
    i2s_take();
    if (s_tx != NULL) {
        s_i2s_users++;              /* 复用：登记一个新的使用者 */
        i2s_give();
        return true;
    }
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    cc.auto_clear = true;
    esp_err_t err = i2s_new_channel(&cc, &s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        s_tx = NULL;
        i2s_give();
        return false;
    }
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BEEP_RATE),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(
                I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BEEP_BCLK,
            .ws = BEEP_LRCK,
            .dout = BEEP_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {false, false, false},
        },
    };
    err = i2s_channel_init_std_mode(s_tx, &sc);
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_tx);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2S 初始化失败: %s", esp_err_to_name(err));
        i2s_del_channel(s_tx);
        s_tx = NULL;
        i2s_give();
        return false;
    }
    s_i2s_users = 1;                /* 新建通道：从 1 个使用者开始计数 */
    i2s_give();
    return true;
}

static void beep_once(int16_t *chunk, int total, float *phase)
{
    const float dphase = 2.0f * (float) M_PI * BEEP_FREQ / (float) BEEP_RATE;
    /* BUG-70：0 = 静音，不能再兜底到 1，否则音量调到 0 仍有声音 */
    float amp = 30000.0f * (float) s_vol / 100.0f;

    int done = 0;
    while (done < total && !s_stop) {
        int n = total - done;
        if (n > 256) {
            n = 256;
        }
        for (int i = 0; i < n; i++) {
            int16_t v = (int16_t) (amp * sinf(*phase));
            *phase += dphase;
            if (*phase > 6.2831853f) {
                *phase -= 6.2831853f;
            }
            chunk[i * 2] = v;
            chunk[i * 2 + 1] = v;
        }
        size_t w = 0;
        /* BUG-72：写失败必须停下，不能按「已写」推进 */
        esp_err_t werr = i2s_channel_write(s_tx, chunk, (size_t) n * 4, &w,
                                           pdMS_TO_TICKS(500));
        if (werr != ESP_OK) {
            ESP_LOGD(TAG, "闹钟 I2S 写入失败: %s", esp_err_to_name(werr));
            break;
        }
        done += n;
    }
}

static void beep_task(void *arg)
{
    (void) arg;
    /* BUG-22：s_active / s_stop 改由 beep_alarm_start 在建任务前设置，
       这里不再重复置位，免得并发启动时两个任务都通过检查 */

    if (!ensure_init()) {
        s_active = false;
        vTaskDelete(NULL);
        return;
    }

    int16_t chunk[256 * 2];
    float phase = 0.0f;
    const int total = BEEP_RATE * BEEP_MS / 1000;

    int cycles = 0;
    while (!s_stop) {
        for (int k = 0; k < 3 && !s_stop; k++) {
            beep_once(chunk, total, &phase);
            if (k < 2) {
                vTaskDelay(pdMS_TO_TICKS(BEEP_GAP));
            }
        }
        cycles++;
        if (cycles >= BEEP_MAX_CYCLES) {
            ESP_LOGW(TAG, "闹钟响了 %d 轮没人按停，自动关闭", cycles);
            break;
        }
        if (!s_stop) {
            vTaskDelay(pdMS_TO_TICKS(BEEP_CYCLE));
        }
    }

    release_i2s();                  /* BUG-22：只归还自己的引用，不越权删通道 */
    s_active = false;
    vTaskDelete(NULL);
}

/* 按键提示音：20ms 短音。用独立小任务播放，播完立刻退出释放 I2S，
   不常驻，避免和闹钟/喇叭抢资源 */
static void tick_task(void *arg)
{
    (void) arg;
    if (beep_alarm_active()) {          /* 闹钟在响就别插嘴 */
        vTaskDelete(NULL);
        return;
    }
    if (!ensure_init()) {
        vTaskDelete(NULL);
        return;
    }
    const int total = BEEP_RATE * 20 / 1000;
    /* BUG-70：音量 0 时 amp=0，直接静音，不再兜底到 800 */
    float amp = 12000.0f * (float) s_vol / 100.0f;
    const float dphase = 2.0f * (float) M_PI * 2000.0f / (float) BEEP_RATE;
    float phase = 0.0f;
    static int16_t chunk[64 * 2];
    int done = 0;
    while (done < total) {
        int n = total - done;
        if (n > 64) {
            n = 64;
        }
        for (int i = 0; i < n; i++) {
            int16_t v = (int16_t) (amp * sinf(phase));
            phase += dphase;
            if (phase > 6.2831853f) {
                phase -= 6.2831853f;
            }
            chunk[i * 2] = v;
            chunk[i * 2 + 1] = v;
        }
        size_t w = 0;
        /* BUG-72：短写/失败要停下，别当成已播完 */
        esp_err_t werr = i2s_channel_write(s_tx, chunk, (size_t) n * 4, &w,
                                           pdMS_TO_TICKS(60));
        if (werr != ESP_OK) {
            ESP_LOGD(TAG, "按键音 I2S 写入失败: %s", esp_err_to_name(werr));
            break;
        }
        done += n;
    }
    release_i2s();                  /* BUG-22：只归还引用，不越权删通道 */
    vTaskDelete(NULL);
}

void beep_set_tick_mute(bool mute)
{
    s_tick_mute = mute;
}

bool beep_tick_muted(void)
{
    return s_tick_mute;
}

void beep_tick(void)
{
    if (s_tick_mute) {
        return;
    }
    if (beep_alarm_active()) {
        return;
    }
    /* BUG-71：连击时每次按键都新建一个 3KB 栈任务，
       快速连按会瞬间堆出十几个任务；50ms 内只响应一次 */
    static int64_t s_last_tick_us = 0;
    int64_t now_us = esp_timer_get_time();
    if (s_last_tick_us != 0 && now_us - s_last_tick_us < 50000) {
        return;
    }
    s_last_tick_us = now_us;
    static bool vol_loaded2 = false;
    if (!vol_loaded2) {
        vol_loaded2 = true;
        vol_load();
    }
    xTaskCreate(tick_task, "beep_tick", 3072, NULL, 2, NULL);
}

/* 播放一段单声道 PCM（16kHz int16）。阻塞调用，播完返回。
   用于语音备忘回放；和闹钟共用同一条 I2S TX，正在响铃时会直接返回。 */
void beep_play_pcm(const int16_t *pcm, int samples)
{
    if (pcm == NULL || samples <= 0 || s_active) {
        return;
    }
    static bool vol_loaded3 = false;
    if (!vol_loaded3) {
        vol_loaded3 = true;
        vol_load();
    }
    if (!ensure_init()) {
        return;
    }
    static int16_t chunk[512 * 2];
    float gain = (float) s_vol / 100.0f;
    if (gain > 1.0f) {
        gain = 1.0f;
    }
    int done = 0;
    while (done < samples) {
        int n = samples - done;
        if (n > 512) {
            n = 512;
        }
        for (int i = 0; i < n; i++) {
            int16_t v = (int16_t) ((float) pcm[done + i] * gain);
            chunk[i * 2] = v;
            chunk[i * 2 + 1] = v;
        }
        size_t w = 0;
        /* BUG-72：写失败必须停下，不能按「已写」推进 */
        esp_err_t werr = i2s_channel_write(s_tx, chunk, (size_t) n * 4, &w,
                                           pdMS_TO_TICKS(500));
        if (werr != ESP_OK) {
            ESP_LOGD(TAG, "PCM I2S 写入失败: %s", esp_err_to_name(werr));
            break;
        }
        /* 短写（超时只写出一部分）不能按 n 前进，否则后面样本错位/丢失 */
        int wrote = (int) (w / 4);
        if (wrote <= 0) {
            break;
        }
        done += wrote;
    }
    release_i2s();                  /* BUG-22：只归还引用，不越权删通道 */
}

void beep_alarm_start(void)
{
    /* BUG-22：s_active 必须在建任务前置位，否则连续调用会起两个响铃任务，
       beep_alarm_stop 只能停掉其中一个，另一个继续响 */
    if (s_active) {
        return;
    }
    static bool vol_loaded = false;
    if (!vol_loaded) {
        vol_loaded = true;
        vol_load();
    }
    s_stop = false;
    s_active = true;                /* 先占位，任务内不再置位 */
    if (xTaskCreate(beep_task, "beep", 3072, NULL, 3, NULL) != pdPASS) {
        s_active = false;           /* 创建失败不能把状态卡在"响铃中" */
        ESP_LOGE(TAG, "闹钟任务创建失败");
    }
}

void beep_alarm_stop(void)
{
    s_stop = true;
}

bool beep_alarm_active(void)
{
    return s_active;
}
