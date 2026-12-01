#include "stats.h"

#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "stats";

#define STATS_DAYS   7
#define NVS_NS       "stats"
#define NVS_KEY      "days"

static stats_day_t s_days[STATS_DAYS];
/* s_days/s_pending 被主循环(登录事件)、USB/网页任务(GET)、esp_timer(落盘)
   三处并发访问。用临界区保护，save() 在临界区内拷快照、锁外写 NVS。 */
static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_loaded = false;
/* 时间还没对时（today_key()==0）时，事件先挂在这里，
   等系统时间有效后第一次调用时补记进去。
   不这么做的话，DNS 坏掉时 NTP 拿不到时间，
   一天的登录成功全被静默丢掉（实测统计一直是 0）。*/
static uint16_t s_pending[3] = { 0, 0, 0 };
static esp_timer_handle_t s_flush_tmo = NULL;   /* 改完 5 秒再落盘，避免频繁写 NVS */

/* 今天的日期（YYYYMMDD）。时间没对上也给个 0，那种情况下不记。
   用 gmtime_r(now+8h) 手动算 UTC+8：本函数在 portENTER_CRITICAL 临界区内
   也会被调用（bump/flush），若用 localtime_r 会触发 tzset→getenv→环境锁
   初始化，在关中断时 abort（实测开机崩溃）。gmtime_r 不碰环境锁，安全。 */
static uint32_t today_key(void)
{
    time_t now = time(NULL);
    if (now < 1600000000) {          /* 2020 年之前说明还没对时 */
        return 0;
    }
    time_t local_t = now + 8 * 3600;
    struct tm tm_now;
    gmtime_r(&local_t, &tm_now);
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

/* 读路径也补记一次。返回是否真的搬了——纯内存操作，可在临界区内调用。
   注意：绝不能在这里打日志/启动 esp_timer（会在关中断的临界区内拿锁死锁），
   重操作由调用方在 portEXIT_CRITICAL 之后做。 */
static bool flush_pending_if_any(void)
{
    if (!s_loaded) {
        return false;
    }
    if (s_pending[0] == 0 && s_pending[1] == 0 && s_pending[2] == 0) {
        return false;               /* 没有挂起就不碰槽位 */
    }
    stats_day_t *d = slot_for_today();
    return flush_pending_into(d);
}

static void flush_cb(void *arg)
{
    (void) arg;
    save();
}

static void save(void)
{
    /* 先在临界区拷快照，再在锁外写 NVS（NVS 内部会阻塞，不能持临界区） */
    stats_day_t snap[STATS_DAYS];
    portENTER_CRITICAL(&s_stats_mux);
    memcpy(snap, s_days, sizeof(snap));
    portEXIT_CRITICAL(&s_stats_mux);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, NVS_KEY, snap, sizeof(snap));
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
    portENTER_CRITICAL(&s_stats_mux);
    stats_day_t *d = slot_for_today();
    if (d == NULL) {
        /* 时间无效：先挂起，等对时后补记 */
        if (s_pending[which] < 0xFFFE) {
            s_pending[which]++;
        }
        portEXIT_CRITICAL(&s_stats_mux);
        return;
    }
    flush_pending_into(d);
    uint16_t *p = (which == 0) ? &d->ok : (which == 1 ? &d->fail : &d->drop);
    if (*p < 0xFFFF) {
        (*p)++;
    }
    portEXIT_CRITICAL(&s_stats_mux);
    schedule_save();
}

void stats_note_ok(void)   { bump(0); }
void stats_note_fail(void) { bump(1); }
void stats_note_drop(void) { bump(2); }

void stats_today(uint16_t *ok, uint16_t *fail, uint16_t *drop)
{
    /* today_key() 内部 localtime_r 会触发 tzset/getenv（拿 newlib 环境锁），
       绝不能在临界区（关中断）里调——否则锁初始化失败直接 abort。
       先算出 today，再进临界区做纯数组访问。 */
    uint32_t today = today_key();
    portENTER_CRITICAL(&s_stats_mux);
    bool moved = flush_pending_if_any();        /* 读之前先把挂起的落账（纯内存） */
    stats_day_t *d = NULL;
    for (int i = 0; i < STATS_DAYS; i++) {
        if (today != 0 && s_days[i].day == today) {
            d = &s_days[i];
            break;
        }
    }
    uint16_t o = d ? d->ok : 0, f = d ? d->fail : 0, dr = d ? d->drop : 0;
    portEXIT_CRITICAL(&s_stats_mux);
    if (moved) {
        ESP_LOGI(TAG, "补记挂起的统计（对时前发生的认证事件）");
        schedule_save();            /* 重操作必须在临界区外 */
    }
    if (ok)   *ok = o;
    if (fail) *fail = f;
    if (drop) *drop = dr;
}

void stats_week(uint32_t *ok, uint32_t *fail, uint32_t *drop)
{
    portENTER_CRITICAL(&s_stats_mux);
    bool moved = flush_pending_if_any();        /* 周合计也别漏掉挂起的那一次 */
    uint32_t o = 0, f = 0, dr = 0;
    for (int i = 0; i < STATS_DAYS; i++) {
        o += s_days[i].ok;
        f += s_days[i].fail;
        dr += s_days[i].drop;
    }
    portEXIT_CRITICAL(&s_stats_mux);
    if (moved) {
        ESP_LOGI(TAG, "补记挂起的统计（对时前发生的认证事件）");
        schedule_save();
    }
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
    portENTER_CRITICAL(&s_stats_mux);
    int n = 0;
    /* 简单插入排序：7 条数据，不值得上 qsort。
       out[] 按 day 升序：out[0] 最旧、out[n-1] 最新。
       max 可能小于 STATS_DAYS（网页只显示几天）：满时应淘汰最旧(out[0])，
       保留最近 max 天。原来误用 out[max-1]（最新）判断，会挤掉最新留最旧。 */
    for (int i = 0; i < STATS_DAYS; i++) {
        if (s_days[i].day == 0) {
            continue;
        }
        if (n == max && out[0].day >= s_days[i].day) {
            continue;              /* 已满且新记录不比最旧的更新：丢弃 */
        }
        if (n == max) {
            /* 淘汰最旧：整体左移一格，腾出 out[max-1] 放新记录 */
            memmove(out, out + 1, (size_t) (max - 1) * sizeof(*out));
            n = max - 1;
        }
        int j = n - 1;
        while (j >= 0 && out[j].day > s_days[i].day) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = s_days[i];
        n++;
    }
    portEXIT_CRITICAL(&s_stats_mux);
    return n;
}
