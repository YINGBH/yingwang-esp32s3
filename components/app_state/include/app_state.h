/*
 * 全局运行状态
 *
 * 主程序和网页后台是两个任务，需要一个地方放共享状态：
 *   - 当前状态（已认证/登录中/失败…）和一行详情
 *   - 网页发来的动作请求（重试登录、重连 WiFi、重启）
 *   - 最近日志环形缓冲（网页上能看日志，不用接串口）
 */
#ifndef _APP_STATE_H_
#define _APP_STATE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    APP_ST_BOOT = 0,
    APP_ST_WIFI,
    APP_ST_PROBE,
    APP_ST_LOGIN,
    APP_ST_ONLINE,
    APP_ST_NOWIFI,
    APP_ST_ERROR,
    APP_ST_WAIT,
    APP_ST_NIGHT,  /* 夜间休眠：关 WiFi / 只显示时间 */
} app_state_t;

/* 网页请求的动作 */
enum {
    APP_ACT_NONE      = 0,
    APP_ACT_RETRY     = 1 << 0,   /* 立刻重新探测/登录 */
    APP_ACT_RECONNECT = 1 << 1,   /* 断开重连 WiFi（配置改过时用） */
    APP_ACT_REBOOT    = 1 << 2,   /* 重启板子 */
    APP_ACT_REDRAW    = 1 << 3,   /* 立刻重画屏幕（换了背景图之后用） */
    /* 用户显式点了「重连 WiFi」：即使当前连着也要断开重连。
       不能和 APP_ACT_RECONNECT 合并——那个是"配置改过"，凭据没变时
       会被 reload 的去抖挡掉（表现为点了没反应）。 */
    APP_ACT_WIFI_FORCE = 1 << 4,
};

void app_state_init(void);

/** 主程序设置状态。detail 可以为 NULL */
void app_state_set(app_state_t st, const char *detail);

/** 读取状态，返回状态码，detail 拷贝到调用者缓冲 */
app_state_t app_state_get(char *detail, size_t cap);

/** 状态的中文名和颜色（网页和屏幕共用一套措辞） */
const char *app_state_name(app_state_t st);
const char *app_state_color(app_state_t st);

/** 开机以来运行了多少秒 */
uint32_t app_state_uptime_s(void);

/* ── 启动统计（跨重启持久化） ─────────────────────
 * 目的不是"修好"偶发崩溃，而是把它变成可测量的数字：
 * 串口 GET / 网页里能看到"第 N 次启动、累计异常 M 次、上次异常原因"。
 * 只统计真异常（panic / 看门狗 / 掉电 / CPU 锁死），
 * USB 复位、软复位、上电这些正常重启不算，否则插拔一次 USB 就污染数据。
 */
const char *app_reset_text(int reason);
void app_bootlog_init(void);
void app_bootlog_get(uint32_t *boots, uint32_t *abn, int *last_reason);
void app_bootlog_clear(void);

/* ── 联网/登录事件（跨重启保留最近 8 条） ─────────
 * 解决"早上 6 点到底登没登录"这类问题：串口日志是 100 行环形缓冲，
 * 插电时每 15 秒一条探测，只够 25 分钟，6 点的记录早被冲掉。
 * 这里只记关键节点（开网/上线/登录成功/登录失败/掉线），量很小，
 * 写 NVS 不会磨损，跨重启还能查。
 */
enum {
    APP_EVT_ONLINE = 0,     /* 探测 204 判定在线（没有提交门户登录） */
    APP_EVT_LOGIN_OK,       /* 门户登录成功 */
    APP_EVT_LOGIN_FAIL,     /* 门户登录失败（code=portal_login_t） */
    APP_EVT_DROP,           /* WiFi 掉线 */
    APP_EVT_NET_ON,         /* 早上 6 点重新开网 */
    APP_EVT_NET_OFF,        /* 夜里关网 */
    APP_EVT_KIND_NUM
};

const char *app_evt_name(uint8_t kind);
/** 记一条事件。code 含义随 kind，登录失败时是 portal_login_t */
void app_evt_add(uint8_t kind, uint8_t code);
/** 把最近的事件格式化成若干行 JSON，返回条数；cap 不够就截断 */
int app_evt_dump(char *out, size_t cap);
void app_evt_clear(void);

/* ── 网页发来的动作 ───────────────────────────── */
void app_state_request(uint32_t actions);

/** 主程序取走动作标志（取走即清零） */
uint32_t app_state_take_actions(void);

#endif  // _APP_STATE_H_
