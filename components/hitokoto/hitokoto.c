#include "hitokoto.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"

#include "quotes_data.h"

static const char *TAG = "hitokoto";

/* 输出缓冲 96 字节、留 1 字节 NUL，最多 31 个纯汉字（31*3=93）；
   带标点时汉字数相应减少。HITO_MAX_CJK 不能超过 31。 */
#define HITO_MAX_CJK  31
/* 下游 esl_text_long[96] 缓冲，一言输出不能超过它，
   否则 strlcpy 会截掉尾部字符。fetch 内部按这个字节预算收口。 */
#define HITO_OUT_BYTES 96
#define HITO_BODY_MAX 4096

/* 说明：
   1) 走 HTTP（80）不走 HTTPS：这个网络里 443 会被重置；
   2) 先按域名请求；板子所在网络的 DNS 有时解析不出 v1.hitokoto.cn，
      再退到 Cloudflare 的 IP + Host 头（实测可用）。 */
#define HITO_HOST  "v1.hitokoto.cn"
#define HITO_PATH  "/?encode=text&charset=utf-8&c=d&c=i&c=k"
#define HITO_URL   "http://" HITO_HOST HITO_PATH

/* 兜底：仓库里的短句列表（一言语料摘的 80 句），走 GitHub raw */
#define HITO_QUOTES_URL \
    "https://raw.githubusercontent.com/YINGBH/yingwang-esp32s3/main/docs/quotes.txt"

static const char *FALLBACK_IPS[] = {
    "104.21.63.38",
    "172.67.169.115",
};

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} resp_ctx_t;

static esp_err_t http_event(esp_http_client_event_t *ev)
{
    resp_ctx_t *ctx = (resp_ctx_t *) ev->user_data;
    if (ctx == NULL) {
        return ESP_OK;
    }
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data && ev->data_len > 0) {
        size_t room = ctx->cap - 1 - ctx->len;
        size_t n = ((size_t) ev->data_len < room) ? (size_t) ev->data_len : room;
        if (n > 0) {
            memcpy(ctx->buf + ctx->len, ev->data, n);
            ctx->len += n;
            ctx->buf[ctx->len] = '\0';
        }
    }
    return ESP_OK;
}

/* 请求一次；host_header 非空时用它做 Host 头（IP 直连时用） */
static bool try_fetch(const char *url, const char *host_header, resp_ctx_t *ctx)
{
    ctx->len = 0;
    ctx->buf[0] = '\0';

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_event,
        .user_data = ctx,
        .timeout_ms = 12000,
        .keep_alive_enable = false,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* 兜底源是 https，不挂 CA 会握手失败（BUG-17） */
    };
    if (host_header) {
        cfg.host = host_header;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return false;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200 || ctx->len == 0) {
        ESP_LOGW(TAG, "请求失败 %s: %s (HTTP %d, %u 字节)",
                 url, esp_err_to_name(err), status, (unsigned) ctx->len);
        return false;
    }
    return true;
}


/* 保留的中文标点（必须在价签字库里，否则显示成 ?）：
   CJK_ALL 的 PUNCTUATION 与之对应。标点不计入 maxc 汉字上限。
   引号单独映射到弯引号，因为直引号 " 在字库里是半角 ASCII，16px 汉字格渲染会偏。 */
static bool keep_punct(uint32_t cp)
{
    switch (cp) {
    case 0xFF0C: case 0x3002: case 0xFF01: case 0xFF1F:  /* ，。！？ */
    case 0xFF1B: case 0xFF1A: case 0x3001:               /* ；：、 */
    case 0x300A: case 0x300B: case 0xFF08: case 0xFF09:  /* 《》（） */
    case 0x300C: case 0x300D: case 0x300E: case 0x300F:  /* 「」『』 */
    case 0x2026: case 0x2014: case 0xFF5E: case 0x00B7:  /* …—～· */
    case 0x201C: case 0x201D: case 0x2018: case 0x2019:  /* “ ” ‘ ’ */
        return true;
    default:
        return false;
    }
}

/* 从一行文本里挑出汉字 + 中文标点，汉字最多 maxc 个。
   标点保留原样（读起来能断句），但不计入汉字数上限；
   不在白名单里的字符（含半角标点、英文、emoji）跳过。 */
static int pick_cjk(const char *src, char *out, size_t cap, int maxc)
{
    /* 输出不能超过下游 48 字节缓冲；按 UTF-8 字符边界收口，不截半字 */
    if (cap > HITO_OUT_BYTES) {
        cap = HITO_OUT_BYTES;
    }
    size_t o = 0;
    int cjk = 0;
    const unsigned char *q = (const unsigned char *) src;
    while (*q && o + 3 < cap) {
        if (*q < 0x80) {
            q++;
            continue;
        }
        uint32_t cp = 0;
        int bytes = 0;
        if ((*q & 0xF0) == 0xE0 && q[1] && q[2]) {
            cp = ((uint32_t)(*q & 0x0F) << 12) | ((uint32_t)(q[1] & 0x3F) << 6) | (q[2] & 0x3F);
            bytes = 3;
        } else if ((*q & 0xF8) == 0xF0 && q[1] && q[2] && q[3]) {
            cp = ((uint32_t)(*q & 0x07) << 18) | ((uint32_t)(q[1] & 0x3F) << 12) |
                 ((uint32_t)(q[2] & 0x3F) << 6) | (q[3] & 0x3F);
            bytes = 4;
        } else if ((*q & 0xE0) == 0xC0 && q[1]) {
            cp = ((uint32_t)(*q & 0x1F) << 6) | (q[1] & 0x3F);
            bytes = 2;
        } else {
            q++;
            continue;
        }
        bool is_hanzi = (*q >= 0xE4 && *q <= 0xE9);
        if (is_hanzi && cjk >= maxc) {
            break;                     /* 汉字数到上限，连同后面的标点一起停 */
        }
        if (is_hanzi || keep_punct(cp)) {
            memcpy(out + o, q, bytes);
            o += bytes;
            if (is_hanzi) {
                cjk++;
            }
        }
        q += bytes;
    }
    out[o] = '\0';
    return cjk;
}

/* 200 也可能返回门户/网关的 HTML 错误页，别把里面的汉字当一言（BUG-59） */
static bool looks_like_html(const char *s)
{
    if (s == NULL) {
        return false;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    if (s[0] == '<') {
        return true;
    }
    return strcasestr(s, "<html") != NULL || strcasestr(s, "<!doctype") != NULL ||
           strcasestr(s, "<title") != NULL || strcasestr(s, "<body") != NULL;
}

bool hitokoto_fetch(char *out, size_t cap)
{
    if (out == NULL || cap < 8) {
        return false;
    }
    out[0] = '\0';

    /* 每次调用独立分配：原来的函数级 static s_body 会被并发任务互相覆盖（BUG-57） */
    char *body = (char *) malloc(HITO_BODY_MAX);
    if (body == NULL) {
        return false;
    }
    resp_ctx_t ctx = { .buf = body, .cap = HITO_BODY_MAX, .len = 0 };

    bool ok = try_fetch(HITO_URL, NULL, &ctx);
    if (!ok) {
        for (size_t i = 0; i < sizeof(FALLBACK_IPS) / sizeof(FALLBACK_IPS[0]) && !ok; i++) {
            char url[96];
            snprintf(url, sizeof(url), "http://%s%s", FALLBACK_IPS[i], HITO_PATH);
            ESP_LOGI(TAG, "改用 IP 重试：%s", FALLBACK_IPS[i]);
            ok = try_fetch(url, HITO_HOST, &ctx);
        }
    }
    if (!ok) {
        /* 官方接口不通（校园网到 Cloudflare 可能直接不可达），
           改用仓库里的短句列表：拉一份文本，随机挑一行 */
        ESP_LOGI(TAG, "官方接口不通，改拉仓库短句列表");
        ok = try_fetch(HITO_QUOTES_URL, NULL, &ctx);
        if (ok && !looks_like_html(body)) {
            int lines = 0;
            for (char *p = body; *p; p++) {
                if (*p == '\n') {
                    lines++;
                }
            }
            /* 末行没有换行符也算一行，否则它永远不会被选中（BUG-58） */
            if (body[0] != '\0' && body[ctx.len - 1] != '\n') {
                lines++;
            }
            int want = (int) (esp_random() % (uint32_t) (lines > 0 ? lines : 1));
            /* 随机到注释/空行/纯英文行时继续往后试，不要直接放弃（BUG-58） */
            for (int t = 0; t < lines; t++) {
                int idx = (want + t) % lines;
                char *p = body;
                for (int i = 0; i < idx && p; i++) {
                    p = strchr(p, '\n');
                    if (p) {
                        p++;
                    }
                }
                if (p == NULL) {
                    break;
                }
                char *nl = strchr(p, '\n');
                if (nl) {
                    *nl = '\0';
                }
                if (p[0] != '#' && p[0] != '\0') {
                    pick_cjk(p, out, cap, HITO_MAX_CJK);
                }
                if (nl) {
                    *nl = '\n';          /* 还原，下一轮还要继续遍历 */
                }
                if (out[0]) {
                    ESP_LOGI(TAG, "从中取到：%s", out);
                    free(body);
                    return true;
                }
            }
        }
        /* 连仓库也拿不到（DNS 被校园网过滤）：用固件内置的 80 句 */
        {
            const char *q = HITO_QUOTES[esp_random() % HITO_QUOTE_COUNT];
            pick_cjk(q, out, cap, HITO_MAX_CJK);
        }
        free(body);
        if (out[0]) {
            ESP_LOGI(TAG, "网络不通，用内置句子：%s", out);
            return true;
        }
        return false;
    }

    /* HTTP 200 也可能返回 HTML 错误页（门户拦截/GitHub 404），别当一言显示（BUG-59） */
    if (looks_like_html(body) || pick_cjk(body, out, cap, HITO_MAX_CJK) == 0) {
        ESP_LOGW(TAG, "一言响应无效（%u 字节），改用内置句子", (unsigned) ctx.len);
        const char *q = HITO_QUOTES[esp_random() % HITO_QUOTE_COUNT];
        pick_cjk(q, out, cap, HITO_MAX_CJK);
        bool got = out[0] != '\0';
        free(body);
        return got;
    }
    ESP_LOGI(TAG, "拿到一言：%s", out);
    free(body);
    return true;
}
