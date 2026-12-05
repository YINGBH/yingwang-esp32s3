#include "stats.h"

#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "stats";

#define STATS_DAYS   7
#define NVS_NS       "stats"
#define NVS_KEY      "days"

static stats_day_t s_days[STATS_DAYS];
static bool s_loaded = false;

/* s_days 会被主任务(bump)、esp_timer 定时落盘、usbcli 读取并发访问，加锁防撕裂 */
static SemaphoreHandle_t s_day_lock = NULL;
static StaticSemaphore_t s_day_lock_buf;
static portMUX_TYPE s_day_init_mux = portMUX_INITIALIZER_UNLOCKED;
static void day_lock(void)
{
    portENTER_CRITICAL(&s_day_init_mux);
    if (s_day_lock == NULL) {
        s_day_lock = xSemaphoreCreateMutexStatic(&s_day_lock_buf);
    }
    portEXIT_CRITICAL(&s_day_init_mux);
    if (s_day_lock) {
        xSemaphoreTake(s_day_lock, portMAX_DELAY);
    }
}
static void day_unlock(void)
{
    if (s_day_lock) {
        xSemaphoreGive(s_day_lock);
    }
}
/* 时间还没对时（today_key()==0）时，事件先挂在这里，
   等系统时间有效后第一次调用时补记进去。
   不这么做的话，DNS 坏掉时 NTP 拿不到时间，
   一天的登录成功全被静默丢掉（实测统计一直是 0）。*/
static uint16_t s_pending[3] = { 0, 0, 0 };
static esp_timer_handle_t s_flush_tmo = NULL;   /* 改完 5 秒再落盘，避免频繁写 NVS */

/* 今天的日期（YYYYMMDD）。时间没对上也给个 0，那种情况下不记 */
static uint32_t today_key(void)
{
    time_t now = time(NULL);
    if (now < 1600000000) {          /* 2020 年之前说明还没对时 */
        return 0;
    }
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    return (uint32_t) ((tm_now.tm_year + 1900) * 10000
                       + (tm_now.tm_mon + 1) * 100
                       + tm_now.tm_mday);
}

static void save(void);
static stats_day_t *slot_for_today(void);   /* 前置声明：下面的补记要用 */

/* NVS 有写入寿命：改完等 5 秒再写，连续变化只写一次；断电最多丢 5 秒 */
static void schedule_save(void)
{
    if (s_flush_tmo) {
        esp_timer_stop(s_flush_tmo);
        esp_timer_start_once(s_flush_tmo, 5LL * 1000 * 1000);
    } else {
        save();
    }
}

/* 把挂起的事件搬进指定那天的槽位，返回是否真的搬了 */
static bool flush_pending_into(stats_day_t *d)
{
    if (d == NULL) {
        return false;
    }
    bool moved = false;
    for (int k = 0; k < 3; k++) {
        if (s_pending[k] == 0) {
            continue;
        }
        uint16_t *q = (k == 0) ? &d->ok : (k == 1 ? &d->fail : &d->drop);
        uint32_t sum = (uint32_t) *q + s_pending[k];
        *q = (sum > 0xFFFF) ? 0xFFFF : (uint16_t) sum;
        s_pending[k] = 0;
        moved = true;
    }
    return moved;
}

/* 读路径也补记一次。
   原来只有"下一次 bump"才会把挂起的搬进今天，若当天再没有别的认证事件，
   GET 里的 today_ok 会一直显示 0（实测见过：日志登录成功，页面还是 0）。
   现在只要有人读统计，就先把挂起的落账。 */
static void flush_pending_if_any(void)
{
    if (!s_loaded) {
        return;
    }
    if (s_pending[0] == 0 && s_pending[1] == 0 && s_pending[2] == 0) {
        return;                 /* 没有挂起就不碰槽位，避免凭空建一天的空记录 */
    }
    day_lock();
    stats_day_t *d = slot_for_today();
    bool moved = flush_pending_into(d);
    day_unlock();
    if (moved) {
        ESP_LOGI(TAG, "补记挂起的统计（对时前发生的认证事件）");
        schedule_save();
    }
}

static void flush_cb(void *arg)
{
    (void) arg;
    save();
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    day_lock();
    nvs_set_blob(h, NVS_KEY, s_days, sizeof(s_days));
    day_unlock();
    nvs_commit(h);
    nvs_close(h);
}

void stats_init(void)
{
    if (s_flush_tmo == NULL) {
        const esp_timer_create_args_t args = {
            .callback = flush_cb,
            .name = "stats_flush",
        };
        esp_timer_create(&args, &s_flush_tmo);
    }
    memset(s_days, 0, sizeof(s_days));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_days);
        if (nvs_get_blob(h, NVS_KEY, s_days, &len) != ESP_OK || len != sizeof(s_days)) {
            memset(s_days, 0, sizeof(s_days));
        }
        nvs_close(h);
    }
    s_loaded = true;

    uint16_t ok, fail, drop;
    stats_today(&ok, &fail, &drop);
    ESP_LOGI(TAG, "今日认证：成功 %u 失败 %u 掉线 %u", ok, fail, drop);
}

/* 找今天那条；没有就占一个空槽，满了就覆盖最旧的一条 */
static stats_day_t *slot_for_today(void)
{
    uint32_t today = today_key();
    if (today == 0) {
        return NULL;
    }
    int oldest = 0;
    for (int i = 0; i < STATS_DAYS; i++) {
        if (s_days[i].day == today) {
            return &s_days[i];
        }
        if (s_days[i].day < s_days[oldest].day) {
            oldest = i;
        }
    }
    memset(&s_days[oldest], 0, sizeof(s_days[oldest]));
    s_days[oldest].day = today;
    return &s_days[oldest];
}

static void bump(int which)
{
    if (!s_loaded) {
        return;
    }
    day_lock();
    stats_day_t *d = slot_for_today();
    if (d == NULL) {
        /* 时间无效：先挂起，等对时后补记 */
        if (s_pending[which] < 0xFFFE) {
            s_pending[which]++;
        }
        day_unlock();
        return;
    }
    flush_pending_into(d);
    uint16_t *p = (which == 0) ? &d->ok : (which == 1 ? &d->fail : &d->drop);
    if (*p < 0xFFFF) {
        (*p)++;
    }
    day_unlock();
    schedule_save();
}

void stats_note_ok(void)   { bump(0); }
void stats_note_fail(void) { bump(1); }
void stats_note_drop(void) { bump(2); }

void stats_today(uint16_t *ok, uint16_t *fail, uint16_t *drop)
{
    flush_pending_if_any();        /* 读之前先把挂起的落账 */
    uint32_t today = today_key();
    /* 读侧也要持锁：bump()/补记在别的任务里改 ok/fail/drop，
       不加锁可能读到跨零点切换时的半新半旧快照。 */
    day_lock();
    stats_day_t *d = NULL;
    for (int i = 0; i < STATS_DAYS; i++) {
        if (today != 0 && s_days[i].day == today) {
            d = &s_days[i];
            break;
        }
    }
    uint16_t o = d ? d->ok : 0;
    uint16_t f = d ? d->fail : 0;
    uint16_t dr = d ? d->drop : 0;
    day_unlock();
    if (ok)   *ok = o;
    if (fail) *fail = f;
    if (drop) *drop = dr;
}

void stats_week(uint32_t *ok, uint32_t *fail, uint32_t *drop)
{
    flush_pending_if_any();        /* 周合计也别漏掉挂起的那一次 */
    uint32_t o = 0, f = 0, dr = 0;
    day_lock();
    for (int i = 0; i < STATS_DAYS; i++) {
        o += s_days[i].ok;
        f += s_days[i].fail;
        dr += s_days[i].drop;
    }
    day_unlock();
    if (ok)   *ok = o;
    if (fail) *fail = f;
    if (drop) *drop = dr;
}

/* 导出 7 天记录：按 day 升序，跳过空槽 */
int stats_history(stats_day_t *out, int max)
{
    if (!s_loaded) {
        stats_init();
    }
    if (out == NULL || max <= 0) {
        return 0;
    }
    int n = 0;
    day_lock();      /* 整段持锁：拷出去的每行都是完整快照，不会拷到写一半的记录 */
    /* 简单插入排序：7 条数据，不值得上 qsort。
       max 可能小于 STATS_DAYS（网页只显示几天）：n 已满时若新记录更旧直接跳过，
       否则会写到 out[max] 越界。 */
    for (int i = 0; i < STATS_DAYS; i++) {
        if (s_days[i].day == 0) {
            continue;
        }
        if (n == max && out[max - 1].day >= s_days[i].day) {
            continue;              /* 已满且新记录不比最旧的更新：丢弃 */
        }
        int lim = (n < max) ? n : max - 1;   /* 已满时最多移动 max-1 个，丢弃最旧 */
        int j = lim - 1;
        while (j >= 0 && out[j].day > s_days[i].day) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = s_days[i];
        if (n < max) {
            n++;
        }
    }
    day_unlock();
    return n;
}
