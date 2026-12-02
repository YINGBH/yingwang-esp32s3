#include "netstats.h"

#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "time_weather.h"   /* time_weather_tls_lock：HTTPS 握手要和天气/日历串行 */

static const char *TAG = "netstats";

/* 仓库里的汇总文件（板子只读） */
/* raw.githubusercontent.com 在校园网/部分国内网络直接被墙（连接都建不起来，
   日志里是 ESP_ERR_HTTP_CONNECT），统计页因此长期显示破折号。
   jsDelivr 走的是 CDN，和在线日历同一个源，实测可达；raw 留作兜底。
   代价是 jsDelivr 对 @main 有缓存（小时级），排行榜数字可能滞后一点，
   比"永远拉不到"好。 */
#define NETSTATS_URL  "https://cdn.jsdelivr.net/gh/YINGBH/yingwang-esp32s3@main/stats/latest.json"
#define NETSTATS_URL2 "https://raw.githubusercontent.com/YINGBH/yingwang-esp32s3/main/stats/latest.json"

#define BUCKETS 99

static int s_buckets[BUCKETS];
static int s_users = 0;
static bool s_ok = false;
/* 刷新在 usbcli 任务、读取在 main/显示任务，必须加锁防撕裂（BUG-54）。
   这里只有几个 int，用临界区即可，不必分配互斥量。 */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    char buf[4096];
    int len;
} resp_t;

static esp_err_t http_event(esp_http_client_event_t *e)
{
    resp_t *r = (resp_t *) e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && e->data_len > 0 && r) {
        int room = (int) sizeof(r->buf) - 1 - r->len;
        int n = e->data_len < room ? e->data_len : room;
        if (n > 0) {
            memcpy(r->buf + r->len, e->data, n);
            r->len += n;
            r->buf[r->len] = '\0';
        }
    }
    return ESP_OK;
}

static bool fetch(const char *url, resp_t *r)
{
    r->len = 0;
    r->buf[0] = '\0';
    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_event,
        .user_data = r,
        .timeout_ms = 12000,
        .keep_alive_enable = false,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* HTTPS 必须挂 CA，否则握手失败（BUG-17） */
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        return false;
    }
    /* HTTPS 握手峰值要 30KB 连续内部 RAM；天气/日历都走全局 TLS 串行锁，
       这里也必须走，否则并发握手会 EAGAIN/OOM。 */
    bool https = (strncmp(url, "https://", 8) == 0);
    if (https) {
        time_weather_tls_lock();
    }
    esp_err_t err = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    if (https) {
        time_weather_tls_unlock();
    }
    esp_http_client_cleanup(c);
    if (err != ESP_OK || status != 200 || r->len == 0) {
        ESP_LOGW(TAG, "拉取失败 %s: %s (HTTP %d, %d 字节)", url,
                 esp_err_to_name(err), status, r->len);
        return false;
    }
    return true;
}

esp_err_t netstats_refresh(void)
{
    static resp_t resp;                 /* 4KB 放静态区，别占任务栈 */
    if (!fetch(NETSTATS_URL, &resp) && !fetch(NETSTATS_URL2, &resp)) {
        portENTER_CRITICAL(&s_lock);
        s_ok = false;
        portEXIT_CRITICAL(&s_lock);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(resp.buf);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON 解析失败");
        portENTER_CRITICAL(&s_lock);
        s_ok = false;
        portEXIT_CRITICAL(&s_lock);
        return ESP_FAIL;
    }

    int users = 0;
    int buckets[BUCKETS] = { 0 };
    bool good = false;

    cJSON *ju = cJSON_GetObjectItem(root, "users");
    cJSON *jb = cJSON_GetObjectItem(root, "buckets");
    if (cJSON_IsNumber(ju) && cJSON_IsArray(jb) &&
        cJSON_GetArraySize(jb) == BUCKETS) {
        users = ju->valueint;
        for (int i = 0; i < BUCKETS; i++) {
            cJSON *it = cJSON_GetArrayItem(jb, i);
            buckets[i] = cJSON_IsNumber(it) ? it->valueint : 0;
        }
        /* users==0 是合法状态（仓库刚建 / 还没人上报），
           不能因为「0 个用户」就判定拉取失败。 */
        good = true;
    }
    cJSON_Delete(root);

    if (!good) {
        ESP_LOGW(TAG, "数据不完整（users=%d）", users);
        portENTER_CRITICAL(&s_lock);
        s_ok = false;
        portEXIT_CRITICAL(&s_lock);
        return ESP_FAIL;
    }

    portENTER_CRITICAL(&s_lock);
    memcpy(s_buckets, buckets, sizeof(s_buckets));
    s_users = users;
    s_ok = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "联网统计：%d 人上报", users);
    return ESP_OK;
}

bool netstats_ok(void)
{
    portENTER_CRITICAL(&s_lock);
    bool ok = s_ok && s_users > 0;
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

int netstats_users(void)
{
    portENTER_CRITICAL(&s_lock);
    int users = s_ok ? s_users : 0;
    portEXIT_CRITICAL(&s_lock);
    return users;
}

int netstats_percentile(int score)
{
    /* 入参是“分数”（main.c 的 stats_percentile() 返回值，1..99），不是百分位；
       本函数一次性把分数映射成“超过全国多少百分比”，不存在二次查分桶（BUG-56）。
       注意：调用方那个函数虽名为 percentile，实际算的是分数。 */
    portENTER_CRITICAL(&s_lock);
    if (!s_ok || s_users <= 0) {
        portEXIT_CRITICAL(&s_lock);
        return -1;
    }
    if (score < 1) {
        score = 1;
    }
    if (score > BUCKETS) {
        score = BUCKETS;
    }
    /* 分数 <= 我 的人数。用 int64 避免人数很大时 lower*100 溢出（BUG-55） */
    int64_t lower = 0;
    for (int i = 0; i < score; i++) {
        lower += s_buckets[i];
    }
    int pct = (int) (lower * 100 / s_users);
    portEXIT_CRITICAL(&s_lock);
    if (pct < 1) {
        pct = 1;
    }
    if (pct > 99) {
        pct = 99;
    }
    return pct;
}
