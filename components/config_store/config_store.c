#include "config_store.h"

#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "config";

#define NVS_NAMESPACE "appcfg"
#define NVS_KEY       "settings"
#define CFG_MAGIC     0x554E4943   /* "UNIC" */

/* 双缓冲：config_store_get() 会被 main/ui 任务不加锁直接读，
   而 save() 来自网页/串口/每日一言任务。单缓冲时读侧可能读到
   "写了一半"的结构（字符串被覆盖到一半）。改成双缓冲 + 指针原子切换：
   写侧只改另一块，改完再切指针，读侧要么拿到旧配置要么新配置，绝不撕裂。
   （多占约 2KB 静态 RAM，换来无锁读一致性，值得） */
static app_settings_t s_buf[2];
static app_settings_t *volatile s_cfg_p = &s_buf[0];
#define s_cfg (*s_cfg_p)
static app_settings_t s_defaults;   /* 编译期默认值，给旧 blob 补新字段用 */
static uint32_t s_generation = 0;
static bool s_inited = false;
static bool s_from_nvs = false;
static SemaphoreHandle_t s_lock = NULL;   /* 网页线程和主线程都会访问 */

/* 所有定长字符串字段保证 NUL 结尾。save 前和从 NVS/默认值加载后都要调用：
   save 防网页传来无结尾串（BUG-25），load 防旧固件 blob 里全满无结尾串
   被 config_esl_text() 等访问器当作完整 C 串读越界。 */
static void ensure_strings_nul(app_settings_t *c)
{
    c->wifi_ssid[CFG_SSID_MAX - 1] = '\0';
    c->wifi_pass[CFG_PASS_MAX - 1] = '\0';
    c->user[CFG_USER_MAX - 1] = '\0';
    c->password[CFG_PASS_MAX - 1] = '\0';
    c->city[CFG_TEXT_MAX - 1] = '\0';
    c->lat[sizeof(c->lat) - 1] = '\0';
    c->lon[sizeof(c->lon) - 1] = '\0';
    c->cal_url[CFG_URL_MAX - 1] = '\0';
    c->portal_base[CFG_URL_MAX - 1] = '\0';
    c->portal_ac_ip[sizeof(c->portal_ac_ip) - 1] = '\0';
    c->portal_ssid[sizeof(c->portal_ssid) - 1] = '\0';
    c->static_ip[sizeof(c->static_ip) - 1] = '\0';
    c->deco_tag[sizeof(c->deco_tag) - 1] = '\0';
    c->esl_text[sizeof(c->esl_text) - 1] = '\0';
    c->esl_text_long[sizeof(c->esl_text_long) - 1] = '\0';
    c->stock_code[sizeof(c->stock_code) - 1] = '\0';
}

static void cfg_lock(void)
{
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void cfg_unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (src == NULL) src = "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

esp_err_t config_store_init(const app_settings_t *defaults)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        /* BUG-30：创建失败必须显式暴露，否则静默退化成无锁访问。
           main 忽略本函数返回值，所以这里只告警并继续（保留可用性），
           不 early-return，避免配置没加载、设备连不上 WiFi。 */
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "互斥锁创建失败，配置访问退化为无锁");
        }
    }
    memset(&s_cfg, 0, sizeof(s_cfg));

    if (defaults != NULL) {
        s_cfg = *defaults;
        s_cfg.magic = CFG_MAGIC;
    }
    ensure_strings_nul(&s_cfg);   /* 默认值兜底 */
    s_defaults = s_cfg;   /* 记住默认值：旧 blob 缺的字段用它补 */

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS 里没有配置，使用编译期默认值");
        s_inited = true;
        return ESP_OK;
    }

    app_settings_t stored;
    memset(&stored, 0, sizeof(stored));

    /* 先查实际长度，再按“前缀兼容”读取：
       旧固件(小 blob) 升级时新增字段读 0；
       新固件写入后降级/回滚(大 blob) 时，nvs_get_blob 会因缓冲区不够返回
       INVALID_LENGTH，原逻辑会整块丢弃而丢配置。这里按实际长度读进临时缓冲，
       只拷贝当前结构体能容纳的前缀（字段约定只允许追加）。 */
    size_t real_len = 0;
    if (nvs_get_blob(h, NVS_KEY, NULL, &real_len) != ESP_OK || real_len < sizeof(uint32_t)) {
        nvs_close(h);
        ESP_LOGI(TAG, "NVS 里没有有效配置，使用编译期默认值");
        s_inited = true;
        return ESP_OK;
    }
    uint8_t *tmp = (uint8_t *) malloc(real_len);
    if (tmp == NULL) {
        nvs_close(h);
        ESP_LOGW(TAG, "配置读取临时缓冲分配失败，使用默认值");
        s_inited = true;
        return ESP_OK;
    }
    size_t len = real_len;
    err = nvs_get_blob(h, NVS_KEY, tmp, &len);
    if (err == ESP_OK) {
        size_t cpy = len < sizeof(stored) ? len : sizeof(stored);
        memcpy(&stored, tmp, cpy);
    }
    free(tmp);
    nvs_close(h);

    /* magic 在结构体开头：校验不过就整块丢弃，用编译期默认值。
       默认值里已经包含 WiFi / 密码 / 静态 IP，重置后依然能正常联网。 */
    if (err == ESP_OK && len >= sizeof(uint32_t) && stored.magic == CFG_MAGIC) {
        s_cfg = stored;
        ensure_strings_nul(&s_cfg);   /* 旧 blob 可能全满无结尾串，读后兜底 */
        /* 旧固件存的 blob 没有门户三项，读出来是空串：用编译期默认值补上，
           这样升级固件不会把已经填好的门户地址变空 */
        if (s_cfg.portal_base[0] == '\0') {
            copy_str(s_cfg.portal_base, sizeof(s_cfg.portal_base), s_defaults.portal_base);
        }
        if (s_cfg.portal_ac_ip[0] == '\0') {
            copy_str(s_cfg.portal_ac_ip, sizeof(s_cfg.portal_ac_ip), s_defaults.portal_ac_ip);
        }
        if (s_cfg.portal_ssid[0] == '\0') {
            copy_str(s_cfg.portal_ssid, sizeof(s_cfg.portal_ssid), s_defaults.portal_ssid);
        }
        s_from_nvs = true;
        /* SSID 不进日志：日志会被诊断页、截图和 issue 带出去，SSID 里常带人名 */
        ESP_LOGI(TAG, "已从 NVS 加载配置（WiFi: %.3s***，静态IP: %s）",
                 s_cfg.wifi_ssid, s_cfg.static_ip[0] ? s_cfg.static_ip : "(DHCP)");
    } else {
        ESP_LOGI(TAG, "NVS 里没有有效配置，使用编译期默认值");
    }

    s_inited = true;
    return ESP_OK;
}

/* 价签元素开关的生效值（见头文件注释） */
uint8_t config_esl_opts(const app_settings_t *c)
{
    if (c == NULL) {
        return 0x0F;
    }
    if (c->esl_opts_valid) {
        return (uint8_t) (c->esl_opts & 0x0F);
    }
    return c->esl_opts ? (uint8_t) (c->esl_opts & 0x0F) : 0x0F;
}

/* 夜间极简省电：老配置（valid=0）按开启处理，避免升级后功能"消失" */
uint8_t config_night_lite(const app_settings_t *c)
{
    if (c == NULL) {
        return 1;
    }
    if (c->night_lite_valid) {
        return c->night_lite ? 1 : 0;
    }
    return 1;
}

/* 每日一言：老配置（valid=0）按开启处理 */
uint8_t config_daily_hito(const app_settings_t *c)
{
    if (c == NULL) {
        return 1;
    }
    if (c->daily_hito_valid) {
        return c->daily_hito ? 1 : 0;
    }
    return 1;
}

/* 价签自定义文字：新配置用长字段，老配置回退到 esl_text */
const char *config_esl_text(const app_settings_t *c)
{
    static const char empty[] = "";
    if (c == NULL) {
        return empty;
    }
    if (c->esl_text_long_valid) {
        return c->esl_text_long;
    }
    return c->esl_text;
}

const app_settings_t *config_store_get(void)
{
    app_settings_t *p = s_cfg_p;
    __sync_synchronize();       /* 读到指针后再读字段，确保看到的是完整一份 */
    return (const app_settings_t *) p;
}

void config_store_snapshot(app_settings_t *out)
{
    if (out == NULL) return;
    cfg_lock();
    *out = s_cfg;
    cfg_unlock();
}

esp_err_t config_store_save(const app_settings_t *s)
{
    if (s == NULL) return ESP_ERR_INVALID_ARG;

    app_settings_t tmp = *s;
    tmp.magic = CFG_MAGIC;
    ensure_strings_nul(&tmp);   /* 长度兜底：字符串字段保证以 0 结尾 */

    if (tmp.brightness > 100) tmp.brightness = 100;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS 打开失败: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(h, NVS_KEY, &tmp, sizeof(tmp));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err == ESP_OK) {
        cfg_lock();
        /* 写到"另一块"，再原子切换指针；读侧永远看到完整结构 */
        app_settings_t *dst = (s_cfg_p == &s_buf[0]) ? &s_buf[1] : &s_buf[0];
        *dst = tmp;
        __sync_synchronize();
        s_cfg_p = dst;
        s_generation++;
        cfg_unlock();
        ESP_LOGI(TAG, "配置已保存（第 %u 次修改）", (unsigned) s_generation);
    } else {
        ESP_LOGE(TAG, "配置保存失败: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t config_store_reset(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_erase_key(h, NVS_KEY);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        /* BUG-29：commit 失败要如实返回，不能报假成功；
           generation 自增也要加锁，避免和 config_store_save 并发丢计数 */
        esp_err_t cerr = nvs_commit(h);
        if (cerr != ESP_OK) {
            ESP_LOGE(TAG, "配置清除提交失败: %s", esp_err_to_name(cerr));
            err = cerr;
        } else {
            err = ESP_OK;
            cfg_lock();
            s_generation++;
            cfg_unlock();
            ESP_LOGW(TAG, "配置已清除，重启后回到编译期默认值");
        }
    }
    nvs_close(h);
    return err;
}

bool config_store_from_nvs(void)
{
    return s_from_nvs;
}

uint32_t config_store_generation(void)
{
    return s_generation;
}

void config_store_mask(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) return;
    if (in == NULL) {
        out[0] = '\0';
        return;
    }

    size_t n = strlen(in);
    if (n <= 2) {
        copy_str(out, cap, "**");
        return;
    }

    if (cap < 6) {
        copy_str(out, cap, "***");
        return;
    }

    /* BUG-25：先算出末字符位置，再把 1..pos-1 全部填 '*'。
       原循环条件 i+3<cap 在「长输入 + 小缓冲」时会提前停，
       留下的字节没被初始化，日志/网页会带出栈上的旧数据。 */
    size_t pos = n - 1;
    if (pos + 2 > cap) pos = cap - 2;   /* n>=3、cap>=6，故 pos>=2 且 pos+1<cap */
    out[0] = in[0];
    for (size_t i = 1; i < pos; i++) {
        out[i] = '*';
    }
    out[pos] = in[n - 1];
    out[pos + 1] = '\0';
}