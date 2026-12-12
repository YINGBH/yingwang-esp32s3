#include "scale_scan.h"

#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static struct {
    bool     valid;
    bool     stable;
    int      weight_raw;
    int      imp_raw;
    uint8_t  res;
    uint8_t  unit;
    uint8_t  mac[6];
    int64_t  t_us;      /* 最近更新时刻 */
} s_last;

/* 解析一帧 15 字节的 OKOK C0 payload */
static bool parse_c0(const uint8_t *v, int vlen)
{
    if (vlen < 15 || v[0] != 0xC0) {
        return false;
    }
    int w   = (v[2] << 8) | v[3];
    int imp = (v[4] << 8) | v[5];
    uint8_t attr = v[8];

    portENTER_CRITICAL(&s_lock);
    s_last.valid      = true;
    s_last.stable     = (attr & 0x01) != 0;
    s_last.weight_raw = w;
    s_last.imp_raw    = imp;
    s_last.res        = (attr >> 1) & 0x03;
    s_last.unit       = (attr >> 3) & 0x03;
    memcpy(s_last.mac, v + 9, 6);
    s_last.t_us       = esp_timer_get_time();
    portEXIT_CRITICAL(&s_lock);
    return true;
}

bool scale_scan_feed_ad(const uint8_t *ad, int len)
{
    if (ad == NULL || len <= 0) {
        return false;
    }
    /* 遍历 AD 结构：[len][type][value...(len-1)] */
    int i = 0;
    while (i + 1 < len) {
        int alen = ad[i];
        if (alen == 0 || i + 1 + alen > len) {
            break;
        }
        uint8_t type = ad[i + 1];
        const uint8_t *val = ad + i + 2;
        int vlen = alen - 1;             /* 去掉 type 字节 */
        if (type == 0xFF && vlen >= 15 && val[0] == 0xC0) {
            if (parse_c0(val, vlen)) {
                return true;
            }
        }
        i += alen + 1;
    }
    return false;
}

bool scale_scan_get(scale_reading_t *out)
{
    if (out == NULL) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    bool valid = s_last.valid;
    if (valid) {
        out->valid      = true;
        out->stable     = s_last.stable;
        out->weight_raw = s_last.weight_raw;
        out->imp_raw    = s_last.imp_raw;
        out->res        = s_last.res;
        out->unit       = s_last.unit;
        memcpy(out->mac, s_last.mac, 6);
        int64_t now = esp_timer_get_time();
        out->age_ms = (now > s_last.t_us) ? (now - s_last.t_us) / 1000 : 0;
    }
    portEXIT_CRITICAL(&s_lock);
    return valid;
}

void scale_scan_clear(void)
{
    portENTER_CRITICAL(&s_lock);
    memset(&s_last, 0, sizeof(s_last));
    portEXIT_CRITICAL(&s_lock);
}

int scale_weight_x100(const scale_reading_t *r)
{
    if (r == NULL) {
        return 0;
    }
    int div = (r->res == 0) ? 10 : (r->res == 1 ? 1 : 100);  /* 计数里的“每单位” */
    /* kg = raw / div；返回 0.01kg：raw*100/div */
    return (r->weight_raw * 100) / div;
}

int scale_imp_x10(const scale_reading_t *r)
{
    if (r == NULL) {
        return 0;
    }
    return r->imp_raw;   /* 原始计数就是 0.1Ω */
}
