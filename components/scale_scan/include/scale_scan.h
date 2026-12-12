/*
 * scale_scan —— 体脂秤 BLE 广播解析（芯海 OKOK C0 广播，AM-D6 等）
 *
 * 体脂秤是「广播型」设备：平时不发，人站上去的几秒才广播明文帧。
 * 本模块不解蓝牙连接，只在 GAP 扫描回调里被动解析 Manufacturer Data。
 *
 * 帧格式（Manufacturer Specific Data，AD type 0xFF 之后 15 字节）：
 *   [0]=0xC0 特征  [1]=计数  [2..3]=体重(u16 BE)  [4..5]=阻抗(u16 BE)
 *   [6..7]=保留(0A 11)  [8]=属性位  [9..14]=MAC
 *   属性位：bit0 稳定；bit1..2 分辨率(0=/10,1=/1,2=/100)；bit3..4 单位(0=kg,1=斤,2=lb,3=st+lb)
 *
 * 说明：体重/阻抗是秤直接给的；体脂率等由 App 用体重+阻抗+身高年龄性别另行估算，
 * 广播里没有，这里也不伪造。
 */
#ifndef SCALE_SCAN_H
#define SCALE_SCAN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     valid;       /* 有没有采到过数据 */
    bool     stable;      /* 秤标志位：读数已稳定 */
    int      weight_raw;  /* 原始体重计数（按 res 换算） */
    int      imp_raw;     /* 原始阻抗计数（×0.1Ω） */
    uint8_t  res;         /* 0=/10  1=/1  2=/100 */
    uint8_t  unit;        /* 0=kg 1=斤 2=lb 3=st+lb */
    uint8_t  mac[6];
    int64_t  age_ms;      /* 距最近一次更新的毫秒数 */
} scale_reading_t;

/* 喂入一段原始 BLE AD 结构（d->data / length_data）。解析到体脂秤帧返回 true。 */
bool scale_scan_feed_ad(const uint8_t *ad, int len);

/* 取最近一次读数（拷贝快照）。没有数据返回 false。 */
bool scale_scan_get(scale_reading_t *out);

void scale_scan_clear(void);

/* 换算：体重 0.01kg（如 7595 -> 7595 表示 75.95kg 时用 x100=7595）；
   阻抗 0.1Ω。用整数避免浮点。 */
int scale_weight_x100(const scale_reading_t *r);
int scale_imp_x10(const scale_reading_t *r);

#ifdef __cplusplus
}
#endif
#endif /* SCALE_SCAN_H */
