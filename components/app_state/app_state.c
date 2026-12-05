/*
 * 全局运行状态
 *
 * 只放两样东西：
 *   - 当前状态（已认证/登录中/失败…）和一行详情，屏幕和串口共享
 *   - 动作请求（重试登录、重连 WiFi、重启、重画屏幕）
 *
 * 所有读写都过一把互斥锁：主循环在写、串口任务在读，detail 是 48 字节的
 * 字符串，不加锁可能读到半截中文。
 */
#include "app_state.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "app_state";

static SemaphoreHandle_t s_lock = NULL;
static app_state_t s_state = APP_ST_BOOT;
static char s_detail[48] = "";
static uint32_t s_actions = 0;
static int64_t s_boot_us = 0;

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

/* BUG-88：按 UTF-8 字符边界截断，避免 snprintf 把半个汉字写进 detail。
   从截断处往前跳过所有续字节（0x80~0xBF），停在字符起始字节后再截断。 */
static void copy_detail(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char) src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void app_state_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        /* BUG-88：创建失败要暴露，别静默退化成无锁 */
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "互斥锁创建失败，状态访问退化为无锁");
        }
    }
    /* BUG-88：重置也要加锁，否则可能和主循环/串口任务并发，
       把刚排队的动作清掉或读到半截 detail */
    lock();
    s_boot_us = esp_timer_get_time();
    s_state = APP_ST_BOOT;
    s_detail[0] = '\0';
    s_actions = 0;
    unlock();
}

void app_state_set(app_state_t st, const char *detail)
{
    lock();
    s_state = st;
    if (detail != NULL) {
        copy_detail(s_detail, sizeof(s_detail), detail);
    }
    unlock();
}

app_state_t app_state_get(char *detail, size_t cap)
{
    app_state_t st;
    lock();
    st = s_state;
    if (detail && cap > 0) {
        copy_detail(detail, cap, s_detail);
    }
    unlock();
    return st;
}

const char *app_state_name(app_state_t st)
{
    switch (st) {
    case APP_ST_BOOT:   return "启动";
    case APP_ST_WIFI:   return "连接中";
    case APP_ST_PROBE:  return "检测中";
    case APP_ST_LOGIN:  return "登录中";
    case APP_ST_ONLINE: return "已认证";
    case APP_ST_NOWIFI: return "未连接";
    case APP_ST_ERROR:  return "失败";
    case APP_ST_WAIT:   return "待认证";
    case APP_ST_NIGHT:  return "睡眠模式";
    default:            return "就绪";
    }
}

const char *app_state_color(app_state_t st)
{
    switch (st) {
    case APP_ST_ONLINE: return "green";
    case APP_ST_WIFI:
    case APP_ST_PROBE:  return "yellow";
    case APP_ST_LOGIN:  return "orange";
    case APP_ST_NOWIFI:
    case APP_ST_ERROR:  return "red";
    case APP_ST_WAIT:   return "yellow";
    case APP_ST_NIGHT:  return "purple";
    default:            return "gray";
    }
}

uint32_t app_state_uptime_s(void)
{
    if (s_boot_us == 0) {
        return 0;
    }
    return (uint32_t) ((esp_timer_get_time() - s_boot_us) / 1000000);
}

void app_state_request(uint32_t actions)
{
    lock();
    s_actions |= actions;
    unlock();
}

uint32_t app_state_take_actions(void)
{
    uint32_t a;
    lock();
    a = s_actions;
    s_actions = 0;
    unlock();
    return a;
}


/* ── 启动统计 ──────────────────────────────────────────────
 * NVS 命名空间 bootlog：boots(总启动次数) / abn(异常重启次数) / last(上次异常原因码)
 * 每次启动 +1 并 commit；异常原因才 +1 到 abn。
 * 写一次 NVS 约几毫秒，一天几次启动，对寿命无影响。 */

#define BOOTLOG_NS "bootlog"

static uint32_t s_boots = 0;
static uint32_t s_abn = 0;
static int s_last_abn = -1;

const char *app_reset_text(int reason)
{
    switch ((esp_reset_reason_t) reason) {
    case ESP_RST_POWERON:   return "上电";
    case ESP_RST_SW:        return "软复位";
    case ESP_RST_PANIC:     return "崩溃";
    case ESP_RST_INT_WDT:   return "中断看门狗";
    case ESP_RST_TASK_WDT:  return "任务看门狗";
    case ESP_RST_WDT:       return "看门狗";
    case ESP_RST_DEEPSLEEP: return "深睡唤醒";
    case ESP_RST_BROWNOUT:  return "掉电";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB 复位";
    case ESP_RST_JTAG:      return "JTAG 复位";
    case ESP_RST_EXT:       return "外部复位";
    case ESP_RST_EFUSE:     return "eFuse 错误";
    case ESP_RST_PWR_GLITCH:return "电源毛刺";
    case ESP_RST_CPU_LOCKUP:return "CPU 锁死";
    case ESP_RST_UNKNOWN:   return "未知";
    default:                return "其它";
    }
}

/* USB 复位是插数据线/开串口带出来的，软复位是网页点"重启"，
   上电是正常开机——这三个都不该算进"异常"。 */
static bool reason_is_abnormal(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:
    case ESP_RST_CPU_LOCKUP:
    case ESP_RST_PWR_GLITCH:
    case ESP_RST_EFUSE:
        return true;
    default:
        return false;
    }
}

void app_bootlog_init(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    bool abn_now = reason_is_abnormal(r);

    /* NVS 打不开时也别丢功能：只在内存里从 1 开始数 */
    s_boots = 1;
    s_abn = abn_now ? 1 : 0;
    s_last_abn = abn_now ? (int) r : -1;

    nvs_handle_t h;
    if (nvs_open(BOOTLOG_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "启动统计：NVS 打不开，本次只在内存里计数");
        return;
    }

    uint32_t b = 0, a = 0;
    uint8_t last = 0xFF;
    nvs_get_u32(h, "boots", &b);
    nvs_get_u32(h, "abn", &a);
    nvs_get_u8(h, "last", &last);

    s_boots = b + 1;
    s_abn = abn_now ? (a + 1) : a;
    if (!abn_now) {
        s_last_abn = (last == 0xFF) ? -1 : (int) last;
    }

    nvs_set_u32(h, "boots", s_boots);
    nvs_set_u32(h, "abn", s_abn);
    if (abn_now) {
        nvs_set_u8(h, "last", (uint8_t) r);
    }
    esp_err_t e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "启动统计写 NVS 失败：%s", esp_err_to_name(e));
    }
}

void app_bootlog_get(uint32_t *boots, uint32_t *abn, int *last_reason)
{
    if (boots) {
        *boots = s_boots;
    }
    if (abn) {
        *abn = s_abn;
    }
    if (last_reason) {
        *last_reason = s_last_abn;
    }
}

void app_bootlog_clear(void)
{
    s_boots = 1;          /* "现在这一次"算第 1 次 */
    s_abn = 0;
    s_last_abn = -1;

    nvs_handle_t h;
    if (nvs_open(BOOTLOG_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, "boots", s_boots);
    nvs_set_u32(h, "abn", 0);
    nvs_erase_key(h, "last");
    nvs_commit(h);
    nvs_close(h);
}

/* ── 联网/登录事件环形记录 ─────────────────────────────────────────
 * 8 条，整块写 NVS（68 字节）。事件一天也就几条，磨损可以忽略。
 * 时间用 epoch 秒；SNTP 没对上时存 0，打印成 "--"，避免显示 1970。
 */
#define EVT_NS   "evt"
#define EVT_MAX  8

typedef struct {
    int32_t ts;
    uint8_t kind;
    uint8_t code;
    uint8_t rsv[2];
} evt_rec_t;

typedef struct {
    uint16_t cnt;
    uint16_t next;
    evt_rec_t r[EVT_MAX];
} evt_ring_t;

static evt_ring_t s_evt;
static bool s_evt_loaded = false;

static void evt_load(void)
{
    if (s_evt_loaded) {
        return;
    }
    s_evt_loaded = true;
    memset(&s_evt, 0, sizeof(s_evt));
    nvs_handle_t h;
    if (nvs_open(EVT_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_evt);
        if (nvs_get_blob(h, "ring", &s_evt, &n) != ESP_OK || n != sizeof(s_evt)) {
            memset(&s_evt, 0, sizeof(s_evt));
        }
        nvs_close(h);
    }
}

const char *app_evt_name(uint8_t kind)
{
    switch (kind) {
    case APP_EVT_ONLINE:     return "在线";
    case APP_EVT_LOGIN_OK:   return "登录成功";
    case APP_EVT_LOGIN_FAIL: return "登录失败";
    case APP_EVT_DROP:       return "掉线";
    case APP_EVT_NET_ON:     return "开网";
    case APP_EVT_NET_OFF:    return "关网";
    default:                 return "?";
    }
}

void app_evt_add(uint8_t kind, uint8_t code)
{
    lock();
    evt_load();
    time_t now = time(NULL);
    evt_rec_t *e = &s_evt.r[s_evt.next % EVT_MAX];
    e->ts = (now >= 1600000000L) ? (int32_t) now : 0;
    e->kind = kind;
    e->code = code;
    s_evt.next = (uint16_t) ((s_evt.next + 1) % EVT_MAX);
    if (s_evt.cnt < 0xFFFF) {
        s_evt.cnt++;
    }
    nvs_handle_t h;
    if (nvs_open(EVT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "ring", &s_evt, sizeof(s_evt));
        nvs_commit(h);
        nvs_close(h);
    }
    unlock();
}

int app_evt_dump(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    lock();
    evt_load();
    out[0] = '\0';
    size_t used = 0;
    int n = s_evt.cnt < EVT_MAX ? s_evt.cnt : EVT_MAX;
    int printed = 0;
    /* 从最旧的开始打：next 指向下一条要写的位置，往前推 n 条就是最旧 */
    for (int i = 0; i < n; i++) {
        int idx = (s_evt.next + EVT_MAX - n + i) % EVT_MAX;
        evt_rec_t *e = &s_evt.r[idx];
        if (e->kind == 0 && e->ts == 0 && e->code == 0) {
            continue;   /* 空槽 */
        }
        char tb[24] = "--";
        if (e->ts > 0) {
            time_t t = (time_t) e->ts;
            struct tm tmv;
            localtime_r(&t, &tmv);
            snprintf(tb, sizeof(tb), "%02d-%02d %02d:%02d:%02d",
                     tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        }
        int w = snprintf(out + used, cap - used,
                         "{\"t\":\"%s\",\"k\":\"%s\",\"c\":%u}\n",
                         tb, app_evt_name(e->kind), (unsigned) e->code);
        if (w <= 0 || (size_t) w >= cap - used) {
            break;
        }
        used += (size_t) w;
        printed++;
    }
    unlock();
    return printed;
}

void app_evt_clear(void)
{
    lock();
    memset(&s_evt, 0, sizeof(s_evt));
    s_evt_loaded = true;
    nvs_handle_t h;
    if (nvs_open(EVT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "ring");
        nvs_commit(h);
        nvs_close(h);
    }
    unlock();
}
