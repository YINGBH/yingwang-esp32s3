/**
 * 联通校园宽带门户客户端实现
 *
 * 关键点（都是 PC 端踩过坑之后总结出来的）：
 *  - 必须先 open_index，否则服务器不知道账号要授权给谁，会回"用户名或密码错误"
 *  - 密码是 RSA-512 PKCS#1 v1.5，再套两层 base64
 *  - 验证码要先取 ID 再取图片，提交时 verifyHidden 带 ID
 */

#include "esp_attr.h"
#include "portal_client.h"
#include "portal_profiles.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "nvs.h"
#include "esp_timer.h"
#include "esp_random.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "pngle.h"
#include "captcha_infer.h"
#include "pwd_enc.h"

static const char *TAG = "portal";

/* 验证码回调：带屏的板子用来看一眼识别得对不对 */
static portal_captcha_cb_t s_captcha_cb = NULL;
EXT_RAM_BSS_ATTR static uint8_t s_last_png[8192];   /* 最近一次验证码 PNG（测试用） */
static size_t s_last_png_len = 0;
static float s_last_conf[CAPTCHA_CHARS];   /* 最近一次识别的置信度 */
static portMUX_TYPE s_captcha_snap_lock = portMUX_INITIALIZER_UNLOCKED;

/* 提交前要求每一位的置信度都不低于这个值，否则换一张图重取。
   实测（300 张人工标注）：8 个错例的最低位置信度全部 < 0.87，
   正确样本中位数 0.997。门限设 0.90 时保留集准确率 100%，
   代价只是多取约 8% 的图（取图免费，不消耗提交次数）。 */
#define CAPTCHA_CONF_MIN 0.90f
#define CAPTCHA_REROLL_MAX 6
static void *s_captcha_user = NULL;

void portal_set_captcha_callback(portal_captcha_cb_t cb, void *user)
{
    s_captcha_cb = cb;
    s_captcha_user = user;
}

#define PORTAL_BASE      "http://YOUR_PORTAL_IP:8090"
/* 门户登录表单里的固定值（实测配置）：
   AC_IP 取跳转 URL 里的 wlanacip，wlanAcName 留空，ssid 用你连的校园网 SSID */

/* 站点参数运行时从配置读（网页后台 / SET portal_base= 改），
   下面三个宏只是「谁都没设置」时的兜底默认值 */
#define PORTAL_DEF_AC_IP "YOUR_AC_IP"
#define PORTAL_DEF_SSID  "YOUR_CAMPUS_SSID"
#define PORTAL_BASE_MAX  128
#define PORTAL_UA        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) Chrome/131.0.0.0"
#define HTTP_TIMEOUT_MS  4000   /* 原 12 秒：4 个站点最坏 48 秒，屏幕一直卡"检测中" */

#define BODY_CAP         8192   /* 门户首页 >4KB（实测 open_index 4056+字节），4096 会截断并导致
                                   "Incomplete chunked data received" 刷屏；放大到 8KB */
#define LOCATION_CAP     256
#define COOKIE_CAP       384

/* 认证状态的唯一标尺：能正常打开 cn.bing.com 就算已认证，
   被跳到门户/打不开就说明需要认证 */
#define PROBE_URL   "http://cn.bing.com/"
/* 二次确认：门户经常把 cn.bing.com 放白名单（给系统联网检测用），
   只看 Bing 会误判"已认证"。再探一个不会进白名单的国内站点。 */
#define PROBE_URL2  "http://www.nmc.cn/"
/* 这两个是"必然会被 AC 拦截"的地址：只要没认证，AC 会回 302 跳到门户 */
#define PROBE_URL3  "http://connectivitycheck.platform.hicloud.com/generate_204"
#define PROBE_URL4  "http://www.msftconnecttest.com/connecttest.txt"
/* 多目标探测：校园网经常单独拦某个域名，任意一个通就算在线 */
#define PROBE_URL5  "http://www.baidu.com/"
#define PROBE_URL6  "http://www.qq.com/"

static portal_wlan_t s_wlan;
static char s_my_ip[16];           /* main 联网后告诉我们当前 IP */

/* 运行时站点参数：由 main / 串口 SET 通过 portal_set_site() 写入。
   空串表示这一项用编译期默认值，这样旧配置和没配置过的板子行为不变。 */
static char s_base[PORTAL_BASE_MAX];
static char s_site_ac_ip[48];
static char s_site_ssid[48];

const char *portal_base_url(void)
{
    return (s_base[0] != '\0') ? s_base : PORTAL_BASE;
}

static const char *site_ac_ip(void)
{
    return (s_site_ac_ip[0] != '\0') ? s_site_ac_ip : PORTAL_DEF_AC_IP;
}

static const char *site_ssid(void)
{
    return (s_site_ssid[0] != '\0') ? s_site_ssid : PORTAL_DEF_SSID;
}

static void portal_defaults(void);   /* 定义在后面 */

void portal_set_site(const char *base, const char *ac_ip, const char *ssid)
{
    if (base != NULL) {
        strlcpy(s_base, base, sizeof(s_base));
    }
    if (ac_ip != NULL) {
        strlcpy(s_site_ac_ip, ac_ip, sizeof(s_site_ac_ip));
    }
    if (ssid != NULL) {
        strlcpy(s_site_ssid, ssid, sizeof(s_site_ssid));
    }
    /* 门户参数跟着站点走：清掉旧学校抓到的 AC/IP，下次探测重新拿 */
    if (base != NULL && base[0] != '\0') {
        s_wlan.wlan_ac_ip[0] = '\0';
        s_wlan.wlan_ac_name[0] = '\0';
    }
    ESP_LOGI(TAG, "站点参数: base=%s ac=%s ssid=%s",
             portal_base_url(), site_ac_ip(), site_ssid());
    /* 用新的默认值补一次空的 AC/SSID，免得刚改完地址、探测又没拿到参数时是空字段 */
    portal_defaults();
}

#define PORTAL_NVS_NS  "portal"
#define PORTAL_NVS_KEY "wlan"

static void portal_save_wlan(void)
{
    nvs_handle_t h;
    if (nvs_open(PORTAL_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    /* BUG-10：只 set 不 commit，掉电后参数可能没真正落盘 */
    if (nvs_set_blob(h, PORTAL_NVS_KEY, &s_wlan, sizeof(s_wlan)) == ESP_OK) {
        esp_err_t err = nvs_commit(h);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "门户参数提交失败: %s", esp_err_to_name(err));
        }
    }
    nvs_close(h);
}

static void portal_defaults(void)
{
    if (s_wlan.wlan_ac_ip[0] == '\0') {
        strlcpy(s_wlan.wlan_ac_ip, site_ac_ip(), sizeof(s_wlan.wlan_ac_ip));
    }
    if (s_wlan.ssid[0] == '\0') {
        strlcpy(s_wlan.ssid, site_ssid(), sizeof(s_wlan.ssid));
    }
}

static void portal_load_wlan(void)
{
    static bool loaded = false;
    if (loaded) return;
    nvs_handle_t h;
    /* BUG-26：不能在 nvs_open 之前就置 loaded。首次打开失败（NVS 未初始化）
       会永久跳过加载，连编译期默认值都补不上；留到打开成功后再置位，下次还能重试 */
    if (nvs_open(PORTAL_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        portal_defaults();
        return;
    }
    loaded = true;
    portal_wlan_t tmp;
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, PORTAL_NVS_KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        s_wlan = tmp;
        ESP_LOGI(TAG, "载入上次门户参数: user_ip=%s ac_ip=%s",
                 s_wlan.wlan_user_ip, s_wlan.wlan_ac_ip);
    }
    nvs_close(h);
    portal_defaults();

    /* 用户显式配置的站点参数优先于上次抓到的缓存：
       否则换了学校、旧学校缓存里的 ac_ip / ssid 会一直把新配置盖住 */
    if (s_site_ac_ip[0] != '\0') {
        strlcpy(s_wlan.wlan_ac_ip, s_site_ac_ip, sizeof(s_wlan.wlan_ac_ip));
        s_wlan.wlan_ac_name[0] = '\0';
    }
    if (s_site_ssid[0] != '\0') {
        strlcpy(s_wlan.ssid, s_site_ssid, sizeof(s_wlan.ssid));
    }
}

void portal_client_set_my_ip(const char *ip)
{
    snprintf(s_my_ip, sizeof(s_my_ip), "%s", ip ? ip : "");
}
static char s_cookie[COOKIE_CAP];

/* 最后一次登录响应的原文（PORTALHTML 命令导出用） */
EXT_RAM_BSS_ATTR static char s_last_reply[4096];
static size_t s_last_reply_len = 0;

/* ------------------------------------------------------------------ */
/* HTTP 基础                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *body;
    size_t body_cap;
    size_t body_len;
    char   location[LOCATION_CAP];
    bool   truncated;
    int    status;
} http_buf_t;

/* 探测模式：body 够了就主动断开，不把整页拉下来（Bing 首页几十 KB） */
static bool s_abort_when_full = false;

/* 最近一次请求是否因为 DNS 解析失败（getaddrinfo 202）而失败 */
static volatile bool s_dns_failed = false;
static volatile int  s_req_timeout_override = 0;   /* >0 时临时覆盖 http_request 超时(ms)，用于快速探测 */
/* 谁有权用上面那个覆盖值。探测任务是主循环，注销/登录可能在别的任务里并发跑；
   不加归属判断的话，探测把超时压到 1200ms 的瞬间，注销请求也会被压到 1200ms，
   弱网（实测理工大 rssi -80）下必然超时返回 -1。 */
static volatile TaskHandle_t s_req_timeout_owner = NULL;
static volatile bool s_login_busy = false;   /* 登录进行中，测试命令别插队 */

static void store_cookie(const char *raw)
{
    /* 只需要 name=value，忽略 Path/Expires 等属性 */
    const char *semi = strchr(raw, ';');
    size_t n = semi ? (size_t) (semi - raw) : strlen(raw);
    if (n == 0 || n >= COOKIE_CAP || n > 200) {
        return;
    }
    /* 拆出名字（等号左边） */
    const char *eq = memchr(raw, '=', n);
    if (eq == NULL || eq == raw) {
        return;
    }
    size_t name_len = (size_t) (eq - raw);

    /* 同名 cookie 要替换，不能追加。
       门户每次响应都下发新的 JSESSIONID，如果一直追加，
       服务器会取第一个（已失效）的会话，验证码永远对不上。 */
    char *p = s_cookie;
    while (p != NULL && *p != '\0') {
        /* 跳过前导空白 */
        while (*p == ' ') {
            p++;
        }
        if (strncmp(p, raw, name_len) == 0 && p[name_len] == '=') {
            /* 命中同名：把这一段替换掉 */
            char *seg_end = strchr(p, ';');
            size_t tail_len = 0;
            const char *tail = NULL;
            if (seg_end != NULL) {
                tail = seg_end;
                while (*tail == ';' || *tail == ' ') {
                    tail++;
                }
                tail_len = strlen(tail);
            }
            char rest[COOKIE_CAP];
            if (tail != NULL && tail_len > 0) {
                memcpy(rest, tail, tail_len + 1);
            } else {
                rest[0] = '\0';
            }
            size_t prefix = (size_t) (p - s_cookie);
            if (prefix > 0 && s_cookie[prefix - 1] == ' ') {
                prefix--;
            }
            if (prefix > 0 && s_cookie[prefix - 1] == ';') {
                prefix--;
            }
            if (prefix > 0 && s_cookie[prefix - 1] == ' ') {
                prefix--;
            }
            /* BUG-09：只追加首个 ';' 之前的 name=value（共 n 字节）。
               原来用 strlcat(s_cookie, raw, ...) 会把整条 Set-Cookie 连同
               Path=/; HttpOnly 等属性一起写进 Cookie 头，污染会话 ID。
               下面按 n 精确拷贝，和「没有同名 → 追加」分支保持一致。 */
            size_t used = prefix;   /* 截断后的长度 */
            size_t need = used + n + 1 + (used > 0 ? 2 : 0);  /* 2 = "; " */
            if (need > COOKIE_CAP) {
                ESP_LOGW(TAG, "Cookie 更新失败：缓冲区不足");
                return;             /* 保留旧 cookie，别把它截坏 */
            }
            s_cookie[prefix] = '\0';
            if (used > 0) {
                s_cookie[used++] = ';';
                s_cookie[used++] = ' ';
            }
            memcpy(s_cookie + used, raw, n);
            s_cookie[used + n] = '\0';
            if (rest[0] != '\0') {
                strlcat(s_cookie, "; ", COOKIE_CAP);
                strlcat(s_cookie, rest, COOKIE_CAP);
            }
            ESP_LOGI(TAG, "Cookie 更新: %.*s", (int) name_len, raw);
            return;
        }
        /* 找下一个 ; */
        char *next = strchr(p, ';');
        if (next == NULL) {
            break;
        }
        p = next + 1;
    }

    /* 没有同名 → 追加 */
    if (s_cookie[0] != '\0') {
        size_t used = strlen(s_cookie);
        if (used + n + 3 >= COOKIE_CAP) {
            return;
        }
        s_cookie[used]     = ';';
        s_cookie[used + 1] = ' ';
        memcpy(s_cookie + used + 2, raw, n);
        s_cookie[used + 2 + n] = '\0';
    } else {
        memcpy(s_cookie, raw, n);
        s_cookie[n] = '\0';
    }
}

static esp_err_t http_event(esp_http_client_event_t *e)
{
    http_buf_t *b = (http_buf_t *) e->user_data;

    switch (e->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (b && e->header_key && e->header_value) {
            if (strcasecmp(e->header_key, "Location") == 0) {
                strlcpy(b->location, e->header_value, sizeof(b->location));
            } else if (strcasecmp(e->header_key, "Set-Cookie") == 0) {
                store_cookie(e->header_value);
            }
        }
        break;

    case HTTP_EVENT_ON_DATA:
        if (b && b->body && e->data && e->data_len > 0) {
            if (b->body_len + (size_t) e->data_len < b->body_cap) {
                memcpy(b->body + b->body_len, e->data, (size_t) e->data_len);
                b->body_len += (size_t) e->data_len;
                b->body[b->body_len] = '\0';
            } else {
                b->truncated = true;
                b->status = esp_http_client_get_status_code(e->client);
                /* 【关键】不要在这里 return ESP_FAIL。
                   那样会让 esp_http_client 主动断开 TCP，服务端 chunked 响应
                   还没传完就被掐断，于是刷出几十条
                   "Incomplete chunked data received -1" ——这些"错误"全是
                   我们自己制造的，不是 AC 劫持（2026-12-08 复查确认）。
                   现在改为：继续接收、超出缓冲的部分直接丢弃，truncated 已标记，
                   上层依旧能据此判断"够不够用"。多读几 KB 换一个干净的协议结束。 */
                (void) s_abort_when_full;
            }
        }
        break;

    default:
        break;
    }
    return ESP_OK;
}

/**
 * 通用请求。
 *
 * @param no_redirect  true 时不跟随 302（用来抓 Location）
 * @return HTTP 状态码；<0 表示网络错误
 */
static int http_request(const char *url, esp_http_client_method_t method,
                        const char *post_data, size_t post_len,
                        bool no_redirect,
                        char *body, size_t body_cap, size_t *body_len,
                        char *location, size_t location_cap)
{
    http_buf_t ctx = {
        .body      = body,
        .body_cap  = body_cap,
        .body_len  = 0,
        .truncated = false,
    };
    ctx.location[0] = '\0';
    /* 成功路径也必须先把 body 置空：如果响应第一个数据块就超过 body_cap，
       http_event 走 truncated 分支一个字节都不写，body 保持未初始化，
       后面 65 处 strstr(body, ...) 会读到缓冲外的内存。 */
    if (body != NULL && body_cap > 0) {
        body[0] = '\0';
    }

    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = method,
        .event_handler         = http_event,
        .user_data             = &ctx,
        /* 只有"设置者本人"能用短超时；别的任务（注销/登录）一律走默认值，
           否则并发的探测会把它们的超时也压到 1200ms */
        .timeout_ms            = (s_req_timeout_override > 0 &&
                                  s_req_timeout_owner == xTaskGetCurrentTaskHandle())
                                 ? s_req_timeout_override : HTTP_TIMEOUT_MS,
        .disable_auto_redirect = no_redirect,
        .buffer_size           = 1024,
        .buffer_size_tx        = 1024,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        /* BUG-27：提前返回时也要把输出参数初始化，
           否则调用方未初始化的栈缓冲会带出垃圾（越界读隐患） */
        if (body && body_cap > 0) body[0] = '\0';
        if (body_len) *body_len = 0;
        if (location && location_cap > 0) location[0] = '\0';
        return -1;
    }

    esp_http_client_set_header(cli, "User-Agent", PORTAL_UA);
    esp_http_client_set_header(cli, "Accept", "*/*");
    if (s_cookie[0] != '\0') {
        esp_http_client_set_header(cli, "Cookie", s_cookie);
    }
    if (method == HTTP_METHOD_POST) {
        esp_http_client_set_header(cli, "Content-Type",
                                   "application/x-www-form-urlencoded");
        char referer[PORTAL_BASE_MAX + 16];
        const portal_profile_t *pf_ref = portal_profile_current();
        snprintf(referer, sizeof(referer), "%s%s", portal_base_url(),
                 (pf_ref != NULL && pf_ref->index_path != NULL)
                     ? pf_ref->index_path : "/index.wlan");
        esp_http_client_set_header(cli, "Referer", referer);
        esp_http_client_set_post_field(cli, post_data, (int) post_len);
    }

    esp_err_t err = esp_http_client_perform(cli);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(cli)
                                 : (ctx.status > 0 ? ctx.status : -1);
    esp_http_client_cleanup(cli);

    if (body_len) {
        *body_len = ctx.body_len;
    }
    if (location && location_cap > 0) {
        strlcpy(location, ctx.location, location_cap);
    }
    if (ctx.truncated) {
        ESP_LOGW(TAG, "响应被截断（缓冲区 %u 字节）", (unsigned) body_cap);
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* 参数解析                                                           */
/* ------------------------------------------------------------------ */

/**
 * 从 URL 查询串里取参数（大小写不敏感）。
 * 例：param_get(url, "wlanuserip", buf, sizeof buf)
 */
static bool param_get(const char *url, const char *key, char *out, size_t cap)
{
    if (!url || !key || !out || cap == 0) {
        return false;
    }
    /* 小写副本必须能装下整页 HTML：自适应解析时传进来的常常是 200 劫持页
       （实测 5468 字节），原来只给 512 字节，靠后的 wlanuserip/httpBase 会
       根本不在副本里 → 特征命中了、参数却取不到。放到 PSRAM，别占任务栈。 */
    EXT_RAM_BSS_ATTR static char lower_url[BODY_CAP];
    char lower_key[32];
    strlcpy(lower_url, url, sizeof(lower_url));
    strlcpy(lower_key, key, sizeof(lower_key));
    for (char *p = lower_url; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p += 32;
    }
    for (char *p = lower_key; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p += 32;
    }

    const char *hit = strstr(lower_url, lower_key);
    while (hit) {
        /* 必须紧跟在 ? 或 & 之后 */
        if (hit == lower_url || *(hit - 1) == '?' || *(hit - 1) == '&') {
            const char *v = hit + strlen(lower_key);
            if (*v == '=') {
                v++;
                size_t n = 0;
                while (v[n] && v[n] != '&' && n + 1 < cap) {
                    n++;
                }
                /* 关键：值要从**原始 url**里取（保持大小写），
                   小写副本只用来定位键名。以前从小写副本复制，
                   导致 SSID 被提交成小写，验证码校验一直失败。 */
                const char *v_orig = url + (v - lower_url);
                memcpy(out, v_orig, n);
                out[n] = '\0';
                return true;
            }
        }
        hit = strstr(hit + 1, lower_key);
    }
    return false;
}

static void wlan_clear(portal_wlan_t *w)
{
    memset(w, 0, sizeof(*w));
}

static bool wlan_fill_from_url(const char *url, portal_wlan_t *w)
{
    char tmp[48];
    bool any = false;

    if (param_get(url, "wlanacname", tmp, sizeof(tmp))) {
        strlcpy(w->wlan_ac_name, tmp, sizeof(w->wlan_ac_name));
        any = true;
    }
    if (param_get(url, "wlanacip", tmp, sizeof(tmp))) {
        strlcpy(w->wlan_ac_ip, tmp, sizeof(w->wlan_ac_ip));
        any = true;
    }
    if (param_get(url, "wlanuserip", tmp, sizeof(tmp))) {
        strlcpy(w->wlan_user_ip, tmp, sizeof(w->wlan_user_ip));
        any = true;
    }
    if (param_get(url, "ssid", tmp, sizeof(tmp))) {
        strlcpy(w->ssid, tmp, sizeof(w->ssid));
        any = true;
    }
    return any && w->wlan_user_ip[0] != '\0';
}

/* ------------------------------------------------------------------ */
/* 探测                                                               */
/* ------------------------------------------------------------------ */

/* 页面里带 bing 才算真的到了 Bing：门户劫持回来的是自己的登录页，
   不会出现这个字样 */
static bool looks_like_bing(const char *body, size_t len)
{
    if (body == NULL || len < 4) {
        return false;
    }
    for (size_t i = 0; i + 4 <= len; i++) {
        if ((body[i] == 'b' || body[i] == 'B') &&
            (body[i + 1] == 'i' || body[i + 1] == 'I') &&
            (body[i + 2] == 'n' || body[i + 2] == 'N') &&
            (body[i + 3] == 'g' || body[i + 3] == 'G')) {
            return true;
        }
    }
    return false;
}

/* 把跳转地址里的门户参数捞出来（AC 地址可能变，能解析就更新） */
static void take_portal_params(const char *url, portal_wlan_t *out)
{
    /* 门户也可能换域名/换 IP：只要 URL 里带门户特征就认 */
    if (strstr(url, "YOUR_PORTAL_IP") == NULL &&
        strstr(url, "index.wlan") == NULL &&
        strstr(url, "wlanuserip") == NULL &&
        strstr(url, "wlanacip") == NULL &&
        strstr(url, "wlanUserIp") == NULL &&
        strstr(url, "wlanAcIp") == NULL &&
        strstr(url, "httpBase") == NULL) {
        return;
    }
    ESP_LOGI(TAG, "take_params url=%.120s", url ? url : "(null)");
    /* 全自适应：从 AC 劫持 URL 反推 门户 base / AC IP / ssid。
       上面的门户特征校验已保证不会被普通 302 骗；配置项降为兜底。 */
    {
        bool got_base = false;
        const char *p = strstr(url, "://");
        if (p != NULL) {
            const char *h = p + 3;
            const char *q = strchr(h, '/');
            size_t n = q ? (size_t) (q - url) : strlen(url);
            if (n > 10 && n < sizeof(s_base)) {
                memcpy(s_base, url, n);
                s_base[n] = '\0';
                ESP_LOGW(TAG, "自适应门户 base=%s", s_base);
                got_base = true;
            }
        }
        if (!got_base) {
            /* 200 劫持返回的是 HTML：从页面里的 httpBase = "http://..." 取 */
            const char *hb = strstr(url, "httpBase");
            if (hb != NULL) {
                const char *q2 = strstr(hb, "http://");
                if (q2 == NULL) {
                    q2 = strstr(hb, "https://");
                }
                if (q2 != NULL) {
                    const char *e2 = strchr(q2, '"');
                    if (e2 == NULL) {
                        e2 = strchr(q2, '\'');
                    }
                    if (e2 == NULL) {
                        e2 = strchr(q2, ';');
                    }
                    size_t n2 = e2 ? (size_t) (e2 - q2) : strlen(q2);
                    if (n2 > 10 && n2 < sizeof(s_base)) {
                        memcpy(s_base, q2, n2);
                        s_base[n2] = '\0';
                        ESP_LOGW(TAG, "自适应门户 base(HTML)=%s", s_base);
                    }
                }
            }
        }
        char tmp[48];
        if (param_get(url, "ssid", tmp, sizeof(tmp)) && tmp[0] != '\0') {
            strlcpy(s_site_ssid, tmp, sizeof(s_site_ssid));
            ESP_LOGW(TAG, "自适应 ssid=%s", s_site_ssid);
        }
        if (param_get(url, "wlanacip", tmp, sizeof(tmp)) && tmp[0] != '\0') {
            strlcpy(s_site_ac_ip, tmp, sizeof(s_site_ac_ip));
            ESP_LOGW(TAG, "自适应 ac=%s", s_site_ac_ip);
        }
    }
    portal_wlan_t w;
    wlan_clear(&w);
    if (wlan_fill_from_url(url, &w)) {
        s_wlan = w;
        portal_save_wlan();       /* 存起来：下次门户不重定向也能登录 */
        if (out) {
            *out = w;
        }
        ESP_LOGI(TAG, "抓到 AC 参数: ip=%s ac=%s ssid=%s",
                 w.wlan_user_ip, w.wlan_ac_ip, w.ssid);
    } else {
        ESP_LOGW(TAG, "跳转到门户但没解析出参数：%s", url);
        if (out) {
            *out = s_wlan;
        }
    }
}

/* 主动触发门户弹窗：请求一个不在白名单里的地址，
   AC 会回 302 跳到门户登录页；从 Location 里把 AC 参数抓下来。
   实测：只有"没网"的时候门户才会弹，所以必须主动撞一下。 */
static bool trigger_portal_redirect(portal_wlan_t *out)
{
    static const char *urls[] = { "http://223.5.5.5/", "http://1.1.1.1/" };  /* 直连IP触发，不依赖DNS */
    static char body[4096];      /* 200 劫持页需读到 wlanacip/ssid/httpBase，512 太小 */

    for (int i = 0; i < 2; i++) {
        char loc[LOCATION_CAP] = { 0 };
        size_t blen = 0;
        s_abort_when_full = true;
        int st = http_request(urls[i], HTTP_METHOD_GET, NULL, 0,
                              true, body, sizeof(body), &blen, loc, sizeof(loc));
        s_abort_when_full = false;

        if (loc[0] != '\0' && (strstr(loc, "wlan") != NULL ||
                                strstr(loc, "YOUR_PORTAL_IP") != NULL)) {
            ESP_LOGW(TAG, "触发门户跳转成功: %s", loc);
            take_portal_params(loc, out);
            return true;
        }
        if (st >= 200 && st < 300 && blen > 0) {
            /* generate_204 端点回 200 = 被门户劫持（门户把登录页原样返回），
               不是"真能上网"。probe_multi_online() 也按 200 判劫持。
               继续尝试从正文提取门户参数（有些 AC 把参数放在页面里而非 Location）。 */
            ESP_LOGW(TAG, "触发跳转被门户以 HTTP 200 劫持，按门户处理");
            take_portal_params(body, out);
            continue;
        }
        ESP_LOGW(TAG, "触发跳转失败（%s -> %d）", urls[i], st);
    }
    return false;
}

/* Bing 通了不代表真的通：再探第二个站点。
   被跳走/被拦/内容不对 → 认为需要认证，并把跳转里的门户参数抓下来 */
static portal_probe_t verify_online(portal_wlan_t *out)
{
    EXT_RAM_BSS_ATTR static char body2[1024];
    char loc2[LOCATION_CAP];
    size_t blen2 = 0;

    s_abort_when_full = true;
    int st2 = http_request(PROBE_URL2, HTTP_METHOD_GET, NULL, 0,
                           true, body2, sizeof(body2), &blen2,
                           loc2, sizeof(loc2));
    s_abort_when_full = false;

    if (st2 >= 200 && st2 < 300 && blen2 > 0) {
        /* 200 + 空 Location 不一定是在线：门户可能直接把登录页原样
           （HTTP 200，无 302）返回。必须检查正文是不是门户页，否则
           会误判在线、永远不触发登录，表现为"没网但设备说已在线"。 */
        bool portal_page = (strstr(body2, "wlanuserip") != NULL ||
                            strstr(body2, "portalLogin") != NULL ||
                            strstr(body2, "index.wlan") != NULL ||
                            strstr(body2, "wlanacip") != NULL);
        if (portal_page) {
            ESP_LOGW(TAG, "二次探测返回门户登录页（HTTP 200），判定需要认证");
            if (out) {
                *out = s_wlan;
            }
            return PORTAL_NEED_LOGIN;
        }
        if (strstr(loc2, "nmc") != NULL || loc2[0] == '\0') {
            return PORTAL_ONLINE;
        }
        ESP_LOGW(TAG, "二次探测被跳到 %s，按门户处理", loc2);
        take_portal_params(loc2, out);
        return PORTAL_NEED_LOGIN;
    }

    if (st2 >= 300 && st2 < 400) {
        ESP_LOGW(TAG, "二次探测被重定向到 %s，按门户处理", loc2);
        take_portal_params(loc2, out);
        return PORTAL_NEED_LOGIN;
    }

    /* 连不上或者被拦：Bing 是白名单，实际没上网 */
    ESP_LOGW(TAG, "二次探测失败(%d)，判定需要认证", st2);
    if (out) {
        *out = s_wlan;
    }
    return PORTAL_NEED_LOGIN;
}

/* 多目标探测：254/200 且内容不是门户页 → 在线。
   返回 1=在线，0=都要认证/都不通，-1=遇到门户跳转（参数已抓） */
/* 联网探测：串行，端点顺序 华为 → 小米 → 百度 → 腾讯
 *   204 = 在线；200 且含门户特征 / 302 跳门户 = 需要认证
 * 不做并发：每条都要新建 http client，反复分配会让内部堆碎片化
 * （实测最大连续块 38K → 31K），收益不明显。
 */

/* ---------------- 探测专用 Keep-Alive 客户端 ----------------
   复用同一条 TCP 连接，避免每 15 秒新建连接产生 TIME_WAIT。
   socket 占用从 4 个降到 1 个，且不随探测频率增长。 */
static esp_http_client_handle_t s_ka_cli = NULL;
static char s_ka_url[160] = { 0 };
static http_buf_t s_ka_ctx;              /* 单线程使用，静态即可 */

static esp_err_t ka_event(esp_http_client_event_t *e)
{
    http_event(e);                       /* 复用原来的数据收集逻辑 */
    return ESP_OK;
}

static esp_err_t ka_ensure_client(const char *url)
{
    if (s_ka_cli != NULL && strcmp(s_ka_url, url) == 0) {
        return ESP_OK;
    }
    if (s_ka_cli != NULL) {
        esp_http_client_cleanup(s_ka_cli);
        s_ka_cli = NULL;
    }
    esp_http_client_config_t cfg = {
        .url                 = url,
        .method              = HTTP_METHOD_GET,
        .event_handler       = ka_event,
        .user_data           = &s_ka_ctx,
        .timeout_ms          = HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .buffer_size         = 1024,
        .buffer_size_tx      = 1024,
        .keep_alive_enable   = true,     /* 关键：保持连接 */
        .keep_alive_idle     = 40,       /* 空闲 40 秒内不关（探测 15 秒一次，够用） */
        .keep_alive_interval = 10,
        .keep_alive_count    = 3,
    };
    s_ka_cli = esp_http_client_init(&cfg);
    if (s_ka_cli == NULL) {
        return ESP_FAIL;
    }
    strlcpy(s_ka_url, url, sizeof(s_ka_url));
    ESP_LOGI(TAG, "探测连接已建立（Keep-Alive）: %s", url);
    return ESP_OK;
}

/* 用 Keep-Alive 连接探测一个地址：返回 HTTP 状态码，<0 失败 */
static int probe_keepalive(const char *url)
{
    if (ka_ensure_client(url) != ESP_OK) {
        return -1;
    }
    s_ka_ctx.body = NULL;
    s_ka_ctx.body_cap = 0;
    s_ka_ctx.body_len = 0;
    s_ka_ctx.truncated = false;
    s_ka_ctx.location[0] = '\0';

    esp_err_t err = esp_http_client_perform(s_ka_cli);
    if (err != ESP_OK) {
        /* 连接可能已被对端关闭，销毁后下次重建 */
        esp_http_client_cleanup(s_ka_cli);
        s_ka_cli = NULL;
        s_ka_url[0] = '\0';
        return -1;
    }
    return esp_http_client_get_status_code(s_ka_cli);
}

/* 主循环退出时（或长时间不用）释放 */
void portal_keepalive_close(void)
{
    if (s_ka_cli != NULL) {
        esp_http_client_cleanup(s_ka_cli);
        s_ka_cli = NULL;
        s_ka_url[0] = '\0';
    }
}

static int probe_multi_online(portal_wlan_t *out)
{
    static const char *urls[] = {
        "http://connectivitycheck.platform.hicloud.com/generate_204",   /* 华为 */
        "http://connect.rom.miui.com/generate_204",                     /* 小米 */
        "http://www.baidu.com/",                                        /* 兜底 */
        "http://www.qq.com/",                                           /* 兜底 */
    };
    EXT_RAM_BSS_ATTR static char body[1024];
    const int64_t t0 = esp_timer_get_time() / 1000;
    bool got_any_response = false;      /* 是否收到过任何 HTTP 状态码 */

    /* 优先用 Keep-Alive 连接探测第一个站点：
       复用同一条 TCP 连接，不产生 TIME_WAIT。
       这一步覆盖了 90% 以上的正常情况。 */
    {
        int kst = probe_keepalive(urls[0]);
        if (kst == 204) {
            ESP_LOGI(TAG, "%s 通（HTTP 204，Keep-Alive），判定在线（耗时 %lld ms）",
                     urls[0], (long long) (esp_timer_get_time() / 1000 - t0));
            return 1;
        }
        if (kst == 200) {
            /* generate_204 端点正常只回 204。回 200 基本就是被门户劫持了
               （把登录页原样返回）。这里不能判"在线"，否则会永远不去认证；
               交给下面的多站点探测，按内容再判一次。 */
            ESP_LOGW(TAG, "%s 回 200（疑似被劫持），改走多站点探测", urls[0]);
        } else if (kst < 0) {
            /* DNS 没解析成功/连接失败：未认证时很常见（DNS 被拦，getaddrinfo 202）。
               别再逐个域名挨个等 ~20s 超时，直接返回 -2，让上层走"门户 IP 直连"。
               在线时这里会是 204，不会走到这里。 */
            ESP_LOGW(TAG, "Keep-Alive 探测失败（%d），DNS 多半被拦，直接转门户 IP 判断", kst);
            return -2;
        } else {
            ESP_LOGW(TAG, "Keep-Alive 探测返回 %d，改用多站点探测", kst);
        }
    }

    for (int i = 0; i < 4; i++) {
        char loc[LOCATION_CAP] = { 0 };
        size_t blen = 0;
        s_abort_when_full = true;
        int st = http_request(urls[i], HTTP_METHOD_GET, NULL, 0,
                              true, body, sizeof(body), &blen, loc, sizeof(loc));
        s_abort_when_full = false;

        /* 204 = 标准联网检测通过。
           前两个是 generate_204 端点：它们回 200 说明被门户劫持了，
           不能只看状态码就判"在线"。 */
        if (st == 204 || st == 200) {
            bool hijacked = (blen > 0 &&
                             (strstr(body, "wlanuserip") != NULL ||
                              strstr(body, "portalLogin") != NULL));
            if (st == 200 && i < 2) {
                hijacked = true;
            }
            if (hijacked) {
                ESP_LOGW(TAG, "%s 返回门户页，需要认证", urls[i]);
                take_portal_params(urls[i], out);
                return -1;
            }
            ESP_LOGI(TAG, "%s 通（HTTP %d），判定在线（耗时 %lld ms）",
                     urls[i], st, (long long) (esp_timer_get_time() / 1000 - t0));
            return 1;
        }
        /* 302 跳到门户 */
        if (st >= 300 && st < 400 && loc[0] != '\0' &&
            (strstr(loc, "wlan") != NULL || strstr(loc, "YOUR_PORTAL_IP") != NULL)) {
            ESP_LOGW(TAG, "%s 被跳到 %s", urls[i], loc);
            take_portal_params(loc, out);
            return -1;
        }
        if (st >= 0) {
            got_any_response = true;    /* 有响应（哪怕是 4xx/5xx）
                                           说明链路是通的，只是内容不对 */
        }
        ESP_LOGW(TAG, "%s 不通（%d）", urls[i], st);
    }
    /* 一个响应都没拿到 = 链路/路由问题，不是门户。
       返回 -2 让上层报"网络不可达"，而不是傻乎乎去登录 */
    return got_any_response ? 0 : -2;
}


/* 探测站点全部失败时（最常见原因：DNS 解析不了），
   直接用门户 IP 问一次。登录流程本身完全不需要 DNS，
   不能因为 DNS 挂了就永远不认证。 */
static portal_probe_t probe_portal_by_ip(portal_wlan_t *out)
{
    portal_wlan_t fresh;
    memset(&fresh, 0, sizeof(fresh));

    /* 【优先·无 DNS 直连外部 IP 触发门户】未认证时，HTTP 访问任意非白名单 IP
       会被校园网关 302 跳到门户，Location 里带 wlanuserip/wlanacip。
       用 IP 直连（不需 DNS）最快拿到参数，避免先做域名解析 ~20s 超时。
       这是“检测中”时间最长的主要来源，放在最前面。 */
    {
        static const char *ipurls[] = {
            "http://223.5.5.5/", "http://114.114.114.114/",
            "http://1.1.1.1/", "http://connectivitycheck.gstatic.com/generate_204",
        };
        char loc[LOCATION_CAP];
        size_t blen = 0;
        static char pbody[1024];
        for (int i = 0; i < 4; i++) {
            memset(loc, 0, sizeof(loc));
            blen = 0;
            int st = http_request(ipurls[i], HTTP_METHOD_GET, NULL, 0,
                                  true, pbody, sizeof(pbody), &blen, loc, sizeof(loc));
            if (st <= 0) {
                continue;
            }
            if (loc[0] != '\0' && strstr(loc, "wlan") != NULL) {
                take_portal_params(loc, &fresh);
            }
            if (fresh.wlan_user_ip[0] == '\0' && blen > 0 &&
                (strstr(pbody, "wlanuserip") != NULL || strstr(pbody, "index.wlan") != NULL)) {
                take_portal_params(pbody, &fresh);
            }
            if (fresh.wlan_user_ip[0] != '\0') {
                if (out) {
                    *out = fresh;
                }
                ESP_LOGW(TAG, "DNS 不可用，直连外部IP触发门户，解析到 wlanuserip=%s —— 走 IP 登录",
                         fresh.wlan_user_ip);
                return PORTAL_NEED_LOGIN;
            }
        }
    }

    /* DNS 已死时，下面那条"域名触发跳转"必然再白等 4×4 秒（getaddrinfo 202）。
       先用门户 IP 问 open_index（全程不用 DNS）：能拿到登录页就直接判定需要登录。
       实测这一条能把卡"检测中"的时间从 ~36 秒压到 ~12 秒。 */
    {
        portal_load_wlan();
        portal_wlan_t cand = s_wlan;
        if (cand.wlan_ac_ip[0] == '\0') {
            strlcpy(cand.wlan_ac_ip, site_ac_ip(), sizeof(cand.wlan_ac_ip));
        }
        if (cand.ssid[0] == '\0') {
            strlcpy(cand.ssid, site_ssid(), sizeof(cand.ssid));
        }
        if (cand.wlan_user_ip[0] == '\0' && s_my_ip[0] != '\0') {
            strlcpy(cand.wlan_user_ip, s_my_ip, sizeof(cand.wlan_user_ip));
        }
        if (cand.wlan_user_ip[0] != '\0' && portal_open_index(&cand) == 0) {
            if (out) {
                *out = cand;
            }
            ESP_LOGW(TAG, "DNS 不可用，门户 IP open_index=200（跳过域名兜底）—— 判定需要登录");
            return PORTAL_NEED_LOGIN;
        }
    }

    /* 兜底：走域名“触发门户跳转”拿参数（DNS 可用时才快，排在 IP 直连之后） */
    if (trigger_portal_redirect(&fresh) && fresh.wlan_user_ip[0] != '\0') {
        if (out) {
            *out = fresh;
        }
        ESP_LOGW(TAG, "DNS 不可用，但门户 IP 直接可达 —— 判定为需要登录");
        return PORTAL_NEED_LOGIN;
    }

    /* 走到这里说明“触发门户跳转”也失败了——因为它同样用域名，而校园网在
       未认证阶段常把 DNS 封掉（getaddrinfo 202），形成
       “DNS 挂 → 探测/触发失败 → 永不登录” 的死锁。
       但门户登录全程走 IP（不需要 DNS）：用缓存/站点默认的门户参数按 IP
       试一次 open_index，能拿到登录页就判定“需要登录”，交给上层用 IP 登录，
       登录成功后 DNS 自然放开。 */
    portal_load_wlan();
    portal_wlan_t cand = s_wlan;
    if (cand.wlan_ac_ip[0] == '\0') {
        strlcpy(cand.wlan_ac_ip, site_ac_ip(), sizeof(cand.wlan_ac_ip));
    }
    if (cand.ssid[0] == '\0') {
        strlcpy(cand.ssid, site_ssid(), sizeof(cand.ssid));
    }
    if (cand.wlan_user_ip[0] == '\0' && s_my_ip[0] != '\0') {
        strlcpy(cand.wlan_user_ip, s_my_ip, sizeof(cand.wlan_user_ip));
    }
    if (cand.wlan_user_ip[0] != '\0' && portal_open_index(&cand) == 0) {
        if (out) {
            *out = cand;
        }
        ESP_LOGW(TAG, "DNS 不可用，但门户 IP open_index=200 —— 判定需要登录（走 IP 登录）");
        return PORTAL_NEED_LOGIN;
    }
    return PORTAL_UNREACHABLE;
}


/* 登录前刷新门户参数。
   强制认证时没有 302 跳转，门户首页给的 wlanUserIp 是空的，
   直接提交必然失败。这里按优先级取真实参数：
     ① 之前 302 跳转里抓到并缓存的（含真实公网 IP）
     ② 现在主动撞一次门户跳转
   拿不到就返回 false，调用方不要提交空 IP。 */

/* 极简 HTTP 事件处理：只把响应体拷进缓冲区（供 IP 直连取 IP 用）。 */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} tiny_buf_t;

static esp_err_t tiny_http_evt(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA && e->user_data != NULL) {
        tiny_buf_t *b = (tiny_buf_t *) e->user_data;
        size_t n = (size_t) e->data_len;
        if (b->len + n > b->cap) {
            n = b->cap - b->len;
        }
        if (n > 0) {
            memcpy(b->buf + b->len, e->data, n);
            b->len += n;
        }
    }
    return ESP_OK;
}

/* 用 IP 直连（不依赖 DNS）访问"回显出口 IP"的服务：
   URL 直接写 IP，Host 头填域名，服务器照常返回纯文本 IP。
   校园网未认证阶段常把 DNS 整个封掉（getaddrinfo 202），
   此时按域名取公网 IP 必然失败，只能用这条硬编码 IP 的兜底。
   实测 118.184.169.46 = ip.3322.net，返回纯文本出口 IP。 */
static bool fetch_public_ip_by_ip_direct(char *out, size_t cap)
{
    static const struct {
        const char *ip_url;
        const char *host;
    } eps[] = {
        { "http://118.184.169.46/", "ip.3322.net" },      /* 主：纯文本出口 IP */
        { "http://118.184.169.48/", "members.3322.org" }, /* 备 */
    };
    EXT_RAM_BSS_ATTR static char body[256];   /* 纯文本 IP 只需十几字节，留余量给换行/HTTP 头 */

    for (int i = 0; i < (int) (sizeof(eps) / sizeof(eps[0])); i++) {
        tiny_buf_t tb = { .buf = body, .cap = sizeof(body) - 1, .len = 0 };
        esp_http_client_config_t cfg = {
            .url            = eps[i].ip_url,
            .method         = HTTP_METHOD_GET,
            .event_handler  = tiny_http_evt,
            .user_data      = &tb,
            .timeout_ms     = 5000,
            .buffer_size    = 256,
            .buffer_size_tx = 256,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&cfg);
        if (!cli) {
            continue;
        }
        /* 关键：Host 头必须与证书/站点一致，否则服务器可能不认 */
        esp_http_client_set_header(cli, "Host", eps[i].host);
        esp_http_client_set_header(cli, "User-Agent", PORTAL_UA);
        esp_http_client_set_header(cli, "Accept", "*/*");

        esp_err_t err = esp_http_client_perform(cli);
        int st = (err == ESP_OK) ? esp_http_client_get_status_code(cli) : -1;
        esp_http_client_cleanup(cli);

        if (st != 200 || tb.len < 7) {
            continue;
        }
        body[tb.len] = '\0';

        /* 校验 IPv4 形状 */
        char ip[32];
        size_t n = 0;
        for (size_t k = 0; k < tb.len && n < sizeof(ip) - 1; k++) {
            char ch = body[k];
            if ((ch >= '0' && ch <= '9') || ch == '.') {
                ip[n++] = ch;
            }
        }
        ip[n] = '\0';
        int dots = 0;
        for (size_t k = 0; k < n; k++) {
            if (ip[k] == '.') {
                dots++;
            }
        }
        if (dots == 3 && n >= 7 && n <= 15) {
            strlcpy(out, ip, cap);
            ESP_LOGI(TAG, "IP直连取到出口 IP: %s（%s，免DNS）", ip, eps[i].host);
            return true;
        }
    }
    return false;
}

/* 问一个 IP 回显服务，拿本机出口公网 IP。
   门户登录时会比对 wlanUserIp 是否等于真实来源 IP，
   缓存里的旧 IP 会导致"用户名或密码错误"。 */
bool portal_get_public_ip(char *out, size_t cap)
{
    /* 【第一优先】IP 直连：校园网未认证时 DNS 被拦，域名方式必然失败，
       先走硬编码 IP，保证一定能拿到真实出口 IP。 */
    if (fetch_public_ip_by_ip_direct(out, cap)) {
        return true;
    }

    static const char *urls[] = {
        "http://ip.3322.net",
        "http://ifconfig.me/ip",
        "http://api.ipify.org",
    };
    for (int i = 0; i < (int) (sizeof(urls) / sizeof(urls[0])); i++) {
        /* 原 64 字节只够装纯文本 IP；这三个回显站返回的是 HTML，
           实测 63 字节缓冲必然截断（日志「响应被截断（缓冲区 63 字节）」），
           截断后拼不出合法 IPv4 → 「取真实出口 IP 失败」→ 沿用过期 userip
           → 门户可能判 Errorcode 20。放大到 1KB 并放 PSRAM，别占主任务栈。 */
        EXT_RAM_BSS_ATTR static char body[1024];
        size_t len = 0;
        int st = http_request(urls[i], HTTP_METHOD_GET, NULL, 0, false,
                              body, sizeof(body) - 1, &len, NULL, 0);
        if (st != 200 || len < 7) {
            continue;
        }
        body[len] = '\0';
        /* 去掉空白，校验 IPv4 形状 */
        char ip[32];
        size_t n = 0;
        for (size_t k = 0; k < len && n < sizeof(ip) - 1; k++) {
            char ch = body[k];
            if ((ch >= '0' && ch <= '9') || ch == '.') {
                ip[n++] = ch;
            }
        }
        ip[n] = '\0';
        int dots = 0;
        for (size_t k = 0; k < n; k++) {
            if (ip[k] == '.') {
                dots++;
            }
        }
        if (dots == 3 && n >= 7 && n <= 15) {
            strlcpy(out, ip, cap);
            ESP_LOGI(TAG, "取到本机出口 IP: %s（来自 %s）", ip, urls[i]);
            return true;
        }
    }
    return false;
}

bool portal_refresh_params(portal_wlan_t *out)
{
    if (out == NULL) {
        return false;
    }
    portal_load_wlan();

    /* ① 先主动撞一次 302：未认证时能拿到最新的真实参数 */
    portal_wlan_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    if (trigger_portal_redirect(&fresh) && fresh.wlan_user_ip[0] != '\0') {
        *out = fresh;
        ESP_LOGI(TAG, "撞 302 拿到最新参数: user_ip=%s ac_ip=%s",
                 out->wlan_user_ip, out->wlan_ac_ip);
        return true;
    }

    /* ② 已经在线时没有 302，就用缓存里的 AC 信息 + 实测的出口 IP。
       门户会比对 user_ip 与真实来源 IP，缓存 IP 过期就会被判"密码错误"。 */
    portal_load_wlan();
    if (s_wlan.wlan_ac_ip[0] != '\0') {
        *out = s_wlan;
        char pub[32] = { 0 };
        if (portal_get_public_ip(pub, sizeof(pub))) {
            strlcpy(out->wlan_user_ip, pub, sizeof(out->wlan_user_ip));
            ESP_LOGI(TAG, "用实测出口 IP 登录: user_ip=%s ac_ip=%s",
                     out->wlan_user_ip, out->wlan_ac_ip);
            return true;
        }
    }

    /* ③ 实在拿不到就退回缓存 */
    if (s_wlan.wlan_user_ip[0] != '\0' && s_wlan.wlan_ac_ip[0] != '\0') {
        *out = s_wlan;
        ESP_LOGW(TAG, "退回缓存参数（IP 可能已过期）: user_ip=%s ac_ip=%s",
                 out->wlan_user_ip, out->wlan_ac_ip);
        return true;
    }

    ESP_LOGE(TAG, "拿不到 wlanUserIp，放弃本次登录（避免提交空 IP 白烧验证码）");
    return false;
}

/* 极快路径：不依赖 DNS，直连外部 IP（HTTP 访问非白名单 IP 会被网关 302 到门户）。
   用短超时（1.5s），命中即判定“需要登录”，避免先做域名解析浪费 ~20s。
   在线时这些 IP:80 通常被 RST/快速失败，代价很小。 */
static bool probe_ip_trigger_fast(portal_wlan_t *out)
{
    static const char *ipurls[] = { "http://223.5.5.5/" };   /* 只用最常被网关拦截的一个，减小在线时额外延时 */
    char loc[LOCATION_CAP];
    size_t blen = 0;
    static char pbody[1024];
    portal_wlan_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    bool hit = false;
    s_req_timeout_owner = xTaskGetCurrentTaskHandle();   /* 声明这个短超时归我 */
    s_req_timeout_override = 1200;
    for (int i = 0; i < 1 && !hit; i++) {
        memset(loc, 0, sizeof(loc));
        blen = 0;
        int st = http_request(ipurls[i], HTTP_METHOD_GET, NULL, 0, true,
                              pbody, sizeof(pbody), &blen, loc, sizeof(loc));
        if (st <= 0) {
            continue;
        }
        if (loc[0] != '\0' && strstr(loc, "wlan") != NULL) {
            take_portal_params(loc, &fresh);
        }
        if (fresh.wlan_user_ip[0] == '\0' && blen > 0 &&
            (strstr(pbody, "wlanuserip") != NULL || strstr(pbody, "index.wlan") != NULL)) {
            take_portal_params(pbody, &fresh);
        }
        if (fresh.wlan_user_ip[0] != '\0') {
            hit = true;
        }
    }
    s_req_timeout_override = 0;
    s_req_timeout_owner = NULL;      /* 交还超时权 */
    if (hit && out) {
        *out = fresh;
    }
    return hit;
}

portal_probe_t portal_probe(portal_wlan_t *out)
{
    portal_load_wlan();

    /* 【极快路径】先做纯 IP 触发（无需 DNS，秒级）：命中即判定需登录。 */
    {
        portal_wlan_t ft;
        memset(&ft, 0, sizeof(ft));
        if (probe_ip_trigger_fast(&ft)) {
            if (out) {
                *out = ft;
                if (out->wlan_user_ip[0] == '\0' && s_my_ip[0] != '\0') {
                    strlcpy(out->wlan_user_ip, s_my_ip, sizeof(out->wlan_user_ip));
                }
            }
            ESP_LOGW(TAG, "IP 直连快速触发门户，判定需要登录（快速路径）");
            return PORTAL_NEED_LOGIN;
        }
    }

    /* 先用多个站点快速判定到底有没有网（校园网常单独拦 bing） */
    {
        portal_wlan_t tmp2;
        memset(&tmp2, 0, sizeof(tmp2));
        int r = probe_multi_online(&tmp2);
        if (r > 0) {
            return PORTAL_ONLINE;
        }
        if (r == -2) {
            /* 探测站点全都拿不到响应。注意：这通常是 DNS 挂了，
               而门户登录全程走 IP，根本不需要 DNS ——
               所以先用门户 IP 直接问一次，别直接放弃。
               关键：这里必须置 DNS 失败标记。原来只在下面 bing 探测那段置位，
               但 r==-2 会提前 return，永远走不到 —— 结果 DNS 轮换退避
               （30/60/120/300s）在最需要它的场景下一次都不执行。 */
            s_dns_failed = true;
            ESP_LOGW(TAG, "探测站点全部无响应（多半是 DNS），改用门户 IP 直连判断");
            return probe_portal_by_ip(out);
        }
        if (r < 0) {
            if (out) {
                *out = tmp2;
                if (out->wlan_user_ip[0] == '\0' && s_my_ip[0] != '\0') {
                    strlcpy(out->wlan_user_ip, s_my_ip, sizeof(out->wlan_user_ip));
                }
            }
            return PORTAL_NEED_LOGIN;
        }
        /* r == 0：都不通，继续走原来的 bing 探测（可能是纯离线） */
    }
    EXT_RAM_BSS_ATTR static char body[1024];
    char location[LOCATION_CAP];
    size_t blen = 0;

    s_abort_when_full = true;
    int status = http_request(PROBE_URL, HTTP_METHOD_GET, NULL, 0,
                              true, body, sizeof(body), &blen,
                              location, sizeof(location));
    s_abort_when_full = false;

    if (status < 0) {
        s_dns_failed = true;    /* 连域名都解不出，主循环会重设 DNS */
        /* 连 cn.bing.com 都到不了：先主动撞一次，逼 AC 把门户地址吐出来 */
        ESP_LOGW(TAG, "cn.bing.com 连不上，主动触发门户跳转");
        portal_load_wlan();
        portal_wlan_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        if (trigger_portal_redirect(&fresh) && fresh.wlan_user_ip[0] != '\0') {
            if (out) {
                *out = fresh;
            }
            return PORTAL_NEED_LOGIN;
        }
        /* 连 bing 都没响应，也没从门户跳转里抓到真实参数：
           大概率是网络不通，不要用默认 AC 地址伪造一个门户 */
        ESP_LOGW(TAG, "bing 无响应且抓不到门户参数，判定网络不可达");
        return PORTAL_UNREACHABLE;
    }

    if (status >= 300 && status < 400) {
        /* 跳到 bing 自己的 https 说明路是通的；
           跳到任何别的地址都当成门户（门户换域名也不会误判成在线） */
        if (strstr(location, "bing.com") != NULL) {
            return verify_online(out);
        }
        take_portal_params(location, out);
        ESP_LOGW(TAG, "cn.bing.com 被跳到 %s，按门户处理", location);
        return PORTAL_NEED_LOGIN;
    }

    if (status == 200) {
        if (looks_like_bing(body, blen)) {
            return verify_online(out);
        }
        /* 200 但内容不是 Bing：被门户劫持了 */
        ESP_LOGW(TAG, "cn.bing.com 返回 200 但不是 Bing 内容，按门户处理");
        if (out) {
            *out = s_wlan;
        }
        return PORTAL_NEED_LOGIN;
    }

    ESP_LOGW(TAG, "cn.bing.com 返回 %d，按需要认证处理", status);
    if (out) {
        *out = s_wlan;
        portal_defaults();
        if (out->wlan_ac_ip[0] == '\0') {
            strlcpy(out->wlan_ac_ip, site_ac_ip(), sizeof(out->wlan_ac_ip));
        }
        if (out->ssid[0] == '\0') {
            strlcpy(out->ssid, site_ssid(), sizeof(out->ssid));
        }
        /* 门户没重定向时抓不到参数：user_ip 用当前 IP 顶上 */
        if (s_my_ip[0] != '\0') {
            strlcpy(out->wlan_user_ip, s_my_ip, sizeof(out->wlan_user_ip));
        }
        if (out->wlan_user_ip[0] != '\0') {
            ESP_LOGI(TAG, "改用缓存参数: user_ip=%s ac_ip=%s",
                     out->wlan_user_ip, out->wlan_ac_ip);
        }
    }
    return PORTAL_NEED_LOGIN;
}

const portal_wlan_t *portal_last_wlan(void)
{
    return &s_wlan;
}

/* ------------------------------------------------------------------ */
/* 首页绑定                                                           */
/* ------------------------------------------------------------------ */

int portal_open_index(const portal_wlan_t *w)
{
    if (!w) {
        w = &s_wlan;
    }
    /* 最坏情况：门户地址 127 + 四个 47 字节参数 + 固定分隔符 ≈ 375，
       url 必须留够，否则 -Wformat-truncation 直接报错 */
    char url[PORTAL_BASE_MAX + 256];
    snprintf(url, sizeof(url),
             "%s/index.wlan?wlanuserip=%s&wlanacname=%s&wlanacip=%s&ssid=%s",
             portal_base_url(),
             w->wlan_user_ip, w->wlan_ac_name, w->wlan_ac_ip, w->ssid);

    EXT_RAM_BSS_ATTR static char body[BODY_CAP];   /* static：4KB 不能放栈上，主任务栈会爆 */
    size_t len = 0;
    int status = http_request(url, HTTP_METHOD_GET, NULL, 0, false,
                              body, sizeof(body), &len, NULL, 0);
    ESP_LOGI(TAG, "open_index -> %d (%u 字节)", status, (unsigned) len);
    return (status == 200) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* 验证码                                                             */
/* ------------------------------------------------------------------ */

/* PNG 解码目标：62x25 的 RGB 缓冲 */
typedef struct {
    uint8_t *rgb;
    uint32_t w;
    uint32_t h;
    size_t   cap;
} png_target_t;

static void png_on_init(pngle_t *pngle, uint32_t w, uint32_t h)
{
    png_target_t *t = (png_target_t *) pngle_get_user_data(pngle);
    t->w = w;
    t->h = h;
    ESP_LOGI(TAG, "验证码图片 %ux%u", (unsigned) w, (unsigned) h);
}

static void png_on_draw(pngle_t *pngle, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h, const uint8_t rgba[4])
{
    png_target_t *t = (png_target_t *) pngle_get_user_data(pngle);
    for (uint32_t dy = 0; dy < h; dy++) {
        uint32_t py = y + dy;
        if (py >= t->h) {
            continue;
        }
        for (uint32_t dx = 0; dx < w; dx++) {
            uint32_t px = x + dx;
            if (px >= t->w) {
                continue;
            }
            size_t off = ((size_t) py * t->w + px) * 3;
            if (off + 2 < t->cap) {
                t->rgb[off + 0] = rgba[0];
                t->rgb[off + 1] = rgba[1];
                t->rgb[off + 2] = rgba[2];
            }
        }
    }
}

/** 从 JSON 里抠出 "key":"value" */
static bool json_get(const char *json, const char *key, char *out, size_t cap)
{
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (!p) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == ':' || *p == '\t') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t n = 0;
    while (p[n] && p[n] != '"' && n + 1 < cap) {
        n++;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    return n > 0;
}

/**
 * 取一张验证码，返回 ID、识别结果。
 * 图片解码后用本地模型识别。
 */
static bool fetch_captcha(char *code_id, size_t id_cap,
                          char *out_code, size_t out_cap)
{
    ESP_LOGI(TAG, "generateVerifyCode 请求中…");
    /* 1) 拿 ID（4KB 缓冲放静态区，别从调用任务栈上要：串口任务栈会被打爆） */
    EXT_RAM_BSS_ATTR static char body[BODY_CAP];
    size_t len = 0;
    char code_url[PORTAL_BASE_MAX + 40];
    snprintf(code_url, sizeof(code_url), "%s/generateVerifyCode.wlan", portal_base_url());
    int status = http_request(code_url,
                              HTTP_METHOD_POST, "", 0, false,
                              body, sizeof(body), &len, NULL, 0);
    ESP_LOGI(TAG, "POST 返回 status=%d len=%u", status, (unsigned) len);
    if (status != 200 || len == 0) {
        ESP_LOGW(TAG, "generateVerifyCode 失败（%d）", status);
        return false;
    }

    char img_url[256];
    if (!json_get(body, "verifyCode", code_id, id_cap)) {
        ESP_LOGW(TAG, "没解析出 verifyCode：%.80s", body);
        return false;
    }
    if (!json_get(body, "url", img_url, sizeof(img_url))) {
        /* 有些版本只给 code，路径要自己拼 */
        snprintf(img_url, sizeof(img_url), "/imgVerifyCode.wlan?code=%s", code_id);
    }

    /* 2) 下载图片 */
    uint8_t *png = s_last_png;
    char url[384];
    if (img_url[0] == '/') {
        snprintf(url, sizeof(url), "%s%s", portal_base_url(), img_url);
    } else {
        strlcpy(url, img_url, sizeof(url));
    }

    size_t png_len = 0;
    status = http_request(url, HTTP_METHOD_GET, NULL, 0, false,
                          (char *) png, sizeof(s_last_png), &png_len, NULL, 0);
    s_last_png_len = png_len;
    ESP_LOGI(TAG, "IMG 返回 status=%d len=%u url=%.60s", status, (unsigned) png_len, url);
    if (status != 200 || png_len < 64) {
        ESP_LOGW(TAG, "下载验证码图片失败（%d, %u 字节）", status, (unsigned) png_len);
        return false;
    }

    /* 3) 解码 PNG */
    static uint8_t rgb[CAPTCHA_IMG_W * CAPTCHA_IMG_H * 3];
    png_target_t target = {
        .rgb = rgb,
        .w   = CAPTCHA_IMG_W,
        .h   = CAPTCHA_IMG_H,
        .cap = sizeof(rgb),
    };
    memset(rgb, 0, sizeof(rgb));

    ESP_LOGI(TAG, "PNG 头: %02X %02X %02X %02X，大小 %u", png[0], png[1], png[2], png[3], (unsigned) png_len);

    pngle_t *pngle = pngle_new();
    if (!pngle) {
        ESP_LOGW(TAG, "pngle_new 失败（内存不足？）");
        return false;
    }
    pngle_set_user_data(pngle, &target);
    pngle_set_init_callback(pngle, png_on_init);
    pngle_set_draw_callback(pngle, png_on_draw);

    int fed_total = 0;
    size_t off = 0;
    while (off < png_len) {
        int n = pngle_feed(pngle, png + off, png_len - off);
        if (n < 0) {
            ESP_LOGW(TAG, "PNG 解码失败：%s", pngle_error(pngle));
            pngle_destroy(pngle);
            return false;
        }
        if (n == 0) {
            break;          /* 还需要更多数据，但已经喂完了 */
        }
        off += (size_t) n;
        fed_total += n;
    }
    uint32_t w = pngle_get_width(pngle);
    uint32_t h = pngle_get_height(pngle);
    pngle_destroy(pngle);

    ESP_LOGI(TAG, "PNG %ux%u，喂入 %d 字节", (unsigned) w, (unsigned) h, fed_total);
    if (fed_total == 0 || off < png_len) {
        ESP_LOGW(TAG, "PNG 没解完（喂入 %u/%u 字节）",
                 (unsigned) off, (unsigned) png_len);
    }

    if (w != CAPTCHA_IMG_W || h != CAPTCHA_IMG_H) {
        ESP_LOGW(TAG, "图片尺寸不对：%ux%u（期望 %dx%d）",
                 (unsigned) w, (unsigned) h, CAPTCHA_IMG_W, CAPTCHA_IMG_H);
        return false;
    }

    /* 4) 本地识别。写局部数组再快照进全局：全局 s_last_conf 会被
       usbcli 的 CAPIMG 命令并发读，直接当输出参数会互相覆盖。 */
    char code[CAPTCHA_CHARS + 1] = {0};
    float conf[CAPTCHA_CHARS];
    if (captcha_recognize_ex(rgb, code, conf) != 0) {
        ESP_LOGW(TAG, "识别失败");
        return false;
    }
    portENTER_CRITICAL(&s_captcha_snap_lock);
    memcpy(s_last_conf, conf, sizeof(conf));
    portEXIT_CRITICAL(&s_captcha_snap_lock);
    strlcpy(out_code, code, out_cap);
    ESP_LOGI(TAG, "验证码: %s（置信度 %.2f %.2f %.2f %.2f）", code,
             conf[0], conf[1], conf[2], conf[3]);


    /* 交给界面：带屏时可以画出来，并且允许人放弃这张重取 */
    if (s_captcha_cb != NULL) {
        portal_captcha_t cap = {
            .rgb = rgb,
            .w = CAPTCHA_IMG_W,
            .h = CAPTCHA_IMG_H,
            .code = code,
        };
        if (!s_captcha_cb(&cap, s_captcha_user)) {
            ESP_LOGW(TAG, "这张验证码被放弃，重新取一张");
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 表单提交                                                           */
/* ------------------------------------------------------------------ */

static void url_append(char *dst, size_t cap, const char *key, const char *val)
{
    size_t used = strlen(dst);
    if (used + 1 >= cap) {
        return;
    }
    int n = snprintf(dst + used, cap - used, "%s=", key);
    if (n < 0 || (size_t) n >= cap - used) {
        /* snprintf 返回的是"本应写入"的长度：截断了就别往下算，
           否则 used 会越过 cap，后面的 dst[used] 直接越界写 */
        dst[used] = '\0';
        return;
    }
    used += (size_t) n;

    for (const char *p = val; *p && used + 4 < cap; p++) {
        unsigned char c = (unsigned char) *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[used++] = (char) c;
        } else {
            int m = snprintf(dst + used, cap - used, "%%%02X", c);
            if (m < 0) break;
            used += (size_t) m;
        }
    }
    dst[used] = '\0';

    if (used + 2 < cap) {
        dst[used++] = '&';
        dst[used] = '\0';
    }
}

/** 从返回页面里抠出提示文字 text("...") */
static void extract_message(const char *html, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = strstr(html, "text(");
    while (p) {
        const char *q = p + 5;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == '"') {
            q++;
            size_t n = 0;
            while (q[n] && q[n] != '"' && n + 1 < cap) n++;
            memcpy(out, q, n);
            out[n] = '\0';
            return;
        }
        p = strstr(p + 1, "text(");
    }
}

/* 注销：POST /portalLogout.wlan?isCloseWindow=N&<ts>
   【字段名大小写敏感】必须和登录表单一致：wlanAcName / wlanAcIp / wlanUserIp。
   2026-12-07 实测：写成小写（wlanacip / wlanuserip）门户应答 200 但**完全不处理**，
   会话照旧；改成大写并补上 userName 后，同一次请求立刻把会话踢掉
   （generate_204 由 204 变成被劫持）。userName 缺失同样静默无效，必填。 */
portal_login_t portal_logout(const portal_wlan_t *w, const char *user,
                             char *msg, size_t msg_len)
{
    if (msg && msg_len) {
        msg[0] = '\0';
    }
    if (w == NULL) {
        return PORTAL_LOGIN_NETERR;
    }

    EXT_RAM_BSS_ATTR static char form[BODY_CAP];
    form[0] = '\0';
    url_append(form, sizeof(form), "wlanAcName", w->wlan_ac_name);
    url_append(form, sizeof(form), "wlanAcIp",  w->wlan_ac_ip);
    url_append(form, sizeof(form), "myTime",    "");
    url_append(form, sizeof(form), "wlanUserIp", w->wlan_user_ip);
    url_append(form, sizeof(form), "ssid",      w->ssid);
    url_append(form, sizeof(form), "logouttimes", "1");
    if (user != NULL && user[0] != '\0') {
        url_append(form, sizeof(form), "userName", user);
    }
    size_t n = strlen(form);
    if (n > 0 && form[n - 1] == '&') {
        form[n - 1] = '\0';
    }

    char url[PORTAL_BASE_MAX + 64];
    snprintf(url, sizeof(url), "%s/portalLogout.wlan?isCloseWindow=N&%" PRIu64,
             portal_base_url(), (uint64_t) (esp_timer_get_time() / 1000));

    EXT_RAM_BSS_ATTR static char body[BODY_CAP];
    size_t len = 0;
    /* 注销是 POST，比探测的 GET 慢；弱网 4 秒不够（实测理工大 rssi -80 下 4s 直接超时）。
       临时提到 12 秒，并用 owner 声明归属，发完立刻交还。 */
    TaskHandle_t prev_owner = s_req_timeout_owner;
    int prev_ovr = s_req_timeout_override;
    s_req_timeout_owner = xTaskGetCurrentTaskHandle();
    s_req_timeout_override = 12000;
    int status = http_request(url, HTTP_METHOD_POST, form, strlen(form), false,
                              body, sizeof(body), &len, NULL, 0);
    s_req_timeout_override = prev_ovr;
    s_req_timeout_owner = prev_owner;
    if (status < 0 || len == 0) {
        ESP_LOGW(TAG, "注销请求失败（%d）", status);
        return PORTAL_LOGIN_NETERR;
    }
    ESP_LOGI(TAG, "门户原始回复（%u 字节）: %.600s", (unsigned) len, body);
    char text[PORTAL_MAX_MSG];
    extract_message(body, text, sizeof(text));
    if (msg && msg_len) {
        snprintf(msg, msg_len, "%s", text);
    }
    ESP_LOGI(TAG, "注销结果: %s", text);

    if (strstr(body, "成功") != NULL || strstr(body, "success") != NULL) {
        return PORTAL_LOGIN_OK;
    }
    return PORTAL_LOGIN_FAILED;
}

static portal_login_t submit_login_ex(const char *user, const char *user_pwd_enc,
                                      const char *code, const char *code_id,
                                      const portal_wlan_t *w, bool force,
                                      char *msg, size_t msg_len)
{
    /* 必须 static 放 PSRAM：BODY_CAP 已增到 8KB，放栈上会直接爆任务栈 */
    EXT_RAM_BSS_ATTR static char form[BODY_CAP];
    form[0] = '\0';

    url_append(form, sizeof(form), "loginmode",  "static");
    url_append(form, sizeof(form), "passType",   "1");
    url_append(form, sizeof(form), "wlanAcName", w->wlan_ac_name);
    url_append(form, sizeof(form), "wlanAcIp",   w->wlan_ac_ip);
    url_append(form, sizeof(form), "wlanUserIp", w->wlan_user_ip);
    url_append(form, sizeof(form), "ssid",       w->ssid);
    url_append(form, sizeof(form), "userName",   user);
    url_append(form, sizeof(form), "userPwd",    user_pwd_enc);
    url_append(form, sizeof(form), "verifyCode", code);
    url_append(form, sizeof(form), "verifyHidden", code_id);
    if (force) {
        /* 门户回"已在线，是否继续操作？"时，带上这个参数就是点"继续" */
        url_append(form, sizeof(form), "forceLogin", "1");
    }

    /* 去掉末尾多余的 & */
    size_t n = strlen(form);
    if (n > 0 && form[n - 1] == '&') {
        form[n - 1] = '\0';
    }

    /* 调试：把表单打出来（密码打码），方便和 PC 端对比。
       注意：必须 static —— form 已经占了 4KB 栈，再放 4KB 会打爆 12KB 主任务栈
       （实测 "***ERROR*** A stack overflow in task main" 无限重启）。 */
    {
        EXT_RAM_BSS_ATTR static char dbg[BODY_CAP];
        strlcpy(dbg, form, sizeof(dbg));
        char *uf = strstr(dbg, "userPwd=");
        if (uf != NULL) {
            char *amp = strchr(uf, '&');
            size_t keep = 8;
            if (amp != NULL && (size_t) (amp - uf) > keep) {
                /* 保留前 8 个字符，其余替换成 * */
                for (char *q = uf + keep; q < amp; q++) {
                    *q = '*';
                }
            }
        }
        ESP_LOGI(TAG, "提交表单: %s（%u 字节）", dbg, (unsigned) strlen(form));
    }

    char url[PORTAL_BASE_MAX + 48];
    snprintf(url, sizeof(url), "%s/portalLogin.wlan?%" PRIu64,
             portal_base_url(), (uint64_t) (esp_timer_get_time() / 1000));

    EXT_RAM_BSS_ATTR static char body[BODY_CAP];   /* static：4KB 不能放栈上，主任务栈会爆 */
    size_t len = 0;
    int status = http_request(url, HTTP_METHOD_POST, form, strlen(form), false,
                              body, sizeof(body), &len, NULL, 0);
    if (status < 0 || len == 0) {
        ESP_LOGW(TAG, "提交登录失败（%d）", status);
        return PORTAL_LOGIN_NETERR;
    }
    if (status >= 400) {
        /* 5xx/403 的错误页里什么关键字都没有，不能当成功 */
        ESP_LOGW(TAG, "门户返回 HTTP %d", status);
        return PORTAL_LOGIN_NETERR;
    }
    ESP_LOGI(TAG, "登录原始回复（%u 字节）: %.900s", (unsigned) len, body);
    /* 存原文，供 PORTALHTML 导出 */
    {
        size_t cp = len < sizeof(s_last_reply) - 1 ? len : sizeof(s_last_reply) - 1;
        memcpy(s_last_reply, body, cp);
        s_last_reply[cp] = '\0';
        s_last_reply_len = cp;
    }
    /* 正文填满说明可能被截断：关键字也许落在缓冲区外面 */
    bool maybe_cut = (len >= BODY_CAP - 1);

    char text[PORTAL_MAX_MSG];
    extract_message(body, text, sizeof(text));
    if (msg && msg_len) {
        strlcpy(msg, text, msg_len);
    }
    ESP_LOGI(TAG, "服务器提示: %s", text[0] ? text : "(无)");

    if (strstr(body, "已在线") != NULL) {
        return PORTAL_LOGIN_ALREADY;
    }
    if (strstr(body, "验证码错误") != NULL ||
        strstr(body, "验证码不正确") != NULL ||
        strstr(body, "请输入验证码") != NULL) {
        return PORTAL_LOGIN_CAPTCHA;
    }
    /* 【判定顺序】失败/否定词必须排在"成功"之前。
       门户回的是整页 HTML，里面常带"登录成功"这类模板/JS 文本；
       若先判成功，一张失败页也可能被判成成功（假在线）。
       宁可先判失败（最坏是多试一次，可自愈），也不要把失败当成功。
       注意"验证码错误/不正确"已在上一个分支被 CAPTCHA 捕获，不会落到这里。 */
    if (strstr(body, "错误") != NULL || strstr(body, "失败") != NULL ||
        strstr(body, "不正确") != NULL || strstr(body, "有误") != NULL ||
        strstr(body, "无效") != NULL || strstr(body, "拒绝") != NULL ||
        strstr(body, "已过期") != NULL) {
        return PORTAL_LOGIN_FAILED;
    }
    if (strstr(body, "登录成功") != NULL || strstr(body, "成功登录") != NULL) {
        return PORTAL_LOGIN_OK;
    }
    /* v16 宽松判定（用户选择恢复）：前面已排除"已在线 / 验证码错 / 明确成功 /
       明确错误/失败"，走到这里说明门户没给明确的失败结论，就按成功收尾——
       与 v16「跳转完成一般就是成功，探测会再确认」一致。
       代价：偶发"假在线"，但换来每天都能收尾、不反复重试（与原版稳定表现对齐）。 */
    if (maybe_cut) {
        ESP_LOGW(TAG, "登录结果页被截断（%u 字节），按宽松判定视为成功", (unsigned) len);
    } else {
        ESP_LOGW(TAG, "登录结果无明确成功标记，按宽松判定视为成功（%u 字节）", (unsigned) len);
    }
    return PORTAL_LOGIN_OK;
}



/* 从 HTML 里取出 <input name="X" ... value="Y"> 的值 */
static bool html_input_value(const char *html, const char *name, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "name=\"%s\"", name);
    const char *p = strstr(html, pat);
    if (p == NULL) {
        return false;
    }
    const char *v = strstr(p, "value=\"");
    if (v == NULL) {
        return false;
    }
    v += 7;
    const char *e = strchr(v, '"');
    if (e == NULL) {
        return false;
    }
    size_t n = (size_t) (e - v);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, v, n);
    out[n] = '\0';
    return true;
}

/* 跟着门户的自动跳转表单走完最后一步 */
static portal_login_t follow_login_redirect(const char *html,
                                            char *msg, size_t msg_len)
{
    static const char *keys[] = {
        "synccitycheck", "AUTO_LOGIN", "wlanUserIp", "isFlowTime", "remainTime",
        "wlanAcName", "wlanAcIp", "userName", "ssid", "cookies",
        "encryUser", "authInfo", "SELF_SERVICE_URL", "passType", "autoLoginMode",
    };
    EXT_RAM_BSS_ATTR static char form[BODY_CAP];    /* static：4KB 不能放栈上 */
    form[0] = '\0';

    int n_field = (int) (sizeof(keys) / sizeof(keys[0]));
    for (int i = 0; i < n_field; i++) {
        char val[512];
        if (!html_input_value(html, keys[i], val, sizeof(val))) {
            continue;
        }
        url_append(form, sizeof(form), keys[i], val);
    }
    size_t n = strlen(form);
    if (n > 0 && form[n - 1] == '&') {
        form[n - 1] = '\0';
    }
    ESP_LOGI(TAG, "跳转表单: %.300s", form);

    EXT_RAM_BSS_ATTR static char body[BODY_CAP];
    size_t len = 0;
    char redirect_url[PORTAL_BASE_MAX + 40];
    snprintf(redirect_url, sizeof(redirect_url), "%s/portalLoginRedirect.wlan", portal_base_url());
    int status = http_request(redirect_url,
                              HTTP_METHOD_POST, form, strlen(form), false,
                              body, sizeof(body), &len, NULL, 0);
    ESP_LOGI(TAG, "跳转返回 status=%d len=%u", status, (unsigned) len);
    if (status < 0 || len == 0) {
        return PORTAL_LOGIN_NETERR;
    }
    if (len < sizeof(s_last_reply)) {
        memcpy(s_last_reply, body, len);
        s_last_reply[len] = '\0';
        s_last_reply_len = len;
    }
    char text[PORTAL_MAX_MSG];
    extract_message(body, text, sizeof(text));
    if (msg && msg_len) {
        strlcpy(msg, text, msg_len);
    }
    ESP_LOGI(TAG, "跳转提示: %s", text[0] ? text : "(无)");

    if (strstr(body, "成功") != NULL || strstr(body, "欢迎") != NULL ||
        strstr(body, "注销") != NULL) {
        return PORTAL_LOGIN_OK;
    }
    return PORTAL_LOGIN_OK;         /* 跳转完成一般就是成功，探测会再确认 */
}

/* ---------------- 强制登录（顶号） ----------------
   门户在"已在线，是否继续操作？"页面里给了一个现成表单：
       POST /portalForceLogin.wlan
       wlanAcName / wlanAcIp / wlanUserIp / ssid / passType
       userName / userPwd（明文）/ autoLogin / onlineInfo
   不需要验证码，也不用 RSA。按这个表单原样提交即可顶掉旧会话。 */
portal_login_t portal_force_login(const char *user, const char *password,
                                  const portal_wlan_t *w,
                                  char *msg, size_t msg_len)
{
    EXT_RAM_BSS_ATTR static char form[BODY_CAP];    /* static：4KB 不能放栈上 */
    form[0] = '\0';

    url_append(form, sizeof(form), "wlanAcName", w->wlan_ac_name);
    url_append(form, sizeof(form), "wlanAcIp",   w->wlan_ac_ip);
    url_append(form, sizeof(form), "wlanUserIp", w->wlan_user_ip);
    url_append(form, sizeof(form), "ssid",       w->ssid);
    url_append(form, sizeof(form), "passType",   "1");
    url_append(form, sizeof(form), "userName",   user);
    url_append(form, sizeof(form), "userPwd",    password);
    url_append(form, sizeof(form), "autoLogin",  "false");

    char info[128];
    snprintf(info, sizeof(info), "{\"acip\":\"%s\",\"userip\":\"%s\"}",
             w->wlan_ac_ip, w->wlan_user_ip);
    url_append(form, sizeof(form), "onlineInfo", info);

    size_t n = strlen(form);
    if (n > 0 && form[n - 1] == '&') {
        form[n - 1] = '\0';
    }

    {
        EXT_RAM_BSS_ATTR static char dbg[BODY_CAP];
        strlcpy(dbg, form, sizeof(dbg));
        char *uf = strstr(dbg, "userPwd=");
        if (uf != NULL) {
            char *amp = strchr(uf, '&');
            if (amp != NULL) {
                /* "userPwd=" 是 8 个字符，从第 9 个开始才是密码。
                   以前这里写的 uf + 14，会把密码前 6 个字符打进日志 */
                for (char *q = uf + 8; q < amp; q++) {
                    *q = '*';
                }
            }
        }
        ESP_LOGI(TAG, "强制登录表单: %s", dbg);
    }

    EXT_RAM_BSS_ATTR static char body[BODY_CAP];
    size_t len = 0;
    char force_url[PORTAL_BASE_MAX + 40];
    snprintf(force_url, sizeof(force_url), "%s/portalForceLogin.wlan", portal_base_url());
    int status = http_request(force_url,
                              HTTP_METHOD_POST, form, strlen(form), false,
                              body, sizeof(body), &len, NULL, 0);
    ESP_LOGI(TAG, "强制登录返回 status=%d len=%u", status, (unsigned) len);
    if (status < 0 || len == 0) {
        return PORTAL_LOGIN_NETERR;
    }
    if (len < sizeof(s_last_reply)) {
        memcpy(s_last_reply, body, len);
        s_last_reply[len] = '\0';
        s_last_reply_len = len;
    }
    ESP_LOGI(TAG, "强制登录原文（%u 字节）: %.500s", (unsigned) len, body);

    char text[PORTAL_MAX_MSG];
    extract_message(body, text, sizeof(text));
    if (msg && msg_len) {
        strlcpy(msg, text, msg_len);
    }
    ESP_LOGI(TAG, "强制登录提示: %s", text[0] ? text : "(无)");

    /* 门户回的是自动跳转表单（portalLoginRedirect.wlan）→ 这是"确认"后的
       正常流程，必须像浏览器那样跟着提交一次。 */
    if (strstr(body, "portalLoginRedirect.wlan") != NULL) {
        ESP_LOGI(TAG, "门户要求跳转确认，继续提交");
        return follow_login_redirect(body, msg, msg_len);
    }

    /* 严格判定：必须看到明确的成功标记才算成功。
       实测门户拒绝时会原样返回登录页（标题"中国联通校园宽带业务"，
       里面既没有"成功"也没有"失败"），按旧逻辑会误判成功。 */
    if (strstr(body, "认证成功") != NULL || strstr(body, "登录成功") != NULL ||
        strstr(body, "注销") != NULL || strstr(body, "已登录") != NULL) {
        return PORTAL_LOGIN_OK;
    }
    if (strstr(body, "已在线") != NULL) {
        return PORTAL_LOGIN_ALREADY;
    }
    ESP_LOGW(TAG, "强制登录被拒（返回的是登录页，%u 字节）", (unsigned) len);
    return PORTAL_LOGIN_FAILED;
}


/* 判断是否私有/保留地址。校园网常直接给公网段地址，
   而家里路由器后面拿到的是 192.168.x —— 两者对"该提交哪个 IP"的结论完全不同。 */
static bool ip_is_private(const char *ip)
{
    if (ip == NULL || ip[0] == '\0') {
        return true;
    }
    if (strncmp(ip, "10.", 3) == 0) return true;
    if (strncmp(ip, "192.168.", 8) == 0) return true;
    if (strncmp(ip, "169.254.", 8) == 0) return true;
    if (strncmp(ip, "172.", 4) == 0) {
        int o2 = atoi(ip + 4);
        if (o2 >= 16 && o2 <= 31) return true;
    }
    return false;
}

static portal_login_t portal_login_inner(const char *user, const char *password,
                                         const portal_wlan_t *w,
                                         char *msg, size_t msg_len)
{
    if (!user || !password) {
        return PORTAL_LOGIN_FAILED;
    }
    if (!w) {
        w = &s_wlan;
    }

    /* 【关键修复】登录前无条件刷新 wlanUserIp 为真实出口 IP。
       校园网的公网出口 IP 是动态分配的，会变化；板子 NVS 里缓存的旧 IP
       过期后，门户比对 "提交的 userip" 与 "真实来源 IP" 不一致，
       直接判业务鉴权失败（Errorcode 20）——这正是本机长期登不上的根因。
       以前只在 userip 为空时才刷新，非空的旧值永远不更新，导致死循环。
       不依赖 DNS（用 IP 直连取 IP），所以校园网封 DNS 时同样有效。 */
    EXT_RAM_BSS_ATTR static portal_wlan_t w_fixed;
    w_fixed = *w;
    /* 【IP 来源顺序】门户页（open_index / 302 跳转）给的 wlanUserIp 就是 AC
       自己认的出口 IP，最可信；公网回显站在未认证态常被 AC 劫持/RST
       （实测每轮刷 11 条 "Incomplete chunked"），只在"完全没有 IP"时才兜底去问。
       以前是无条件用回显值覆盖，既制造噪声，又可能在回显失败时沿用过期 IP。 */
    if (w_fixed.wlan_user_ip[0] == '\0') {
        char pub[32] = { 0 };
        if (portal_get_public_ip(pub, sizeof(pub)) && pub[0] != '\0') {
            ESP_LOGW(TAG, "门户没给 userip，用回显 IP 兜底: %s", pub);
            strlcpy(w_fixed.wlan_user_ip, pub, sizeof(w_fixed.wlan_user_ip));
        } else {
            ESP_LOGW(TAG, "取不到任何出口 IP（门户也没给），继续尝试提交");
        }
    } else {
        ESP_LOGI(TAG, "用门户给的 wlanUserIp=%s（跳过回显，避免被 AC 劫持）",
                 w_fixed.wlan_user_ip);
    }
    /* 【跨网段 IP 一致性核对】门户页里的 wlanuserip 可能是"上一次会话"的地址。
        实测：设备在校园网 DHCP 拿到 10.x.x.x，门户页却给 10.x.x.y，
       若直接用旧 IP 提交，严格的 AC 会判 Errorcode 20。
       规则：
       - 本机地址属公网段（校园网直连分配）且与门户值不同 → 本机更可信，改用本机；
       - 本机地址属私有段（家里路由器 NAT 后）→ 门户/回显给的外网地址才对，保持不动。 */
    if (w_fixed.wlan_user_ip[0] != '\0' && s_my_ip[0] != '\0' &&
        strcmp(w_fixed.wlan_user_ip, s_my_ip) != 0 &&
        !ip_is_private(s_my_ip)) {
        ESP_LOGW(TAG, "门户 IP(%s) 与本机(%s) 不一致，改用本机地址",
                 w_fixed.wlan_user_ip, s_my_ip);
        strlcpy(w_fixed.wlan_user_ip, s_my_ip, sizeof(w_fixed.wlan_user_ip));
    }
    w = &w_fixed;

    char enc[PWD_ENC_MAX_LEN + 1];
    int enc_err = portal_encrypt_password(password, enc, sizeof(enc));
    if (enc_err != 0) {
        /* BUG-28：区分「密码过长」与一般加密失败，
           否则 54~64 字节密码永远只能看到误导性的「登录失败」 */
        if (enc_err == -2) {
            ESP_LOGE(TAG, "密码过长：明文最多 53 字节（RSA-512 上限）");
            if (msg && msg_len) {
                strlcpy(msg, "密码过长（最多 53 字节），请缩短后重试", msg_len);
            }
        } else {
            ESP_LOGE(TAG, "密码加密失败（%d）", enc_err);
        }
        return PORTAL_LOGIN_FAILED;
    }

    portal_open_index(w);

    portal_login_t last = PORTAL_LOGIN_NETERR;
    bool want_force = false;      /* 下一轮提交是否带 forceLogin=1（顶号） */
    for (int attempt = 0; attempt < 4; attempt++) {
        char code_id[64] = {0};
        char code[CAPTCHA_CHARS + 1] = {0};

        /* 置信度不够就换一张：取图是免费的，只有提交才消耗那一次机会。
           这样把"模型认错"的概率从 2.7% 压到接近 0。 */
        bool got = false;
        /* 换图时保留"最低位置信度最高"的那一张，而不是用最后一张兜底：
           取图免费、提交才消耗一次机会，所以多抓几张挑最自信的提交是纯赚。
           旧逻辑在全部偏低时用最后一张，等于拿最差的一张去赌，白丢提交机会。 */
        float best_cmin = -1.0f;
        char best_id[64] = {0};
        char best_code[CAPTCHA_CHARS + 1] = {0};
        for (int reroll = 0; reroll < CAPTCHA_REROLL_MAX; reroll++) {
            char tmp_id[64] = {0};
            char tmp_code[CAPTCHA_CHARS + 1] = {0};
            if (!fetch_captcha(tmp_id, sizeof(tmp_id), tmp_code, sizeof(tmp_code))) {
                vTaskDelay(pdMS_TO_TICKS(800));
                continue;
            }
            got = true;
            float cmin = s_last_conf[0];
            for (int i = 1; i < CAPTCHA_CHARS; i++) {
                if (s_last_conf[i] < cmin) {
                    cmin = s_last_conf[i];
                }
            }
            if (cmin > best_cmin) {
                best_cmin = cmin;
                strlcpy(best_id, tmp_id, sizeof(best_id));
                strlcpy(best_code, tmp_code, sizeof(best_code));
            }
            if (cmin >= CAPTCHA_CONF_MIN) {
                break;                    /* 够自信，提交 */
            }
            ESP_LOGW(TAG, "置信度 %.2f 偏低（第 %d 次换图），暂存 %s",
                     cmin, reroll + 1, tmp_code);
        }
        if (!got) {
            continue;
        }
        /* 提交挑出来的最优那张（前面已保证至少抓成功一张） */
        strlcpy(code_id, best_id, sizeof(code_id));
        strlcpy(code, best_code, sizeof(code));
        ESP_LOGI(TAG, "选图：最低位置信度 %.2f，提交 %s", best_cmin, code);

        if (want_force) {
            ESP_LOGW(TAG, "再次提交（forceLogin=1，新验证码 %s）", code);
        }
        ESP_LOGI(TAG, "提交登录：code=%s id=%.16s", code, code_id);
        last = submit_login_ex(user, enc, code, code_id, w, want_force, msg, msg_len);

        /* 门户回"已在线，是否继续操作？"：再发一次带 forceLogin=1 的请求，
           相当于在网页上点"继续"，把别的设备的会话顶掉，
           确保这台板子的 IP 真正被授权（否则会出现"账号在线但本机没网"）。 */
        if (last == PORTAL_LOGIN_ALREADY) {
            /* 验证码是一次性的：第一次提交（回"已在线"）已把它消耗掉，
               所以顶号必须重新取图、重新识别，不能用旧的 code。 */
            ESP_LOGW(TAG, "账号已在线，用门户的强制登录接口顶号");
            portal_login_t frc = portal_force_login(user, password, w, msg, msg_len);
            if (frc == PORTAL_LOGIN_OK) {
                ESP_LOGI(TAG, "强制登录成功，本机已授权");
                last = PORTAL_LOGIN_OK;
            } else {
                /* 【不再瞒成 ALREADY】顶号失败通常意味着本机没真正被授权
                   （账号在别处在线、本 IP 没放行）。以前这里记 ALREADY 收工，
                   上层 `ok = (OK || ALREADY)` 会当成成功，统计也不记失败，
                   结果"看起来登录成功、其实没网"，靠后续 204 探测才发现。
                   现在直接返回 FAILED，让上层走"注销→重登"兜底并计失败。
                   直接 return，避免再落到下面"首次失败补顶号"重复顶一次。 */
                ESP_LOGW(TAG, "强制登录未成功（%d），按失败处理，交给上层重试", frc);
                return PORTAL_LOGIN_FAILED;
            }
        }
        /* 注：曾试过"某一位改成 9"的候选，但实测门户验证码只出 0-8
           （用门户自身当预言机标注 150 张，含 9 的 0 张），已撤掉。 */
        if (last == PORTAL_LOGIN_CAPTCHA) {
            /* 把这次识别结果和执行次数打出来：
               如果是 model 认错，日志里看到的验证码就是错的答案，
               和网络失败（NETERR）能区分开。 */
            ESP_LOGW(TAG, "验证码被拒：识别为 %s（第 %d/4 次），换一张重试",
                     code, attempt + 1);
            continue;
        }
        /* 首次提交失败且不属于明确的鉴权/错误码（无 Errorcode），也尝试一次顶号：
           应对"账号在别处在线但门户只回普通失败"或残留会话导致本机未授权。 */
        if (last == PORTAL_LOGIN_FAILED && attempt == 0 &&
            (msg == NULL || strstr(msg, "Errorcode") == NULL)) {
            ESP_LOGW(TAG, "首次登录失败且非鉴权错误，尝试顶号一次");
            portal_login_t frc = portal_force_login(user, password, w, msg, msg_len);
            if (frc == PORTAL_LOGIN_OK) {
                ESP_LOGI(TAG, "补充顶号成功，本机已授权");
                last = PORTAL_LOGIN_OK;
            }
        }
        return last;
    }
    return last;
}
/* ---------------------------------------------------------------------------
 * 家族分派层（公用框架）
 *
 * 不再写死 switch：各家族在启动时把 portal_family_adapter_t 注册到
 * portal_profiles.c 的注册表里，这里只按 family 查表调用。
 *
 * 新增一所学校：
 *   1) portal_profiles.c 增加一条 profile；
 *   2) 该 family 已注册 -> 直接用；
 *   3) 新 family -> 实现 xxx_login() + 填 adapter + portal_family_register()，
 *      未注册前一定落进"无适配器"分支，明确失败，绝不冒充可用。
 * ------------------------------------------------------------------------- */
static int wlan_adapter_login(const portal_profile_t *pf,
                              const char *user, const char *password,
                              const void *wlan,
                              char *msg, size_t msg_len)
{
    (void) pf;
    return (int) portal_login_inner(user, password,
                                    (const portal_wlan_t *) wlan,
                                    msg, msg_len);
}

static const portal_family_adapter_t s_wlan_adapter = {
    .family = PORTAL_FAMILY_WLAN,
    .name   = "wlan",
    .login  = wlan_adapter_login,
};

/* ---------------------------------------------------------------------------
 * custom profile：任意学校兜底通道
 *
 * portal 组件不依赖 config_store，参数由 main / 串口 / 网页通过
 * portal_set_custom() 注入，内部只留一份副本。
 *
 * 判定顺序（避免"失败关键字里含成功关键字"这类坑）：
 *   1) 响应命中 fail 关键字 -> FAILED
 *   2) 响应命中 ok   关键字 -> OK
 *   3) 都没配/没命中     -> 用 generate_204 验证是否已放行
 * ------------------------------------------------------------------------- */
static char s_custom_url[192];
static char s_custom_method[8];
static char s_custom_body[512];
static char s_custom_ok[96];
static char s_custom_fail[96];
static portMUX_TYPE s_custom_lock = portMUX_INITIALIZER_UNLOCKED;

void portal_set_custom(const char *url, const char *method,
                       const char *body, const char *ok, const char *fail)
{
    portENTER_CRITICAL(&s_custom_lock);
    strlcpy(s_custom_url, url ? url : "", sizeof(s_custom_url));
    strlcpy(s_custom_method, (method && method[0]) ? method : "POST",
            sizeof(s_custom_method));
    strlcpy(s_custom_body, body ? body : "", sizeof(s_custom_body));
    strlcpy(s_custom_ok, ok ? ok : "", sizeof(s_custom_ok));
    strlcpy(s_custom_fail, fail ? fail : "", sizeof(s_custom_fail));
    portEXIT_CRITICAL(&s_custom_lock);

    ESP_LOGI(TAG, "custom 门户参数已更新（URL %s）",
             s_custom_url[0] != '\0' ? "已配置" : "未配置");
}

/* form-urlencode：只保留 unreserved（ALPHA / DIGIT / - _ . ~），其余 %XX。
   不编码的话，账号密码里的 & = + 空格 或中文会把表单结构撑坏。 */
static void url_encode_into(const char *s, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (s == NULL) { if (cap > 0) out[0] = '\0'; return; }
    for (const unsigned char *p = (const unsigned char *) s; *p != '\0'; p++) {
        unsigned char c = *p;
        bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.' || c == '~';
        if (keep) {
            if (o + 1 >= cap) { break; }
            out[o++] = (char) c;
        } else {
            if (o + 3 >= cap) { break; }
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0F];
        }
    }
    out[o] = '\0';
}

/* 把 {user} {pwd} {userip} {acip} {ssid} 展开；空间不足返回 false */
static bool custom_tpl_expand(const char *tpl, const char *user,
                              const char *pwd, const portal_wlan_t *w,
                              char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; tpl[i] != '\0'; ) {
        const char *rep = NULL;
        size_t skip = 0;

        if (strncmp(tpl + i, "{user}", 6) == 0) {
            rep = user != NULL ? user : "";  skip = 6;
        } else if (strncmp(tpl + i, "{pwd}", 5) == 0) {
            rep = pwd != NULL ? pwd : "";    skip = 5;
        } else if (w != NULL && strncmp(tpl + i, "{userip}", 8) == 0) {
            rep = w->wlan_user_ip;           skip = 8;
        } else if (w != NULL && strncmp(tpl + i, "{acip}", 6) == 0) {
            rep = w->wlan_ac_ip;             skip = 6;
        } else if (w != NULL && strncmp(tpl + i, "{ssid}", 6) == 0) {
            rep = w->ssid;                   skip = 6;
        }

        if (rep == NULL) {
            if (o + 1 >= cap) { return false; }
            out[o++] = tpl[i++];
            continue;
        }
        size_t n = strlen(rep);
        if (o + n >= cap) { return false; }
        memcpy(out + o, rep, n);
        o += n;
        i += skip;
    }
    out[o] = '\0';
    return true;
}

static int custom_adapter_login(const portal_profile_t *pf, const char *user,
                                const char *password, const void *wlan,
                                char *msg, size_t msg_len)
{
    (void) pf;

    char url[192], method[8], body[512], ok[96], fail[96];
    portENTER_CRITICAL(&s_custom_lock);
    strlcpy(url, s_custom_url, sizeof(url));
    strlcpy(method, s_custom_method, sizeof(method));
    strlcpy(body, s_custom_body, sizeof(body));
    strlcpy(ok, s_custom_ok, sizeof(ok));
    strlcpy(fail, s_custom_fail, sizeof(fail));
    portEXIT_CRITICAL(&s_custom_lock);

    if (url[0] == '\0') {
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "custom profile 未配置 URL（SET custom_url=...）");
        }
        ESP_LOGW(TAG, "custom profile 缺少 URL，拒绝登录");
        return PORTAL_LOGIN_NETERR;
    }

    char *form = malloc(2048);
    char *full = malloc(2304);
    char *resp = malloc(4096);
    if (form == NULL || full == NULL || resp == NULL) {
        free(form); free(full); free(resp);
        if (msg != NULL && msg_len > 0) { snprintf(msg, msg_len, "内存不足"); }
        return PORTAL_LOGIN_NETERR;
    }

    int ret = PORTAL_LOGIN_NETERR;
    resp[0] = '\0';

    char enc_user[256], enc_pwd[256];
    url_encode_into(user, enc_user, sizeof(enc_user));
    url_encode_into(password, enc_pwd, sizeof(enc_pwd));

    if (!custom_tpl_expand(body, enc_user, enc_pwd,
                           (const portal_wlan_t *) wlan, form, 2048)) {
        if (msg != NULL && msg_len > 0) { snprintf(msg, msg_len, "custom_body 模板过长"); }
        goto out;
    }

    bool is_get = (method[0] == 'G' || method[0] == 'g');
    if (is_get) {
        snprintf(full, 2304, "%s%s%s", url, strchr(url, '?') ? "&" : "?", form);
    } else {
        snprintf(full, 2304, "%s", url);
    }

    ESP_LOGI(TAG, "custom 登录：%s %s（表单 %u 字节）",
             is_get ? "GET" : "POST", full, (unsigned) strlen(form));

    size_t rlen = 0;
    int status = http_request(full, is_get ? HTTP_METHOD_GET : HTTP_METHOD_POST,
                              is_get ? NULL : form, is_get ? 0 : strlen(form),
                              false, resp, 4096, &rlen, NULL, 0);
    if (status <= 0) {
        if (msg != NULL && msg_len > 0) { snprintf(msg, msg_len, "custom 请求失败（%d）", status); }
        goto out;
    }

    if (fail[0] != '\0' && strstr(resp, fail) != NULL) {
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "custom 命中失败关键字：%.80s", resp);
        }
        ret = PORTAL_LOGIN_FAILED;
        goto out;
    }

    if (ok[0] != '\0' && strstr(resp, ok) != NULL) {
        if (msg != NULL && msg_len > 0) { snprintf(msg, msg_len, "custom 命中成功关键字"); }
        ret = PORTAL_LOGIN_OK;
        goto out;
    }

    /* 没配关键字或都没命中：用 204 探针确认真实放行，不猜 */
    int chk = http_request("http://connectivitycheck.platform.hicloud.com/generate_204",
                           HTTP_METHOD_GET, NULL, 0, false,
                           NULL, 0, NULL, NULL, 0);
    if (chk == 204) {
        if (msg != NULL && msg_len > 0) { snprintf(msg, msg_len, "custom 登录后 204 已放行"); }
        ret = PORTAL_LOGIN_OK;
    } else {
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "custom 未命中关键字且 204 未放行（HTTP %d）", chk);
        }
        ret = PORTAL_LOGIN_FAILED;
    }

out:
    free(form);
    free(full);
    free(resp);
    return ret;
}

static const portal_family_adapter_t s_custom_adapter = {
    .family = PORTAL_FAMILY_CUSTOM,
    .name   = "custom",
    .login  = custom_adapter_login,
};

static void portal_adapters_register_once(void)
{
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    portal_family_register(&s_wlan_adapter);
    portal_family_register(&s_custom_adapter);
}

static portal_login_t portal_family_login(const portal_profile_t *pf,
                                          const char *user, const char *password,
                                          const portal_wlan_t *w,
                                          char *msg, size_t msg_len)
{
    if (pf == NULL) {
        return PORTAL_LOGIN_NETERR;
    }

    portal_adapters_register_once();

    /* 验证码规格自检：profile 声明的位数必须和固件里的模型一致，
       否则模型输出根本对不上，宁可提前拒绝也不要刷无意义的失败。 */
    if (pf->captcha_required && pf->captcha_digits != 0 &&
        pf->captcha_digits != CAPTCHA_CHARS) {
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "验证码规格不匹配：profile %d 位 / 固件 %d 位（%s）",
                     (int) pf->captcha_digits, (int) CAPTCHA_CHARS, pf->id);
        }
        ESP_LOGE(TAG, "验证码位数不匹配，拒绝登录（profile %s）", pf->id);
        return PORTAL_LOGIN_NETERR;
    }

    const portal_family_adapter_t *ad = portal_family_lookup(pf->family);
    if (ad == NULL || ad->login == NULL) {
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "家族 %s 登录适配器未实现（profile %s）",
                     portal_profile_family_name(pf->family), pf->id);
        }
        ESP_LOGE(TAG, "家族 %s 无适配器，拒绝登录（profile %s）",
                 portal_profile_family_name(pf->family), pf->id);
        return PORTAL_LOGIN_NETERR;
    }

    return (portal_login_t) ad->login(pf, user, password, (const void *) w,
                                      msg, msg_len);
}

portal_login_t portal_login(const char *user, const char *password,
                            const portal_wlan_t *w,
                            char *msg, size_t msg_len)
{
    const portal_profile_t *pf = portal_profile_current();
    if (!portal_profile_ready(pf)) {
        /* 未实现的 profile 绝不能落到 TYUT 的字段上乱提交 */
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "profile %s 适配器未实现（%s）",
                     pf != NULL ? pf->id : "?",
                     pf != NULL && pf->note != NULL ? pf->note : "无说明");
        }
        ESP_LOGE(TAG, "profile %s 适配器未实现，拒绝登录",
                 pf != NULL ? pf->id : "?");
        return PORTAL_LOGIN_NETERR;
    }

    s_login_busy = true;
    portal_login_t r = portal_family_login(pf, user, password, w, msg, msg_len);
    s_login_busy = false;
    return r;
}

/* 仅测试：取一张验证码并本地识别，不提交登录。
   返回 0 成功；识别结果写 code，置信度写 conf。 */
int portal_captcha_test(char *code, size_t cap, float *conf)
{
    if (s_login_busy) {
        ESP_LOGW(TAG, "登录进行中，测试命令先别插队");
        return -4;
    }

    const portal_wlan_t *w = portal_last_wlan();
    if (w != NULL && w->wlan_ac_ip[0] != '\0') {
        if (portal_open_index(w) != 0) {
            ESP_LOGW(TAG, "open_index 失败，还是先试着取一张");
        }
    } else {
        ESP_LOGW(TAG, "还没有门户参数，直接试取验证码");
    }

    char id[64];
    ESP_LOGI(TAG, "抓一张验证码看看");
    bool ok = fetch_captcha(id, sizeof(id), code, cap);
    ESP_LOGI(TAG, "抓取结果 %d，识别=%s", (int) ok, ok ? code : "-");
    if (!ok) {
        return -3;
    }
    if (conf != NULL) {
        portENTER_CRITICAL(&s_captcha_snap_lock);
        for (int i = 0; i < CAPTCHA_CHARS; i++) {
            conf[i] = s_last_conf[i];
        }
        portEXIT_CRITICAL(&s_captcha_snap_lock);
    }
    return 0;
}
/* 测试用：把最近一次下载的验证码 PNG 交出去 */
const uint8_t *portal_last_captcha_png(size_t *len)
{
    portENTER_CRITICAL(&s_captcha_snap_lock);
    if (len) {
        *len = s_last_png_len;
    }
    portEXIT_CRITICAL(&s_captcha_snap_lock);
    return s_last_png;
}


/* 主循环用：查询并清除"DNS 解析失败"标记 */
bool portal_take_dns_failed(void)
{
    bool v = s_dns_failed;
    s_dns_failed = false;
    return v;
}


/* 供串口导出：最后一次登录响应原文 */
size_t portal_last_reply(const char **out)
{
    if (out) {
        *out = s_last_reply;
    }
    return s_last_reply_len;
}
