/*
 * WiFi STA 连接管理：连上后自动重连，掉线不会卡死
 */
#ifndef WIFI_STA_H
#define WIFI_STA_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化并开始连接，非阻塞。 */
esp_err_t wifi_sta_start(const char *ssid, const char *password);

/** 仅初始化 WiFi 驱动（分配 netif、esp_wifi_init/start），但暂不发起连接。
 *  用于夜间开机：跳过联网直接睡眠，之后 wifi_sta_power(true) 再真正连。 */
esp_err_t wifi_sta_start_no_connect(const char *ssid, const char *password);
void wifi_sta_set_static_ip(const char *ip);
esp_err_t wifi_sta_set_mac(const char *macstr);

/** 管理帧是否锁 1Mbps（抗干扰）；默认 true */
void wifi_sta_set_rate_1m(bool on);

/** 强制断开再连（手动重新认证） */
void wifi_sta_force_reconnect(void);
/** 硬重启：disconnect → stop → start → connect */
void wifi_sta_hard_restart(void);
/** 彻底重启 WiFi 驱动：disconnect → stop → deinit → init → start → connect。
 *  比 hard_restart 多走一次 esp_wifi_deinit/init，用于驱动卡死、反复 reason=2/203
 *  且普通重连无效的情况。异步执行，不阻塞调用者。 */
void wifi_sta_full_restart(void);
/** 夜间休眠：true=打开 WiFi，false=关掉 */
void wifi_sta_power(bool on);

/** 打印当前 DNS 服务器（诊断） */
void wifi_sta_dump_dns(void);

/** 重新应用 DNS 服务器 */
void wifi_sta_reapply_dns(void);

/**
 * 拿到 IP 后是否需要重设 DNS（取走即清零）。
 *
 * 为什么不让事件回调直接设：那段跑在 sys_evt 任务里，
 * esp_netif_set_dns_info 每次都是一次跨任务 IPC，会把事件任务的栈吃光。
 * 主循环里判一下这个标志再调 wifi_sta_reapply_dns() 就行。
 */
bool wifi_sta_take_dns_dirty(void);
/** 换下一个候选 DNS（路由器→阿里→腾讯→114→百度） */
void wifi_sta_dns_rotate(void);
/** 当前正在用的 DNS 名称 */
const char *wifi_sta_dns_name(void);
/** 直接指定候选序号（0=路由器） */
void wifi_sta_dns_set(int idx);

/** 是否已拿到 IP。 */
/**
 * 换 WiFi 配置后重连（网页后台改密码时用）。
 * 不会重新初始化 WiFi 驱动，可以反复调用。
 */
esp_err_t wifi_sta_reload(const char *ssid, const char *password);

bool wifi_sta_connected(void);

/** 信号强度，未连接返回 0。 */
int8_t wifi_sta_rssi(void);

/** 已连接时返回当前 SSID，否则返回空串。 */
const char *wifi_sta_ssid(void);

/** 已连接时返回本机 IP 字符串，否则返回空串。 */
const char *wifi_sta_ip(void);

/**
 * 目标热点在不在附近，返回信号强度（dBm）。
 *
 * 扫描会抢占射频：STA 正在关联时扫一把，会把握手打断（表现为 reason=203）。
 * 所以下面三个值有专门语义，调用方**不能**把 -126/-125 也当成"不在附近"：
 */
#define WIFI_RSSI_ABSENT   (-127)  /**< 扫到了，但确实没有这个 SSID */
#define WIFI_RSSI_UNKNOWN  (-126)  /**< 扫描没成功，结论未知 */
#define WIFI_RSSI_BUSY     (-125)  /**< 正在关联，这次不扫 */
int8_t wifi_sta_target_rssi(const char *ssid);

/** 主动扫描全部 AP：内部临时暂停自动重连，扫完自动恢复连接。
 *  out/max 为结果缓冲；*total 返回扫到的总数（可能 > max）。返回 ESP_OK 表示扫描成功。 */
esp_err_t wifi_sta_scan_all(wifi_ap_record_t *out, uint16_t max, uint16_t *total);
/** 是否正在执行主动扫描（主循环据此避免同时重连，防止互相打断） */
bool wifi_sta_scanning(void);

/** 最近一次断连的 reason 码（0 = 一直连着，-1 = 还没断过）。
 *  reason=201 才代表 NO_AP_FOUND（真的不在附近）；
 *  203/204/15/8 都是"AP 在附近但没连上"。 */
int wifi_sta_last_reason(void);

/** 连续失败次数（reason=15 握手超时等场景用于触发驱动彻底重启） */
int wifi_sta_fail_streak(void);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_STA_H */