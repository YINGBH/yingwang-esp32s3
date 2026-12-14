/**
 * 联通校园宽带自动登录 · ESP32-S3（Nologo 星智 1.54 寸屏）
 *
 * 全本地运行：WiFi → 探测劫持 → 抓 AC 参数 → 取验证码 → 本地识别
 *           → RSA 加密 → 提交登录 → 循环守护
 *
 * 12 屏可翻页，UP/DOWN 切换（另有模型页/验证码页只在特定时机占用）：
 *   1. 状态：WiFi、IP、信号、门户
 *   2. 信息：时间、日期、天气、在线时长、重连次数、流量
 *   3. 时钟：整屏时间，支持背景图
 *   4. 日历：月视图 + 节假日
 *   5. 诊断：板载日志滚动（最近若干条 ESP_LOG，环里取）
 *   6. 系统：版本、运行时长、内存、复位原因、芯片、SSID/IP/信号、账号、AC、模型
 *   7. 价签 / 8. 倒计时 / 9. 秒表 / 10. 作息 / 11. 统计 / 12. 追踪标签扫描
 *   （隐藏：13. 模型信息，只能从状态页长按 BOOT 进）
 *
 * BOOT：立即重试；验证码上屏时按 BOOT = 这张识别错了，换一张
 */

#include "esp_attr.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include <time.h>
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_clk_tree.h"
#include "esp_chip_info.h"
#include "esp_image_format.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"

#include "app_config.h"

#include "wifi_sta.h"
#include "portal_client.h"
#include "portal_profiles.h"

#include "bsp_display.h"
#include "bsp_power.h"
#include "bsp_buttons.h"
#include "audio_level.h"
#include "time_weather.h"
#include "qrcodegen.h"
#include "hitokoto.h"
#include "app_state.h"
#include "config_store.h"
#include "esl_ble.h"
#include "webui.h"
#include "screen_bg.h"
#include "calendar.h"
#include "lunar.h"
#include "calendar_remote.h"
#include "usb_console.h"
#include "captcha_loader.h"
#include "stats.h"
#include "netstats.h"
#include "tracker_scan.h"
#include "scale_scan.h"
#include "vendor_icons.h"
#include "type_icons.h"
#include "beep.h"
#include "logring.h"

#define BTN_SCAN_MODE 0   /* 1=按键扫描诊断固件 */
static const char *TAG = "main";
#define FW_AUTHOR "YING"            /* 作者签名 */

/* ------------------------------------------------------------------ 状态 */

typedef enum {
    ST_BOOT, ST_WIFI, ST_PROBE, ST_LOGIN, ST_ONLINE, ST_NOWIFI, ST_ERROR,
    ST_NIGHT = APP_ST_NIGHT   /* 与 app_state.h 对齐：夜间休眠显示"睡眠模式" */
} state_t;

typedef enum {
    SC_STATUS = 0, SC_INFO, SC_CLOCK, SC_CALENDAR, SC_DIAG, SC_SYS, SC_ESL,
    SC_TIMER,            /* 倒计时：BOOT 确认，UP/DN 加减 1 分钟 */
    SC_STOPWATCH,        /* 秒表：BOOT 开始/暂停，UP 归零，DN 翻页 */
    SC_ALARMS,           /* 作息页：显示 4 个闹钟 + 倒计时 + 秒表（只读汇总） */
    SC_STATS,            /* 统计页：每天登录成功/失败、连续成功天数 */
    SC_TRACKER,          /* 扫描页：手动扫一次 BLE 追踪标签 */
    SC_WEATHER,          /* 天气页：当前天气 + 3 天预报 */
    SC_QR,               /* 二维码页：WiFi / 仓库，短按 BOOT 切换 */
    SC_WEB,              /* 网页页：长按 BOOT 启停板载网页，启动后暂停其它后台 */
    SC_WEIGHT,           /* 体重页：体脂秤 BLE 广播读数（体重/阻抗） */
    /* DDL / 课表已弃用：保留枚举只为旧数据兼容，不进翻页循环、不可跳转 */
    SC_DDL,
    SC_TT,

    SC_MODEL,            /* 验证码模型信息：不进翻页循环，只能状态页长按 BOOT 进 */
    SC_CAPTCHA,          /* 不是可循环页面，登录时临时占用 */
    SC_ALARM,            /* 闹钟响铃页：不进翻页循环 */
    SC_COUNT
} screen_t;

/* UP/DOWN 只在前面这几屏之间循环（不含模型页和验证码页）。
   模型页是"隐藏页"，只从状态页长按 BOOT 进入。 */
#define SC_CYCLABLE SC_DDL

/* 跨任务共享，都是单字节/单字写入，不需要锁 */
static volatile int      s_state = ST_BOOT;
static int64_t now_ms(void);            /* 前置声明 */
static volatile int      s_screen = SC_CLOCK;
static volatile bool     s_web_mode = false;   /* 网页专注模式：暂停其它后台，只留 WiFi+网页 */
static bool               s_stats_drawn = false;
/* 按键推送倒计时：0 = 没有待执行的推送，否则到点再推 */
static int64_t           s_esl_push_at_ms = 0;
static bool              s_esl_push_test_card = false;

/* 时钟页增量刷新 + 长按状态（本次误删后补回） */
static bool              s_clock_full = false;
static int               s_clock_second = -1;
static bool              s_clock_invalid_drawn = false;   /* "对时中"只画一次 */
static char              s_clock_date_last[64] = { 0 };   /* 上次画的日期行 */
/* 顶部元素的签名：没变就不重画，免得每帧把脏区撑到屏幕顶部 */
static uint16_t          s_clock_bar_color = 0xFFFF;
static uint32_t          s_clock_wx_sig = 0;

static volatile bool     s_ui_freeze = false;   /* 截图用：暂停界面刷新 */
/* 开机阶段：动画 + 连接 WiFi + 首次认证还没走完时，UI 任务不许画界面，
   否则主界面会提前盖掉开机动效（用户要求"必须等 WiFi 连完再进主界面"） */
static volatile bool     s_boot_phase = true;
static volatile bool     s_force_auth = false;  /* 强制走一次门户认证 */
static volatile bool     s_portal_auth = true;  /* 是否做门户认证（板子负责这天打一次卡） */
static int s_last_login_day = 0;   /* 上次完成每日登录的日期，20261103 这种 */
static int s_esl_push_day = 0;     /* 上次推墨水屏的日期 */
/* 已经推到价签的"天气版本"。天气晚于每日推送到达时，
   count 会变大 → 作废今日标记重推一次，避免价签永久停在"暂无天气"。 */
static int64_t  s_esl_try_ms = 0;   /* 上次尝试推墨水屏的时间 */
/* 每日一言：记录上次换句子的日期，避免同一天重复拉。
   任务在后台跑（HTTP 吃栈），主循环等它完成再推送，保证推上去的是新句子。
   done_day 用日期做"完成"标志（0=未完成）：任务在临界区里一次写入，
   主循环只读这一个变量，避免 running/done 两个 bool 在双核上的竞态窗口。 */
static int              s_daily_hito_day = 0;
static int              s_daily_hito_done_day = 0;
static volatile bool    s_daily_hito_running = false;
static portMUX_TYPE     s_daily_hito_lock = portMUX_INITIALIZER_UNLOCKED;
static int s_stuck_cnt = 0;        /* 有 IP 但完全不通的连续次数 */
static int64_t s_last_ok_probe_ms = 0;  /* 上次探测成功的时间 */
static int64_t s_last_net_ok_ms = 0;    /* 上次"外网确实通"（探测到门户或已在线） */
static bool s_net_was_down = false;     /* 刚经历过"有 IP 但外网不通"，用于恢复时清退避 */
static int64_t s_last_dns_fix_ms = 0;   /* 上次重设 DNS 的时间 */
static int s_dns_fail_n = 0;            /* DNS 连续失败次数（决定退避档位） */
static int64_t s_online_since_ms = 0;  /* 本次进入"已认证"的时刻 */
static int               s_boot3_cnt = 0;      /* 状态页连按 BOOT 计数 */
static int64_t           s_boot3_ms = 0;       /* 上次按的时间 */
static int               s_bl_level = -1;       /* 当前背光（夜间调暗用） */
static bool               s_was_online = false;          /* 上次探测是不是在线 */
static int64_t            s_last_ok_ms = 0;             /* 上次记认证成功的时间 */
/* 已知"这轮再怎么探也没用"（非认证时段 / 关掉了自动登录 / 退避中）。
   这些分支不增加 fail_streak，于是下一轮又会被 set_state(ST_PROBE) 盖成"检测中"，
   屏幕就在"检测中"和"非认证时段"之间来回闪，看着像永远卡在检测中。
   置上这个标记后，探测期间保留上一次的错误状态。 */
static bool               s_hold_state = false;

/* ---- 语音备忘（录音） ----------------
   板端只有 audio_rec_* 这套采集 API，没有落到 flash、也没有对应的串口命令；
   网页上的录音面板因此已移除（见 docs/踩坑记录.md）。这里不再定义录音长度常量。 */

/* ---- 闹钟 ---------------- */
/* 定时推送价签（每天中午一次）：默认关闭。
   联网后 30 秒的每日刷屏已经会真推，多推一次只会多一次
   BLE 抢射频导致的 WiFi 掉线。需要时改成 1 即可恢复。 */
#define ENABLE_PERIODIC_ESL_PUSH 0

/* ---- 防残影 ---------------- */
/* 亮屏时每隔这么多分钟把整屏翻转刷新一次（0 = 关闭）。
   IPS 面板固定显示同一幅高对比画面会留下"鬼影"，而且**切页也不会消失**——
   这是面板特性，固件能做的只有：定期整体翻转 + 熄屏时把画面清掉。 */
#ifndef ANTI_STICK_MIN
#define ANTI_STICK_MIN 30
#endif

#define ALARM_MAX 4
typedef struct {
    uint8_t hour, min;
    uint8_t mask;      /* bit0=周一 … bit6=周日；0 表示每天 */
    bool    en;
} alarm_t;
static alarm_t  s_alarms[ALARM_MAX];
static volatile bool s_alarm_ringing = false;
static int64_t  s_alarm_last_min = -1;   /* 上次触发的 "YYYYMMDD*1440+分钟"，防重复且跨天不失效 */

/* ---- 倒计时 ---- */
static int      s_timer_state = 0;    /* 0=设置 1=运行 2=暂停 3=到点 */
static int      s_timer_min = 5;      /* 设定分钟数 */
static int64_t  s_timer_end_ms = 0;   /* 运行时的结束时刻 */
static int64_t  s_timer_left_ms = 0;  /* 暂停/到点时剩下的毫秒 */

/* ---- 秒表（独立页）---- */
static bool     s_sw_running = false;
static int64_t  s_sw_start_ms = 0;    /* 本次开始时刻 */
static int64_t  s_sw_base_ms = 0;     /* 暂停前累计的毫秒 */

/* ---- 声控提醒 ---- */
static volatile bool s_noise_alert = false;   /* 正在提醒"环境很吵" */
static int64_t  s_noise_until_ms = 0;         /* 提醒持续到这个时刻 */
#define NOISE_PCT      70        /* 电平超过 70% 算吵 */
#define NOISE_HOLD_MS  5000      /* 连续 5 秒才提醒 */
#define NOISE_SHOW_MS  30000     /* 提醒显示 30 秒 */
/* 夜间省电分两段：
   22:00~06:00 关 WiFi 并强制息屏（背光全关）；
06:00~07:30 开 WiFi 做早间认证，屏幕低亮 10% 只显示 HH:MM；
    07:30 后恢复正常显示。 */
static volatile bool     s_night_idle = false;
static volatile bool     s_sleep_screen_off = false; /* 22:00~06:00：强制息屏 */
static volatile bool     s_morning_lite = false;     /* 06:00~07:30：大字时间 */

/* 极简省电显示：
   - 背光压到 NIGHT_LITE_BL(10)，黑底只画 HH:MM，不画状态栏/天气/日期/角标
   - 30 秒查一次、只在分钟变化时才刷屏（正常时钟页是 150ms 一查）
   - 任意按键临时唤醒 60 秒看正常页面，到点自动回到极简时钟
   req 由 night_wifi_task 写，on/渲染只在 ui_task 里做，避免跨任务碰帧缓冲 */
#define NIGHT_LITE_BL        10
#define NIGHT_LITE_WAKE_MS   (60LL * 1000)
static volatile bool     s_night_lite_req = false;   /* 兼容旧路径：该不该开极简模式 */
static volatile bool     s_night_lite_on = false;    /* UI 侧：当前是否已生效 */
static bool              s_night_lite_dirty = true;  /* 需要整屏清一次 */
static int               s_night_lite_min = -1;     /* 上次画的分钟数 */
static int               s_night_lite_pending_bl = -1; /* >=0：下一帧 flush 后才设这个背光，避免旧画面被点亮 */
static volatile int64_t  s_night_lite_wake_ms = 0;  /* 临时唤醒截止时刻，0 = 无 */
/* 按键任务(优先级4)和 UI 任务都会读写 wake_ms；32 位 MCU 上 int64_t 不是原子操作，
   撕裂成极大值会让整夜都回不到极简，必须进临界区。 */
static portMUX_TYPE s_night_lite_mux = portMUX_INITIALIZER_UNLOCKED;

static inline void night_lite_wake_set(int64_t t)
{
    portENTER_CRITICAL(&s_night_lite_mux);
    s_night_lite_wake_ms = t;
    portEXIT_CRITICAL(&s_night_lite_mux);
}

static inline int64_t night_lite_wake_get(void)
{
    portENTER_CRITICAL(&s_night_lite_mux);
    int64_t v = s_night_lite_wake_ms;
    portEXIT_CRITICAL(&s_night_lite_mux);
    return v;
}

static bool              render_night_lite(void);   /* 返回：这一帧是否真的动了屏 */
static volatile int      s_boot_pressed = 0;
/* 最近一次登录用的 AC，系统页显示 */
static char              s_last_ac[48] = "";

/* 离线多久就重启（连不上 WiFi 时的自愈） */
#define OFFLINE_REBOOT_MS  (5LL * 60 * 1000)   /* 实测按复位就能恢复，5 分钟连不上直接重启 */

/* ---- 电源管理状态（ui_task 和按键回调都要用，放在前面）---- */
static volatile int64_t s_last_input_ms = 0;   /* 最近一次按键时刻 */
/* 32 位 MCU 上 int64_t 读写非原子；按键回调任务、batt_low_tick(app_main)、
   pm_tick(UI) 三处都会碰它，撕裂会让空闲判断偶尔误熄屏。统一走临界区。 */
static portMUX_TYPE s_last_input_mux = portMUX_INITIALIZER_UNLOCKED;

static inline void last_input_set(int64_t t)
{
    portENTER_CRITICAL(&s_last_input_mux);
    s_last_input_ms = t;
    portEXIT_CRITICAL(&s_last_input_mux);
}

static inline int64_t last_input_get(void)
{
    portENTER_CRITICAL(&s_last_input_mux);
    int64_t v = s_last_input_ms;
    portEXIT_CRITICAL(&s_last_input_mux);
    return v;
}
static bool             s_dimmed = false;        /* 背光已降到 30% */
static volatile bool    s_screen_off = false;  /* 当前是否息屏 */
/* 息屏但背光没关（off_bright > 0 的低亮度常显）：画面要继续更新，
   否则时钟会冻在熄屏那一刻 */
static bool             s_aod = false;
static volatile bool    s_force_redraw = false;/* 唤醒后整屏重画 */
static void alarm_tick(void);      /* 前置声明 */
static void pm_tick(void);
static void pm_wake(void);   /* 和 portal_wlan_t.wlan_ac_ip 同宽 */
static char              s_detail[40] = "";

/* ------------------------------------------------------------------ 工具 */

static const char *state_text(int st, uint16_t *color)
{
    switch (st) {
    case ST_BOOT:   *color = TH_INFO;   return "启动";
    case ST_WIFI:   *color = TH_ACCENT; return "连接中";
    case ST_PROBE:  *color = TH_ACCENT; return "检测中";
    case ST_LOGIN:  *color = COLOR_ORANGE; return "登录中";
    case ST_ONLINE: *color = TH_OK;  return "已认证";
    case ST_NOWIFI: *color = TH_WARN;    return "未连接";
    case ST_ERROR:  *color = TH_WARN;    return "失败";
    case ST_NIGHT:  *color = COLOR_SLEEP; return "睡眠模式";
    default:        *color = TH_DIM;   return "就绪";
    }
}

static void set_state(int st, const char *detail)
{
    s_state = st;
    if (detail != NULL) {
        snprintf(s_detail, sizeof(s_detail), "%s", detail);
    }
    /* 屏幕和网页共用同一套状态措辞 */
    app_state_set((app_state_t) st, detail);
}

static int text_w(const char *s, uint8_t scale)
{
    return bsp_display_text_width(s, scale);
}

/* 顶部标题条：左边标题，右边状态灯 */
/* ---------------- 电池续航估算 ----------------
   板子没有电池电压 ADC（只有充电检测脚），所以只能用"时间"推算：
   - 电池供电：s_batt_used_s 按真实时间累加
   - 充电中：按约 2 小时充满的速度回补（12 倍速）
   剩余 = batt_est_hours(默认 2) - 已用。到 0 就显示 0。
   每 5 分钟把已用时间写回 NVS，重启不丢。 */
#define BATT_DEFAULT_HOURS  2       /* 200mAh 电池：0.9*200/100mA ≈ 1.8 小时 */
#define BATT_CHARGE_RATE    12      /* 充电时每 1 秒回补 12 秒 */
#define BATT_SAVE_STEP_S    300

static int32_t s_batt_used_s = -1;   /* -1 = 还没从配置里读过 */
static int32_t s_batt_saved_s = 0;
static int64_t s_batt_last_us = 0;

static void batt_model_tick(void)
{
    const app_settings_t *cfg = config_store_get();
    if (s_batt_used_s < 0) {
        s_batt_used_s = (int32_t) cfg->batt_used_min * 60;
        s_batt_saved_s = s_batt_used_s;
    }

    int64_t now = esp_timer_get_time();
    if (s_batt_last_us == 0) {
        s_batt_last_us = now;
        return;
    }
    int64_t dt = (now - s_batt_last_us) / 1000000;   /* 秒 */
    if (dt <= 0) {
        return;
    }
    s_batt_last_us = now;

    if (bsp_power_is_charging()) {
        s_batt_used_s -= (int32_t) (dt * BATT_CHARGE_RATE);
        if (s_batt_used_s < 0) {
            s_batt_used_s = 0;
        }
    } else {
        s_batt_used_s += (int32_t) dt;
    }

    /* 每 5 分钟落盘一次，别把 flash 写爆 */
    if (s_batt_used_s - s_batt_saved_s >= BATT_SAVE_STEP_S ||
        s_batt_saved_s - s_batt_used_s >= BATT_SAVE_STEP_S) {
        app_settings_t copy = *cfg;
        copy.batt_used_min = (uint16_t) (s_batt_used_s / 60);
        if (config_store_save(&copy) == ESP_OK) {
            s_batt_saved_s = s_batt_used_s;
        }
    }
}

/* 电池供电时算「预计还剩多久」，充电中返回 false（不显示） */
static bool batt_estimate_text(char *out, size_t cap)
{
    if (bsp_power_is_charging()) {
        return false;
    }
    const app_settings_t *cfg = config_store_get();
    int32_t total_h = cfg->batt_est_hours ? cfg->batt_est_hours : BATT_DEFAULT_HOURS;
    int32_t total_s = total_h * 3600;
    int32_t used = s_batt_used_s < 0 ? 0 : s_batt_used_s;
    int32_t left = total_s - used;
    if (left < 0) {
        left = 0;
    }
    int32_t h = left / 3600, m = (left % 3600) / 60;
    if (h > 0) {
        snprintf(out, cap, "剩 %ld时%02ld分", (long) h, (long) m);
    } else {
        snprintf(out, cap, "剩 %ld分", (long) m);
    }
    return true;
}

/* 探测间隔：电池供电时用配置的 probe_sec（默认 120 秒，省电）；
   插电时仍用 APP_CHECK_INTERVAL_S（15 秒），保证网页/推送响应快。 */
static int check_interval_s(void)
{
    const app_settings_t *c = config_store_get();
    int plugged_too = c->probe_plugged;
    bool charging = bsp_power_is_charging();
    if (!charging || plugged_too) {
        int sec = c->probe_sec ? c->probe_sec : 120;
        if (sec >= 10) {
            return sec;
        }
    }
    return APP_CHECK_INTERVAL_S;
}

/* 低电量：剩余时间 ≤ batt_low_min（默认 15 分钟）且没在充电 */
static bool batt_low_active(void)
{
    if (bsp_power_is_charging()) {
        return false;
    }
    const app_settings_t *c = config_store_get();
    int32_t th_min = c->batt_low_min ? c->batt_low_min : 15;
    int32_t total_h = c->batt_est_hours ? c->batt_est_hours : BATT_DEFAULT_HOURS;
    int32_t used = s_batt_used_s < 0 ? 0 : s_batt_used_s;
    int32_t left = total_h * 3600 - used;
    return left <= th_min * 60;
}

static bool    s_low_warned = false;      /* 已经提醒过（避免反复响） */
static int64_t s_low_beep_end_ms = 0;     /* 这次响铃到什么时候 */

/* 进入低电量时响几声（600ms），离开时复位标志 */
static void batt_low_tick(void)
{
    const app_settings_t *c = config_store_get();
    int64_t now = esp_timer_get_time() / 1000;

    if (s_low_beep_end_ms && now > s_low_beep_end_ms) {
        beep_alarm_stop();
        s_low_beep_end_ms = 0;
    }

    bool low = batt_low_active();
    if (!low) {
        s_low_warned = false;
        return;
    }
    if (!s_low_warned) {
        s_low_warned = true;
        beep_alarm_start();
        s_low_beep_end_ms = now + 600;
        ESP_LOGW(TAG, "低电量：预计剩余不足 %d 分钟", c->batt_low_min ? c->batt_low_min : 15);
    }

    /* 低电量保持常亮：把空闲计时器顶上，别熄屏 */
    if (c->batt_low_keepon) {
        if (s_screen_off) {
            pm_wake();
        }
        last_input_set(now_ms());
    }
}

static void draw_header(const char *title, int state)
{
    uint16_t color;
    state_text(state, &color);
    const char *text = title;

    bsp_display_fill_rect(0, 0, 240, 24, color);
    bsp_display_text(6, 4, text, COLOR_BLACK, color, 1);

    /* 电池供电时，顶栏右侧显示预计剩余时间 */
    char bat[24];
    if (batt_estimate_text(bat, sizeof(bat))) {
        const app_settings_t *c = config_store_get();
        int reserve = 0;
        if (c->deco_tag[0]) {               /* 右上角有角标文字，给它留位置 */
            reserve = bsp_display_text_width(c->deco_tag, 1) + 16;
        }
        int w = text_w(bat, 1);
        int tw = text_w(title, 1);
        if (w + tw + reserve + 20 < 240) {   /* 太挤就不画，别压住标题 */
            uint16_t txt = batt_low_active() ? COLOR_RED : COLOR_BLACK;
            bsp_display_text(240 - 6 - reserve - w, 4, bat, txt, color, 1);
        }
    }
}

/* 按像素宽度截断 UTF-8 文本：信息页/天气页的长描述不该撑出屏幕 */
static void text_clip_px(const char *src, char *dst, size_t cap, int maxpx, uint8_t scale)
{
    size_t n = 0;
    int used = 0;
    while (*src != '\0' && n + 5 < cap) {
        unsigned char b = (unsigned char) *src;
        size_t len = (b < 0x80) ? 1
                     : ((b & 0xE0) == 0xC0) ? 2
                     : ((b & 0xF0) == 0xE0) ? 3 : 4;
        /* 先确认这个码点完整：天气描述被按字节截断时末尾可能只剩半个汉字，
           直接 memcpy(len) 会越过 '\0' 把栈上的旧数据当笔画画出去。 */
        size_t room = 0;
        while (room < len && src[room] != '\0') {
            room++;
        }
        if (room < len) {
            break;
        }
        char one[8] = { 0 };
        memcpy(one, src, len);
        int w = bsp_display_text_width(one, scale);
        if (used + w > maxpx) {
            break;
        }
        memcpy(dst + n, one, len);
        n += len;
        used += w;
        src += len;
    }
    dst[n] = '\0';
}

/* 一行「标签  值」 */
static int draw_row(int y, const char *label, const char *value, uint16_t color)
{
    bsp_display_text(8, y, label, TH_DIM, TH_BG, 1);
    int x0 = 8 + text_w(label, 1) + 4;
    char vbuf[96];
    text_clip_px(value, vbuf, sizeof(vbuf), 236 - x0, 1);   /* 留 4px 右边距 */
    bsp_display_text(x0, y, vbuf, color, TH_BG, 1);
    return y + 18;
}

/* 把秒数变成「1时23分」 */
static void fmt_duration(uint32_t sec, char *out, size_t cap)
{
    uint32_t h = sec / 3600;
    uint32_t m = (sec % 3600) / 60;
    uint32_t s = sec % 60;
    if (h > 0) {
        snprintf(out, cap, "%lu时%lu分", (unsigned long) h, (unsigned long) m);
    } else if (m > 0) {
        snprintf(out, cap, "%lu分%lu秒", (unsigned long) m, (unsigned long) s);
    } else {
        snprintf(out, cap, "%lu秒", (unsigned long) s);
    }
}

/* ---------------------------------------------------------------- 界面一 */

static void render_status(void)
{
    uint16_t color;
    const char *st = state_text(s_state, &color);
    char buf[48];

    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    /* 顶部色条 + 大号状态字 */
    bsp_display_fill_rect(0, 24, 240, 4, color);
    int w = text_w(st, 2);
    bsp_display_text((240 - w) / 2, 36, st, color, TH_BG, 2);

    /* 数据新鲜度：距上次成功拉取有多少秒（0 = 还没有数据）
       放在大状态字下面那一行，一眼看出"现在显示的数据过期多久了" */
    {
        int age = time_weather_age_s();
        char abuf[40];
        uint16_t ac;
        if (age <= 0) {
            snprintf(abuf, sizeof(abuf), "数据: 无");
            ac = TH_DIM;
        } else {
            snprintf(abuf, sizeof(abuf), "数据: %d 秒前", age);
            /* 1 小时内绿、2 小时内黄、更久红（本来就是每小时拉一次） */
            ac = age < 3600 ? TH_OK : (age < 7200 ? TH_ACCENT : TH_WARN);
        }
        int aw = text_w(abuf, 1);
        bsp_display_text((240 - aw) / 2, 72, abuf, ac, TH_BG, 1);
    }

    int y = 96;
    y = draw_row(y, "WiFi", wifi_sta_connected() ? wifi_sta_ssid() : "--",
                 wifi_sta_connected() ? TH_FG : TH_DIM);
    y = draw_row(y, "IP", wifi_sta_connected() ? wifi_sta_ip() : "--", TH_FG);

    if (wifi_sta_connected()) {
        int rssi = wifi_sta_rssi();
        snprintf(buf, sizeof(buf), "%d dBm", rssi);
        uint16_t c = rssi > -60 ? TH_OK : (rssi > -75 ? TH_ACCENT : TH_WARN);
        y = draw_row(y, "信号", buf, c);
    }

    {
        bool chg = bsp_power_is_charging();
        y = draw_row(y, "电源", chg ? "充电中" : "电池供电",
                     chg ? TH_OK : TH_ACCENT);
    }

    if (s_detail[0]) {
        y = draw_row(y, "详情", s_detail, TH_INFO);
    }

    /* 运行时长 + 可用内存：一眼看出板子状态 */
    {
        int64_t up_s = esp_timer_get_time() / 1000000;
        int hh = (int) (up_s / 3600);
        int mm2 = (int) ((up_s % 3600) / 60);
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        snprintf(buf, sizeof(buf), "%d小时%d分  内存 %uK", hh, mm2, (unsigned) (free_int / 1024));
        y = draw_row(y, "运行", buf, TH_DIM);
    }

    bsp_display_text(6, 214, "BOOT 重试  连按3次 重新认证", TH_DIM, TH_BG, 1);
}

/* ------------------------------------------------------------- 墨水价签页 */

/* 验证码模型信息页：状态页长按 BOOT 进入 */

static void render_model(void)
{
    char buf[64];
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    captcha_model_info_t mi;
    memset(&mi, 0, sizeof(mi));
    captcha_model_load();          /* 只用一次，重复调用直接返回上次结果 */
    captcha_model_get_info(&mi);

    int y = 32;
    y = draw_row(y, "状态", mi.ready ? "已加载" : "未加载",
                 mi.ready ? TH_OK : TH_WARN);
    /* 这个模型是给哪所学校训的（app_config.h 里的 APP_SCHOOL） */
    y = draw_row(y, "学校", APP_SCHOOL, TH_FG);

    if (mi.ready) {
        snprintf(buf, sizeof(buf), "ESL1-%06X", (unsigned) (mi.crc & 0xFFFFFFu));
        y = draw_row(y, "版本", buf, TH_INFO);

        snprintf(buf, sizeof(buf), "%u K", (unsigned) (mi.params / 1024));
        y = draw_row(y, "参数", buf, TH_FG);

        snprintf(buf, sizeof(buf), "%u KB", (unsigned) (mi.bytes / 1024));
        y = draw_row(y, "大小", buf, TH_FG);

        y = draw_row(y, "张量", "8 个（INT16 量化）", TH_DIM);
        y = draw_row(y, "输入", "62 x 25 x 3", TH_DIM);
        y = draw_row(y, "输出", "4 位 x 9 类", TH_DIM);
        y = draw_row(y, "来源", "storage 分区映射", TH_DIM);
    } else {
        y = draw_row(y, "提示", "先烧 model_q.bin 到 storage", TH_ACCENT);
    }

    bsp_display_text(6, 222, "长按 BOOT 回状态页", TH_DIM, TH_BG, 1);
}

static void render_esl(void)
{
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    char st[48];

    /* ---------- 1) 倒计时中（按了 BOOT，3 秒后开始推） ---------- */
    if (s_esl_push_at_ms != 0) {
        int64_t left = s_esl_push_at_ms - esp_timer_get_time() / 1000;
        int sec = (int) ((left + 999) / 1000);
        if (sec < 0) {
            sec = 0;
        }
        snprintf(st, sizeof(st), "%d 秒后推送", sec);
        int sc_cd = (text_w(st, 2) <= 228) ? 2 : 1;
        bsp_display_text_center(sc_cd == 2 ? 52 : 60, st, TH_ACCENT, TH_BG, sc_cd);
        bsp_display_text_center(96, "先按一下价签唤醒它", TH_FG, TH_BG, 1);
        bsp_display_text_center(120, "再按 BOOT 取消", TH_DIM, TH_BG, 1);

        /* 倒计时进度条：3 秒走完 */
        int64_t total = 3000;
        int64_t done = total - (left > 0 ? left : 0);
        int w = (int) (done * 196 / total);
        if (w < 0) w = 0;
        if (w > 196) w = 196;
        bsp_display_fill_rect(22, 150, 196, 14, TH_PANEL);
        if (w > 0) {
            bsp_display_fill_rect(22, 150, w, 14, TH_ACCENT);
        }
        return;
    }

    /* ---------- 2) 推图中：进度条 ---------- */
    if (esl_ble_state() == ESL_PUSHING) {
        int pct = esl_ble_progress();
        snprintf(st, sizeof(st), "推图中 %d%%", pct);
        int sc_pg = (text_w(st, 2) <= 228) ? 2 : 1;
        bsp_display_text_center(sc_pg == 2 ? 52 : 60, st, TH_INFO, TH_BG, sc_pg);
        bsp_display_fill_rect(22, 100, 196, 18, TH_PANEL);
        int w = 196 * pct / 100;
        if (w > 0) {
            bsp_display_fill_rect(22, 100, w, 18, TH_OK);
        }
        bsp_display_text_center(136, esl_ble_status(), TH_DIM, TH_BG, 1);
        bsp_display_text_center(160, "请勿离开价签附近", TH_DIM, TH_BG, 1);
        return;
    }

    /* ---------- 3) 空闲：状态 + 说明 ---------- */
    snprintf(st, sizeof(st), "%s", esl_ble_status());
    /* 按宽度自动选字号，绝不超出屏幕 */
    {
        int sc_idle = 2;
        while (sc_idle > 1 && text_w(st, sc_idle) > 228) {
            sc_idle--;
        }
        bsp_display_text_center(sc_idle == 2 ? 46 : 52, st, TH_INFO, TH_BG, sc_idle);
    }

    bsp_display_text(8, 96, "墨水价签 HINK-E029A14", TH_DIM, TH_BG, 1);
    bsp_display_text(8, 116, "296x128 黑白红三色", TH_DIM, TH_BG, 1);

    bsp_display_text(8, 146, "短按 BOOT 推送信息页", TH_FG, TH_BG, 1);
    bsp_display_text(8, 166, "长按 BOOT 推送测试卡", TH_FG, TH_BG, 1);
    bsp_display_text(8, 186, "价签要先关掉手机的连接", TH_ACCENT, TH_BG, 1);

    bsp_display_text(6, 222, "BOOT 刷新价签  UP/DN 切页", TH_DIM, TH_BG, 1);
}

/* ---------------------------------------------------------------- 界面二 */

static void render_info(void)
{
    char buf[64];
    time_weather_t tw;
    time_weather_get(&tw);

    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    /* 时间：大号 */
    if (tw.time_valid) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tw.hour, tw.minute, tw.second);
        int w = text_w(buf, 3);
        bsp_display_text((240 - w) / 2, 30, buf, TH_FG, TH_BG, 3);

        static const char *wd[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
        snprintf(buf, sizeof(buf), "%d月%d日 %s", tw.month, tw.day,
                 (tw.weekday >= 0 && tw.weekday < 7) ? wd[tw.weekday] : "");
        bsp_display_text_center(82, buf, TH_DIM, TH_BG, 1);
    } else {
        bsp_display_text_center(48, "对时中", TH_ACCENT, TH_BG, 2);
    }

    int y = 106;
    if (tw.weather_valid) {
        snprintf(buf, sizeof(buf), "%s %d°C   湿度 %d%%", tw.desc, tw.temp_c, tw.humidity);
        y = draw_row(y, "天气", buf, TH_INFO);
    } else {
        y = draw_row(y, "天气", tw.fetching ? "获取中" : "无数据", TH_DIM);
    }

    if (tw.daily_valid && tw.sunrise[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s  日落 %s", tw.sunrise, tw.sunset);
        y = draw_row(y, "日出", buf, TH_FG);
    } else {
        y = draw_row(y, "日出", "--", TH_DIM);
    }

    if (tw.aqi_valid) {
        const char *lvl = tw.quality[0] ? tw.quality
                        : (tw.aqi <= 50 ? "优" : (tw.aqi <= 100 ? "良" : (tw.aqi <= 150 ? "轻度" : "差")));
        uint16_t ac = tw.aqi <= 50 ? TH_OK : (tw.aqi <= 100 ? TH_ACCENT : TH_WARN);
        snprintf(buf, sizeof(buf), "%d %s  PM2.5 %d", tw.aqi, lvl, tw.pm25);
        y = draw_row(y, "空气", buf, ac);
    } else {
        y = draw_row(y, "空气", "--", TH_DIM);
    }

    {
        static const char *wdays[] = {"今天", "明天", "后天"};
        for (int i = 1; i <= 2; i++) {
            if (tw.daily_valid) {
                const char *d0 = tw.fc[i].desc[0] ? tw.fc[i].desc
                                : time_weather_wmo_text(tw.fc[i].code);
                snprintf(buf, sizeof(buf), "%s %d/%d", d0, tw.fc[i].tmin, tw.fc[i].tmax);
                y = draw_row(y, wdays[i], buf, TH_FG);
            } else {
                y = draw_row(y, wdays[i], "--", TH_DIM);
            }
        }
    }

    (void) y;   /* 行位置由下面的固定坐标接管 */

    /* 位置和后台地址都是运行时值，网页改了立刻反映到屏幕上 */
    app_settings_t cfg;
    config_store_snapshot(&cfg);

    /* ---- 底部两行：操作提示 + 数据新鲜度 ----
       注意：屏幕只有 240 高，16px 的字最靠下只能画到 y=224，
       以前两块都画在 236，导致下面那行被截掉。 */
    int ms = time_weather_manual_state();
    if (ms == 1) {
        bsp_display_text(6, 198, "正在更新天气…", TH_ACCENT, TH_BG, 1);
    } else if (ms == 2) {
        bsp_display_text(6, 198, "天气已更新", TH_OK, TH_BG, 1);
    } else if (ms == 3) {
        bsp_display_text(6, 198, "更新失败，稍后再试", TH_WARN, TH_BG, 1);
    } else {
        bsp_display_text(6, 198, "长按 BOOT 更新天气", TH_INFO, TH_BG, 1);
    }

    {
        int age = time_weather_age_s();
        char abuf[96];
        uint16_t ac;
        if (!s_was_online && tw.weather_valid) {
            int mins = age > 0 ? age / 60 : 0;
            snprintf(abuf, sizeof(abuf), "离线 · 数据 %d 分钟前  %s",
                     mins > 0 ? mins : 1, cfg.city);
            ac = TH_ACCENT;
        } else if (age > 0) {
            snprintf(abuf, sizeof(abuf), "数据 %d 秒前  %s", age, cfg.city);
            ac = age < 3600 ? TH_DIM : (age < 7200 ? TH_ACCENT : TH_WARN);
        } else {
            snprintf(abuf, sizeof(abuf), "数据 无  %s", cfg.city);
            ac = TH_DIM;
        }
        bsp_display_text(6, 218, abuf, ac, TH_BG, 1);
    }
}

/* ---------------------------------------------------------------- 界面三 */

/* ---------------------------------------------------------------- 倒计时页 */

static void render_timer(void)
{
    char buf[32];
    int64_t now = esp_timer_get_time() / 1000;
    int64_t left;

    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    if (s_timer_state == 1) {
        left = s_timer_end_ms - now;
        if (left < 0) left = 0;
    } else if (s_timer_state == 2 || s_timer_state == 3) {
        left = s_timer_left_ms;
    } else {
        left = (int64_t) s_timer_min * 60000;
    }

    int sec = (int) ((left + 999) / 1000);
    snprintf(buf, sizeof(buf), "%02d:%02d", sec / 60, sec % 60);

    uint16_t c = TH_FG;
    if (s_timer_state == 1) {
        c = (sec <= 10) ? TH_WARN : TH_OK;
    } else if (s_timer_state == 2) {
        c = TH_ACCENT;
    } else if (s_timer_state == 3) {
        c = ((now / 400) % 2) ? TH_WARN : COLOR_ORANGE;   /* 闪一下 */
    }

    int w = text_w(buf, 4);
    bsp_display_text((240 - w) / 2, 74, buf, c, TH_BG, 4);

    const char *st = (s_timer_state == 0) ? "设置中，BOOT 开始"
                   : (s_timer_state == 1) ? "运行中，BOOT 暂停"
                   : (s_timer_state == 2) ? "已暂停，BOOT 继续"
                   : "时间到！按任意键停止";
    bsp_display_text_center(148, st, TH_DIM, TH_BG, 1);

    if (s_timer_state == 0) {
        snprintf(buf, sizeof(buf), "%d 分钟", s_timer_min);
        bsp_display_text_center(176, buf, TH_INFO, TH_BG, 1);
    }
    bsp_display_text(6, 200, "长按 BOOT 回状态页", TH_DIM, TH_BG, 1);
    bsp_display_text(6, 222, "BOOT 确认   UP/DN 调时·翻页", TH_DIM, TH_BG, 1);
}

/* 秒表页：BOOT 开始/暂停，UP 归零，DN 翻页 */
static void render_stopwatch(void)
{
    char buf[32];
    int64_t now = esp_timer_get_time() / 1000;

    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    int64_t el = s_sw_base_ms + (s_sw_running ? (now - s_sw_start_ms) : 0);
    int sec = (int) (el / 1000);
    if (sec > 99 * 60 + 59) {
        sec = 99 * 60 + 59;
    }
    snprintf(buf, sizeof(buf), "%02d:%02d", sec / 60, sec % 60);

    int w = text_w(buf, 4);
    bsp_display_text((240 - w) / 2, 74, buf,
                     s_sw_running ? TH_OK : TH_FG, TH_BG, 4);

    bsp_display_text_center(148,
                            s_sw_running ? "运行中，BOOT 暂停" : "已暂停，BOOT 继续",
                            TH_DIM, TH_BG, 1);
    if (!s_sw_running && el == 0) {
        bsp_display_text_center(176, "BOOT 开始", TH_INFO, TH_BG, 1);
    }
    bsp_display_text(6, 200, "长按 BOOT 回状态页", TH_DIM, TH_BG, 1);
    bsp_display_text(6, 222, "UP 归零   DN 翻页", TH_DIM, TH_BG, 1);
}
/* ---------------------------------------------------------- 语音备忘页 */
static void render_alarm(void)
{
    static bool blink = false;
    blink = !blink;
    bsp_display_fill_rect(0, 24, 240, 216, blink ? TH_WARN : TH_BG);
    uint16_t fg = blink ? TH_FG : TH_WARN;

    bsp_display_text_center(70, "闹钟", fg, blink ? TH_WARN : TH_BG, 4);
    char buf[32];
    time_weather_t tw;
    time_weather_get(&tw);
    if (tw.time_valid) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tw.hour, tw.minute);
        int w = text_w(buf, 3);
        bsp_display_text((240 - w) / 2, 120, buf, fg, blink ? TH_WARN : TH_BG, 3);
    }
    bsp_display_text_center(182, "按任意键停止", fg, blink ? TH_WARN : TH_BG, 1);
}



/* 小铃铛图标（12x12），用 fill_rect 逐点亮，颜色跟状态走 */
static void draw_bell_icon(int x, int y, uint16_t color)
{
    /* 每一行 12 位，最高位是最左边一列 */
    static const uint16_t rows[12] = {
        0x060,  /* ....##...... */
        0x0F0,  /* ...####..... */
        0x1F8,  /* ..######.... */
        0x1F8,  /* ..######.... */
        0x3FC,  /* .########... */
        0x3FC,  /* .########... */
        0x7FE,  /* ###########. */
        0x7FE,  /* ###########. */
        0xFFF,  /* ############ */
        0xFFF,  /* ############ */
        0x0F0,  /* ...####..... 铃舌 */
        0x0F0,  /* ...####..... */
    };
    for (int r = 0; r < 12; r++) {
        for (int c = 0; c < 12; c++) {
            if (rows[r] & (uint16_t) (0x800 >> c)) {
                bsp_display_fill_rect(x + c, y + r, 1, 1, color);
            }
        }
    }
}

/* ---------------------------------------------------------------- 作息页
 *
 * 设计规则（参考 TRMNL 屏幕设计指南）：
 *   - 区域要少而强，不要做"仪表盘堆砌"
 *   - 深底上不要用暗灰写字（在低色深屏上会直接消失）
 *   - 紧凑屏先砍第三优先级（秒表），而不是把它缩小硬塞
 *   - 所有元素对齐到网格，不要逐像素手挪
 *
 * 网格：
 *   列线  COL_NUM=8   COL_TIME=26   COL_WD=112   COL_EN=200
 *   行线  首个闹钟 y=52，行距 34（2 倍字高 32 + 2 空隙）
 *         闹钟区 52..186，分隔线 188，倒计时 196..228
 */
#define COL_NUM   8
#define COL_TIME  26
#define COL_WD    112
#define COL_EN    200

/* 扫描页：手动扫一次 BLE 追踪标签，只显示统计 */
static const char *trk_name(uint8_t v)
{
    switch (v) {
    case TRK_APPLE_OFB:   return "苹果";
    case TRK_GOOGLE_FMDN: return "谷歌";
    case TRK_SAMSUNG:     return "三星";
    case TRK_TILE:        return "Tile";
    case TRK_DULT:        return "DULT";
    case TRK_HUAWEI:      return "华为";
    case TRK_XIAOMI:      return "小米";
    case TRK_OPPO:        return "OPPO";
    case TRK_VIVO:        return "vivo";
    case TRK_HONOR:       return "荣耀";
    case TRK_REALME:      return "realme";
    case TRK_ONEPLUS:     return "一加";
    case TRK_MEIZU:       return "魅族";
    case TRK_ANDROID:     return "安卓";
    case TRK_MICROSOFT:   return "微软";
    default:              return "未知";
    }
}

/* 画一个 20x20 的 1bit 图标：每行把连续的点合并成一次 fill_rect */
static void draw_icon(const uint32_t *rows, int x, int y, uint16_t color)
{
    if (rows == NULL) {
        return;
    }
    for (int r = 0; r < VENDOR_ICON_SIZE; r++) {
        uint32_t v = rows[r];
        int c = 0;
        while (c < VENDOR_ICON_SIZE) {
            if (!((v >> (VENDOR_ICON_SIZE - 1 - c)) & 1)) {
                c++;
                continue;
            }
            int run = 1;
            while (c + run < VENDOR_ICON_SIZE &&
                   ((v >> (VENDOR_ICON_SIZE - 1 - (c + run))) & 1)) {
                run++;
            }
            bsp_display_fill_rect(x + c, y + r, run, 1, color);
            c += run;
        }
    }
}

/* 厂商格子：左图标（或字母标记）+ 右边数量 */
static void draw_vendor_cell(int v, int n, int x, int y)
{
    const uint32_t *icon = vendor_icon_of(v);
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d", n);

    if (icon != NULL) {
        draw_icon(icon, x, y, TH_FG);
        bsp_display_text(x + VENDOR_ICON_SIZE + 3, y + 4, cnt, TH_OK, TH_BG, 1);
    } else {
        /* 没有 1bit 图标的厂商：用 1-2 个字母标记（三星/Tile 的官方图标是整词，压小就糊） */
        const char *mark = "?";
        switch (v) {
        case TRK_SAMSUNG: mark = "S";  break;
        case TRK_TILE:    mark = "T";  break;
        case TRK_OPPO:    mark = "OP"; break;
        case TRK_VIVO:    mark = "VI"; break;
        case TRK_HONOR:   mark = "HO"; break;
        case TRK_REALME:  mark = "rm"; break;
        case TRK_ONEPLUS: mark = "1+"; break;
        case TRK_MEIZU:   mark = "MZ"; break;
        case TRK_ANDROID: mark = "AN"; break;
        case TRK_MICROSOFT: mark = "MS"; break;
        default:          break;
        }
        int n = (int) strlen(mark);
        bsp_display_text(x + (n > 1 ? 1 : 6), y + 4, mark, TH_FG, TH_BG, n > 1 ? 1 : 2);
        bsp_display_text(x + VENDOR_ICON_SIZE + 3, y + 4, cnt, TH_OK, TH_BG, 1);
    }
}

static const char *cls_name(uint8_t c)
{
    switch (c) {
    case TRK_CLS_TAG:      return "标签";
    case TRK_CLS_PHONE:    return "手机";
    case TRK_CLS_COMPUTER: return "电脑";
    case TRK_CLS_AUDIO:    return "耳机";
    default:               return "其它";
    }
}

static void render_tracker(void)
{
    char buf[64];
    const int y0 = 30;

    /* 内容随扫描状态变，每帧清屏 */
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    /* ---------- 扫描中：进度条 + 已发现 ---------- */
    if (tracker_scan_busy()) {
        uint32_t el = tracker_scan_elapsed_ms();
        uint32_t total = tracker_scan_expect_ms();
        if (total == 0) {
            total = 8000;
        }
        int pct = (int) (el * 100 / total);
        if (pct > 100) {
            pct = 100;
        }

        bsp_display_text(8, y0, "扫描中", TH_ACCENT, TH_BG, 1);
        snprintf(buf, sizeof(buf), "%d%%", pct);
        bsp_display_text(188, y0, buf, TH_DIM, TH_BG, 1);

        const int bx = 8, by = y0 + 26, bw = 224, bh = 12;
        bsp_display_fill_rect(bx, by, bw, bh, TH_PANEL);
        int fw = bw * pct / 100;
        if (fw > 0) {
            bsp_display_fill_rect(bx, by, fw, bh, TH_ACCENT);
        }
        if (fw > 10 && fw < bw - 2) {
            bsp_display_fill_rect(bx + fw - 10, by, 10, bh, TH_INFO);
        }

        snprintf(buf, sizeof(buf), "已发现 %d 台", tracker_scan_count());
        bsp_display_text(8, by + 30, buf, TH_FG, TH_BG, 2);

        /* 三点呼吸 */
        int ph = (int) (el / 250) % 4;
        for (int i = 0; i < 3; i++) {
            bsp_display_fill_rect(108 + i * 12, 196, 6, 6,
                                  i == ph ? TH_ACCENT : TH_PANEL);
        }
        return;
    }

    /* ---------- 完成态 ---------- */
    if (tracker_scan_count() == 0) {
        bsp_display_text(8, y0, "按 BOOT 扫一次", TH_ACCENT, TH_BG, 2);
        bsp_display_text(8, y0 + 40, "被动监听，不连设备", TH_DIM, TH_BG, 1);
        return;
    }

    /* 第 1 段：共 N 台（2 倍字，占 y0..y0+24） */
    snprintf(buf, sizeof(buf), "共 %d 台", tracker_scan_count());
    bsp_display_text(8, y0, buf, TH_FG, TH_BG, 2);

    /* 第 2 段：类型小计（图标 + 数量，y0+32） */
    {
        static const int CLS_ORDER[] = { TRK_CLS_PHONE, TRK_CLS_COMPUTER,
                                        TRK_CLS_TAG, TRK_CLS_AUDIO,
                                        TRK_CLS_OTHER };
        int x = 8;
        int shown = 0;
        for (int i = 0; i < 5 && shown < 4; i++) {
            int n = tracker_scan_class_count((trk_class_t) CLS_ORDER[i]);
            if (n <= 0) {
                continue;
            }
            const uint32_t *ic = type_icon_of(CLS_ORDER[i]);
            if (ic != NULL) {
                draw_icon(ic, x, y0 + 32, TH_OK);
                snprintf(buf, sizeof(buf), "%d", n);
                bsp_display_text(x + TYPE_ICON_SIZE + 2, y0 + 38, buf, TH_OK, TH_BG, 1);
            } else {
                snprintf(buf, sizeof(buf), "%s %d", cls_name((uint8_t) CLS_ORDER[i]), n);
                bsp_display_text(x, y0 + 38, buf, TH_OK, TH_BG, 1);
            }
            x += 52;
            shown++;
        }
    }

    /* 第 3 段：厂商图标（固定顺序，华为优先，最多 4 个） */
    {
        static const uint8_t ORDER[] = { TRK_HUAWEI, TRK_MICROSOFT, TRK_APPLE_OFB,
                                         TRK_XIAOMI,
                                         TRK_OPPO, TRK_VIVO, TRK_HONOR, TRK_REALME,
                                         TRK_ONEPLUS, TRK_MEIZU, TRK_ANDROID,
                                         TRK_GOOGLE_FMDN, TRK_SAMSUNG, TRK_TILE,
                                         TRK_DULT };
        int slot = 0;
        for (size_t i = 0; i < sizeof(ORDER) / sizeof(ORDER[0]) && slot < 4; i++) {
            int n = tracker_scan_vendor_count((trk_vendor_t) ORDER[i]);
            if (n <= 0) {
                continue;
            }
            draw_vendor_cell(ORDER[i], n, 8 + slot * 56, y0 + 56);
            slot++;
        }
    }

    /* 第 4 段：最活跃 2 条（y0+88 起，每条 20px） */
    {
        bsp_display_text(8, y0 + 90, "最活跃", TH_DIM, TH_BG, 1);
        trk_entry_t top[2];
        int n = tracker_scan_top(top, 2);
        int y = y0 + 110;
        for (int i = 0; i < n; i++) {
            if (top[i].name[0] != '\0') {
                snprintf(buf, sizeof(buf), "%.9s %d", top[i].name, top[i].rssi_last);
            } else {
                snprintf(buf, sizeof(buf), "%s %d", trk_name(top[i].vendor),
                         top[i].rssi_last);
            }
            bsp_display_text(12, y, buf, TH_FG, TH_BG, 1);
            y += 20;
        }
    }

    /* 底部提示 */
    bsp_display_text(8, 212, "BOOT 重扫", TH_DIM, TH_BG, 1);
}

/* 本地估算的"击败全国百分之多少"。
   设备没有服务器，拿不到真实全国数据，所以这是按固定公式算出来的百分位，
   界面上标了「估算」，别当成真实排名。公式：
     成功率(0-100)*0.6 + min(连续天数,30)*1.2 + min(有记录天数,7)*1.0 */
static int stats_percentile(uint32_t ok, uint32_t fail, int streak, int days)
{
    uint32_t total = ok + fail;
    int rate = total ? (int) (ok * 100 / total) : 0;
    int s = streak > 30 ? 30 : streak;
    int d = days > 7 ? 7 : days;
    int score = (int) (rate * 0.6) + (int) (s * 1.2) + d;
    if (score > 99) {
        score = 99;
    }
    if (score < 1) {
        score = 1;
    }
    return score;
}

/* 按分数给称号（纯趣味）。分数就是 stats_percentile() 的返回值 1..99 */
static const char *stats_title(int score)
{
    if (score >= 90) {
        return "认证之神";
    }
    if (score >= 80) {
        return "认证王者";
    }
    if (score >= 70) {
        return "白金钉子户";
    }
    if (score >= 60) {
        return "黄金打工人";
    }
    if (score >= 45) {
        return "白银常驻";
    }
    if (score >= 30) {
        return "青铜新生";
    }
    return "校园萌新";
}

/* 统计页：今天 / 本周 / 连续成功 / 最近几天明细
   240px 宽只放得下约 20 个 ASCII：长行必须拆，否则右边被切掉（踩过） */

static void draw_weather_icon(int ox, int oy, int code, const uint16_t *bg_pixels);

/* 天空动画用的圆/云（只有 fill_rect，用逐行填充近似圆） */
static void sky_circle(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int w = (int) sqrtf((float) (r * r - dy * dy));
        bsp_display_fill_rect(cx - w, cy + dy, 2 * w + 1, 1, c);
    }
}

static void sky_cloud(int cx, int cy, int s, uint16_t c)
{
    sky_circle(cx - 8 * s, cy + 2 * s, 5 * s, c);
    sky_circle(cx + 7 * s, cy + 2 * s, 5 * s, c);
    sky_circle(cx, cy - 2 * s, 7 * s, c);
    bsp_display_fill_rect(cx - 12 * s, cy + 2 * s, 24 * s, 5 * s, c);
}

static uint16_t wx_lerp(uint16_t a, uint16_t b, int t)
{
    int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    int r = ar + (br - ar) * t / 255;
    int g = ag + (bg - ag) * t / 255;
    int bl = ab + (bb - ab) * t / 255;
    return (uint16_t) ((r << 11) | (g << 5) | bl);
}

/* 天气页：天气色渐变背景 + 图标 + 当前/3 天预报（数据来自 time_weather） */
static void render_weather(void)
{
    time_weather_t tw;
    time_weather_get(&tw);

    int code = tw.weather_valid ? tw.code
             : (tw.daily_valid ? tw.fc[0].code : -1);
    /* 天气分类（WMO）：0/1 晴，2 多云，3/45/48 阴雾，51-67 雨，71-77/85-86 雪，80-82 阵雨，95+ 雷 */
    bool rainy = (code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95;
    bool snowy = (code >= 71 && code <= 77) || (code >= 85 && code <= 86);

    /* 三段渐变（顶/中/底，中间最亮），接近手机天气的天空感。
       不按 tw.hour 判断昼夜：时区未设置时 hour 是 UTC，白天会被误判成夜间。 */
    uint16_t top, mid, bot;
    if (code == 0 || code == 1)       { top = 0x1C7F; mid = 0x3DDF; bot = 0x1A5F; }  /* 晴：亮蓝 */
    else if (code == 2)               { top = 0x4B6F; mid = 0x7477; bot = 0x3A2C; }  /* 多云：蓝灰 */
    else if (snowy)                   { top = 0x4A69; mid = 0x5AEB; bot = 0x39C7; }  /* 雪：蓝灰亮 */
    else if (rainy)                   { top = 0x2945; mid = 0x3A6E; bot = 0x18C3; }  /* 雨：暗蓝 */
    else                              { top = 0x4228; mid = 0x52AA; bot = 0x3186; }  /* 阴/雾：灰 */

    for (int y = 0; y < 240; y++) {
        int p = y * 510 / 239;
        uint16_t c = (p <= 255) ? wx_lerp(top, mid, p) : wx_lerp(mid, bot, p - 255);
        bsp_display_fill_rect(0, y, 240, 1, c);
    }

    /* 天空动画：云横向飘、雨/雪下落（画在文字之前，文字后画会盖在上面） */
    {
        int64_t t = now_ms();
        bool cloudy = (code >= 2);      /* 除 0/1（晴）外都有云：阴/雾/雨/雪/雷 */
        const uint16_t CLOUDC = 0x967F;   /* 浅蓝白，像远处云 */
        const uint16_t DROPC  = 0x9DFF;
        const uint16_t SNOWC  = 0xD6FF;

        if (code == 0 || code == 1) {
            /* 晴：太阳光晕呼吸 + 缓慢旋转的光芒（像手机天气的太阳） */
            int hcx = 28, hcy = 46;
            int ph = (int) ((t / 20) % 200);               /* 4 秒一个来回 */
            int amt = ph < 100 ? ph : 200 - ph;            /* 0..100 */
            int R = 14 + amt / 8;                          /* 14..26 */
            int q = R - 3;
            uint16_t halo = wx_lerp(0x6B24, 0xFFE0, amt * 255 / 100);
            for (int dy = -R; dy <= R; dy++) {
                int ro = (int) sqrtf((float) (R * R - dy * dy));
                int dya = dy < 0 ? -dy : dy;
                int ri = (dya < q) ? (int) sqrtf((float) (q * q - dy * dy)) : 0;
                if (ro <= 0) {
                    continue;
                }
                if (ri > 0) {
                    if (ro - ri > 0) {
                        bsp_display_fill_rect(hcx - ro, hcy + dy, ro - ri, 1, halo);
                        bsp_display_fill_rect(hcx + ri, hcy + dy, ro - ri, 1, halo);
                    }
                } else {
                    bsp_display_fill_rect(hcx - ro, hcy + dy, 2 * ro + 1, 1, halo);
                }
            }
            /* 光芒：12 束，每 40ms 转 1 度 */
            int ang = (int) ((t / 40) % 360);
            for (int i = 0; i < 12; i++) {
                float a = (float) ((ang + i * 30) % 360) * 3.14159265f / 180.0f;
                float ca = cosf(a), sa = sinf(a);
                for (int k = 0; k < 3; k++) {
                    int rr = 14 + k * 4;
                    int px = hcx + (int) (ca * rr);
                    int py = hcy + (int) (sa * rr);
                    bsp_display_fill_rect(px - 1, py - 1, 2, 2, halo);
                }
            }
        }

        if (cloudy) {
            for (int i = 0; i < 2; i++) {
                int span = 320;   /* -40..280 循环 */
                int cx = (int) ((t / (90 - i * 30) + i * 140) % span) - 40;
                int cy = 18 + i * 26;
                sky_cloud(cx, cy, 1, CLOUDC);
            }
        }
        if (rainy) {
            for (int i = 0; i < 12; i++) {
                int x = 8 + i * 19;
                int y = (int) ((t / 25 + i * 31) % 104);
                bsp_display_fill_rect(x, y, 2, 7, DROPC);
            }
        }
        if (snowy) {
            for (int i = 0; i < 14; i++) {
                int x = (i * 19 + (int) ((t / 90) % 40)) % 240;
                int y = (int) ((t / 70 + i * 23) % 104);
                bsp_display_fill_rect(x, y, 2, 2, SNOWC);
            }
        }
    }

    /* 整屏渐变自带标题栏：标题 + 城市（手机天气风格） */
    bsp_display_text(8, 4, "天气", 0xFFFF, -1, 1);
    {
        app_settings_t cfg;
        config_store_snapshot(&cfg);
        if (cfg.city[0] != '\0') {
            bsp_display_text(64, 4, cfg.city, 0xC618, -1, 1);
        }
    }

    const uint16_t WFG  = 0xFFFF;   /* 主文字：白 */
    const uint16_t WFG2 = 0xC618;   /* 次文字：浅灰 */

    if (!tw.weather_valid && !tw.daily_valid) {
        bsp_display_text_center(110, "暂无天气数据", WFG2, -1, 2);
        if (tw.fetching) {
            bsp_display_text_center(140, "拉取中…", WFG2, -1, 1);
        }
        return;
    }

    char buf[64];

    /* 左上：天气图标（复用时钟页的 24x24 图标；背景传渐变同色，避免黑块） */
    if (code >= 0) {
        uint16_t iconbg[24 * 24];
        for (int yy = 0; yy < 24; yy++) {
            int gy = 34 + yy;
            int p = gy * 510 / 239;
            uint16_t c = (p <= 255) ? wx_lerp(top, mid, p) : wx_lerp(mid, bot, p - 255);
            for (int xx = 0; xx < 24; xx++) {
                iconbg[yy * 24 + xx] = c;
            }
        }
        draw_weather_icon(16, 34, code, iconbg);
    }

    /* 右上：温度 + 描述 + 湿度 */
    if (tw.weather_valid) {
        snprintf(buf, sizeof(buf), "%d", tw.temp_c);
        bsp_display_text(58, 34, buf, WFG, -1, 3);
        {
            /* 度数单位单独用小字放右上角：避免 ° 跟着 3 倍放大飘到数字上方 */
            int nw3 = bsp_display_text_width(buf, 3);
            bsp_display_text(58 + nw3 + 2, 36, "°C", WFG, -1, 1);
        }
        const char *d = (tw.desc && tw.desc[0]) ? tw.desc : time_weather_wmo_text(tw.code);
        /* 右侧只剩 78px：2 字能放大，更长的退回 1 倍并按宽度截断 */
        char dbuf[32];
        if (bsp_display_text_width(d, 2) <= 76) {
            bsp_display_text(162, 34, d, WFG, -1, 2);
        } else {
            text_clip_px(d, dbuf, sizeof(dbuf), 76, 1);
            bsp_display_text(162, 34, dbuf, WFG, -1, 1);
        }
        snprintf(buf, sizeof(buf), "湿度 %d%%", tw.humidity);
        bsp_display_text(162, 70, buf, WFG2, -1, 1);
    } else if (tw.daily_valid) {
        const char *d = tw.fc[0].desc[0] ? tw.fc[0].desc : time_weather_wmo_text(tw.fc[0].code);
        char dbuf[32];
        text_clip_px(d, dbuf, sizeof(dbuf), 174, 2);
        bsp_display_text(58, 44, dbuf, WFG, -1, 2);
    }

    /* 三天预报 */
    if (tw.daily_valid) {
        static const char *lbl[3] = { "今天", "明天", "后天" };
        for (int i = 0; i < 3; i++) {
            int y = 100 + i * 30;
            bsp_display_text(10, y, lbl[i], WFG2, -1, 1);
            const char *fd = tw.fc[i].desc[0] ? tw.fc[i].desc
                                              : time_weather_wmo_text(tw.fc[i].code);
            /* 描述列只有 54..146：按像素截断，别压到右边的温度列 */
            char fbuf[32];
            text_clip_px(fd, fbuf, sizeof(fbuf), 90, 1);
            bsp_display_text(54, y, fbuf, WFG, -1, 1);
            snprintf(buf, sizeof(buf), "%d~%d°C", tw.fc[i].tmin, tw.fc[i].tmax);
            bsp_display_text(150, y, buf, WFG, -1, 1);
        }
        snprintf(buf, sizeof(buf), "日出 %s  日落 %s", tw.sunrise, tw.sunset);
        bsp_display_text(10, 208, buf, WFG2, -1, 1);
    }

    if (tw.aqi_valid) {
        snprintf(buf, sizeof(buf), "空气 %s  AQI %d", tw.quality, tw.aqi);
        bsp_display_text(10, 190, buf, WFG2, -1, 1);
    }
}

/* 二维码页：BOOT 切换「扫码连 WiFi」/ GitHub 仓库。必须白底黑块，不能用主题色。 */
static int s_qr_mode = 0;      /* 0 = WiFi，1 = GitHub 仓库 */

/* WiFi 二维码规范要求转义 \ ; , : " 这几个字符，否则手机扫码会解析错 */
static void wifi_qr_escape(char *dst, size_t cap, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 2 < cap; i++) {
        char c = src[i];
        if (c == '\\' || c == ';' || c == ',' || c == ':' || c == '"') {
            dst[j++] = '\\';
        }
        dst[j++] = c;
    }
    dst[j] = '\0';
}

static void render_qr(void)
{
    bsp_display_fill_rect(0, 24, 240, 216, 0xFFFF);

    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t tmp[qrcodegen_BUFFER_LEN_MAX];

    app_settings_t cfg;
    config_store_snapshot(&cfg);

    char text[320];   /* 转义后 SSID(≤95) + 密码(≤159) + 格式串，留足余量防截断 */
    if (s_qr_mode == 0) {
        if (cfg.wifi_ssid[0] == '\0') {
            bsp_display_text_center(110, "WiFi 尚未配置", 0x0000, -1, 1);
            return;
        }
        char ssid[96];
        char pass[160];
        wifi_qr_escape(ssid, sizeof(ssid), cfg.wifi_ssid);
        if (cfg.wifi_pass[0]) {
            wifi_qr_escape(pass, sizeof(pass), cfg.wifi_pass);
            snprintf(text, sizeof(text), "WIFI:T:WPA;S:%s;P:%s;;", ssid, pass);
        } else {
            snprintf(text, sizeof(text), "WIFI:T:nopass;S:%s;;", ssid);
        }
    } else if (s_qr_mode == 1) {
        snprintf(text, sizeof(text), "https://github.com/YINGBH/yingwang-esp32s3");
    } else {
        /* 第三档：直接打开板载网页，手机扫码即用，不用记 IP */
        const char *ip = wifi_sta_ip();
        snprintf(text, sizeof(text), "http://%s/", (ip != NULL && ip[0] != '\0') ? ip : "192.168.1.1");
    }

    bool ok = qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM,
                                   qrcodegen_VERSION_MIN, 10,
                                   qrcodegen_Mask_AUTO, true);
    if (!ok) {
        bsp_display_text_center(110, "二维码生成失败", TH_WARN, TH_BG, 1);
        return;
    }

    int size  = qrcodegen_getSize(qr);
    int quiet = 4;                      /* 标准安静区（≥4 模块），留足白边不贴屏 */
    int total = size + quiet * 2;
    int area  = 192;                    /* 略收小，给下侧留足安静区 */
    int mod   = area / total;
    if (mod < 1) mod = 1;
    int px = total * mod;
    int x0 = (240 - px) / 2;
    int y0 = 24 + (196 - px) / 2;

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            if (qrcodegen_getModule(qr, x, y)) {
                bsp_display_fill_rect(x0 + (x + quiet) * mod,
                                      y0 + (y + quiet) * mod, mod, mod, 0x0000);
            }
        }
    }

    const char *hint = (s_qr_mode == 0) ? "扫码连 WiFi    按 BOOT 切换"
                      : (s_qr_mode == 1) ? "GitHub 仓库    按 BOOT 切换"
                      : "扫码打开板子网页    按 BOOT 切换";
    bsp_display_text(8, 222, hint, 0x0000, -1, 1);
}

/* ---------------------------------------------------------------- DDL 倒计时 */
/* 目标日期（今年；已过就按明年算）距今天还有几天 */
static int ddl_days_left(int mm, int dd)
{
    if (mm < 1 || mm > 12 || dd < 1 || dd > 31) {
        return -1;
    }
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_year < 120) {
        return -1;
    }
    struct tm today = t;
    today.tm_hour = 0;
    today.tm_min = 0;
    today.tm_sec = 0;
    struct tm tgt = { 0 };
    tgt.tm_year = t.tm_year;
    tgt.tm_mon = mm - 1;
    tgt.tm_mday = dd;
    tgt.tm_hour = 12;            /* 中午算，避开零点/DST 边界 */
    time_t tn = mktime(&today);
    time_t tt = mktime(&tgt);
    if (tt < tn) {               /* 今年已过：按明年算 */
        tgt.tm_year++;
        tt = mktime(&tgt);
    }
    if (tt < tn) {
        return -1;
    }
    return (int) ((tt - tn + 43200) / 86400);
}

static void render_ddl(void)
{
    draw_header("DDL", s_state);

    app_settings_t cfg;
    config_store_snapshot(&cfg);

    int shown = 0;
    for (int i = 0; i < 3; i++) {
        if (cfg.ddl_md[i] == 0) {
            continue;
        }
        int mm = cfg.ddl_md[i] / 100;
        int dd = cfg.ddl_md[i] % 100;
        int days = ddl_days_left(mm, dd);
        int y = 32 + shown * 64;

        char nm[20], ncut[20];
        snprintf(nm, sizeof(nm), "%s", cfg.ddl_name[i][0] ? cfg.ddl_name[i] : "DDL");
        text_clip_px(nm, ncut, sizeof(ncut), 96, 1);
        bsp_display_text(10, y, ncut, TH_FG, -1, 1);

        char buf[24];
        if (days < 0) {
            snprintf(buf, sizeof(buf), "--");
        } else if (days == 0) {
            snprintf(buf, sizeof(buf), "今天");
        } else {
            snprintf(buf, sizeof(buf), "%d", days);
        }
        bsp_display_text(10, y + 16, buf, days <= 7 ? TH_WARN : TH_ACCENT, -1, 2);
        if (days > 0) {
            int w = bsp_display_text_width(buf, 2);
            bsp_display_text(10 + w + 4, y + 26, "天", TH_DIM, -1, 1);
        }

        snprintf(buf, sizeof(buf), "%02d-%02d", mm, dd);
        bsp_display_text(150, y + 2, buf, TH_DIM, -1, 1);
        if (days >= 0) {
            int left = days > 365 ? 365 : days;
            int w = 80 * (365 - left) / 365;
            bsp_display_fill_rect(150, y + 24, 80, 6, TH_DIM);
            if (w > 0) {
                bsp_display_fill_rect(150, y + 24, w, 6, days <= 7 ? TH_WARN : TH_ACCENT);
            }
        }
        shown++;
    }

    if (shown == 0) {
        bsp_display_text_center(88, "未设置 DDL", TH_DIM, -1, 1);
        bsp_display_text_center(112, "网页：DDL 1 / 2 / 3", TH_DIM, -1, 1);
        bsp_display_text_center(132, "或 SET ddl1=期末:01-15", TH_DIM, -1, 1);
    }
}

/* ---------------------------------------------------------------- 课表 */
typedef struct {
    int sh, sm, eh, em;
    char name[20];
    char room[16];
} tt_lesson_t;

/* 解析一行课表："08:00-09:40 高数 A101|10:00-11:40 英语 B202" */
static int tt_parse(const char *line, tt_lesson_t *out, int max)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", line);
    int n = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, "|", &save); tok != NULL && n < max;
         tok = strtok_r(NULL, "|", &save)) {
        int sh = 0, sm = 0, eh = 0, em = 0;
        char nm[24] = { 0 }, rm[20] = { 0 };
        int got = sscanf(tok, " %d:%d-%d:%d %23s %19s", &sh, &sm, &eh, &em, nm, rm);
        if (got < 4 || sh > 23 || sm > 59 || eh > 23 || em > 59) {
            continue;
        }
        out[n].sh = sh;
        out[n].sm = sm;
        out[n].eh = eh;
        out[n].em = em;
        snprintf(out[n].name, sizeof(out[n].name), "%s", nm);
        snprintf(out[n].room, sizeof(out[n].room), "%s", got >= 6 ? rm : "");
        n++;
    }
    return n;
}

static void render_tt(void)
{
    draw_header("课表", s_state);

    app_settings_t cfg;
    config_store_snapshot(&cfg);

    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    int wd = (t.tm_wday + 6) % 7;            /* 0 = 周一 */
    static const char *WDN[] = { "一", "二", "三", "四", "五", "六", "日" };

    if (t.tm_year >= 120) {
        char head[16];
        snprintf(head, sizeof(head), "周%s", WDN[wd]);
        bsp_display_text(196, 4, head, TH_DIM, -1, 1);
    }

    if (t.tm_year < 120) {
        bsp_display_text_center(100, "时间未同步", TH_DIM, -1, 1);
        return;
    }
    if (cfg.tt_line[wd][0] == '\0') {
        bsp_display_text_center(96, "今天没有课", TH_DIM, -1, 1);
        bsp_display_text_center(120, "SET tt1=08:00-09:40 高数 A101", TH_DIM, -1, 1);
        return;
    }

    tt_lesson_t ls[6];
    int n = tt_parse(cfg.tt_line[wd], ls, 6);
    if (n == 0) {
        bsp_display_text_center(100, "课表格式不对", TH_WARN, -1, 1);
        return;
    }

    int nowm = t.tm_hour * 60 + t.tm_min;
    int y = 30;
    int shown = 0;
    for (int i = 0; i < n && shown < 4; i++, shown++) {
        int sm = ls[i].sh * 60 + ls[i].sm;
        int em = ls[i].eh * 60 + ls[i].em;
        char buf[48];

        snprintf(buf, sizeof(buf), "%02d:%02d", ls[i].sh, ls[i].sm);
        bsp_display_text(10, y, buf, (nowm >= sm && nowm < em) ? TH_OK : TH_DIM, -1, 1);

        snprintf(buf, sizeof(buf), "%s %s", ls[i].name, ls[i].room);
        char lc[48];
        text_clip_px(buf, lc, sizeof(lc), 150, 1);
        bsp_display_text(58, y, lc, nowm >= em ? TH_DIM : TH_FG, -1, 1);

        if (nowm >= sm && nowm < em) {
            snprintf(buf, sizeof(buf), "上课中 · 还剩 %d 分", em - nowm);
            bsp_display_text(58, y + 14, buf, TH_OK, -1, 1);
        } else if (nowm < sm) {
            snprintf(buf, sizeof(buf), "%d 分钟后", sm - nowm);
            bsp_display_text(58, y + 14, buf, i == 0 ? TH_ACCENT : TH_DIM, -1, 1);
        } else {
            bsp_display_text(58, y + 14, "已结束", TH_DIM, -1, 1);
        }
        y += 46;
    }
}

/* ---------------------------------------------------------------- 网页 */
/* 网页页：长按 BOOT 启停板载网页；启动后暂停天气/日历/门户/墨水屏，只留 WiFi 与网页 */
static void render_web(void)
{
    draw_header("网页", s_state);

    const char *ip = wifi_sta_ip();
    bool has_ip = (ip != NULL && ip[0] != '\0');

    if (s_web_mode) {
        bsp_display_text(10, 34, "网页服务：运行中", TH_OK, -1, 1);
        bsp_display_text(10, 58, has_ip ? ip : "等待联网", TH_FG, -1, 2);
        char url[40];
        snprintf(url, sizeof(url), "http://%s/", has_ip ? ip : "?");
        bsp_display_text(10, 90, url, TH_ACCENT, -1, 1);
        bsp_display_text(10, 118, "其它后台已暂停：天气/日历/", TH_DIM, -1, 1);
        bsp_display_text(10, 136, "门户/墨水屏，只留 WiFi 与网页", TH_DIM, -1, 1);
        bsp_display_text(10, 168, "长按 BOOT 关闭网页", TH_WARN, -1, 1);
    } else {
        bsp_display_text(10, 40, "网页服务：未启动", TH_DIM, -1, 1);
        bsp_display_text(10, 64, has_ip ? ip : "等待联网", TH_FG, -1, 2);
        bsp_display_text(10, 102, "长按 BOOT 启动网页", TH_ACCENT, -1, 1);
        bsp_display_text(10, 128, "启动后暂停天气/日历/门户/", TH_DIM, -1, 1);
        bsp_display_text(10, 146, "墨水屏，只保留 WiFi 与网页", TH_DIM, -1, 1);
    }
}

static void render_stats(void)
{
    if (s_force_redraw || !s_stats_drawn) {
        bsp_display_fill_rect(0, 24, 240, 216, TH_BG);
        s_stats_drawn = true;
    }

    char buf[64];
    uint16_t ok = 0, fail = 0, drop = 0;
    stats_today(&ok, &fail, &drop);

    /* 今天 */
    bsp_display_text(8, 30, "今天", TH_DIM, TH_BG, 1);
    snprintf(buf, sizeof(buf), "成 %u   败 %u   断 %u",
             (unsigned) ok, (unsigned) fail, (unsigned) drop);
    bsp_display_text(56, 30, buf, ok ? TH_OK : TH_WARN, TH_BG, 1);

    /* 本周 */
    uint32_t wok = 0, wfail = 0, wdrop = 0;
    stats_week(&wok, &wfail, &wdrop);
    bsp_display_text(8, 50, "本周", TH_DIM, TH_BG, 1);
    snprintf(buf, sizeof(buf), "成 %lu   败 %lu",
             (unsigned long) wok, (unsigned long) wfail);
    bsp_display_text(56, 50, buf, TH_ACCENT, TH_BG, 1);

    /* 明细 */
    stats_day_t hist[7];
    int n = stats_history(hist, 7);

    /* 连续成功：从最近一天往前数，成功>0 且失败=0 才算 */
    int streak = 0;
    for (int i = n - 1; i >= 0; i--) {
        if (hist[i].ok > 0 && hist[i].fail == 0) {
            streak++;
        } else {
            break;
        }
    }
    bsp_display_text(8, 70, "连续成功", TH_DIM, TH_BG, 1);
    snprintf(buf, sizeof(buf), "%d 天", streak);
    bsp_display_text(80, 70, buf, streak ? TH_OK : TH_DIM, TH_BG, 1);

    /* 右侧：击败全国的百分比。
       能拉到仓库里的统计就用真数据（标「网」），拉不到退回本地估算（标「估」） */
    {
        int local = stats_percentile(wok, wfail, streak, n);
        int pct = netstats_percentile(local);
        bool online = pct >= 0;
        if (!online) {
            pct = local;
        }
        snprintf(buf, sizeof(buf), "%s%d%%%s", online ? "网" : "估", pct,
                 online ? "" : "(本地)");
        int w = text_w(buf, 1);
        int px = 240 - 8 - w;
        if (px < 120) {
            px = 120;                    /* 别越过中线，也别顶出屏幕右边 */
        }
        bsp_display_text(px, 70, buf,
                         pct >= 70 ? TH_OK : (pct >= 40 ? TH_ACCENT : TH_DIM),
                         TH_BG, 1);
    }

    /* 称号（按分数给，纯趣味） */
    {
        int pct = stats_percentile(wok, wfail, streak, n);
        const char *title = stats_title(pct);
        bsp_display_text(8, 92, "称号", TH_DIM, TH_BG, 1);
        bsp_display_text(56, 92, title,
                         pct >= 90 ? TH_WARN : (pct >= 60 ? TH_OK : TH_ACCENT),
                         TH_BG, 1);
    }

    bsp_display_text(8, 114, "最近记录", TH_DIM, TH_BG, 1);
    int y = 132;
    if (n == 0) {
        bsp_display_text(16, y, "还没有记录", TH_DIM, TH_BG, 1);
    }
    for (int i = n - 1; i >= 0 && y <= 206; i--) {
        int mon = (int) (hist[i].day / 100 % 100);
        int day = (int) (hist[i].day % 100);
        snprintf(buf, sizeof(buf), "%02d-%02d 成%2u 败%2u", mon, day,
                 (unsigned) hist[i].ok, (unsigned) hist[i].fail);
        uint16_t c = hist[i].fail ? TH_WARN : (hist[i].ok ? TH_OK : TH_DIM);
        bsp_display_text(16, y, buf, c, TH_BG, 1);
        y += 18;
    }
}

static void render_alarms(void)
{
    char buf[48];
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    time_weather_t tw;
    time_weather_get(&tw);

    /* 启用数量，给标题行一个有用的补充信息 */
    int enabled = 0;
    for (int i = 0; i < ALARM_MAX; i++) {
        if (s_alarms[i].en) {
            enabled++;
        }
    }

    /* ---------------- 标题行 ---------------- */
    snprintf(buf, sizeof(buf), "闹钟 %d/%d", enabled, ALARM_MAX);
    bsp_display_text(COL_NUM, 26, buf, TH_DIM, TH_BG, 1);

    /* 右上角：铃铛图标（有启用的闹钟时高亮，全关时暗） */
    {
        int bx = 232 - 12;
        int by = 25;
        draw_bell_icon(bx, by, enabled > 0 ? TH_ACCENT : TH_PANEL);

        if (tw.time_valid) {
            snprintf(buf, sizeof(buf), "现在 %02d:%02d", tw.hour, tw.minute);
            int w = text_w(buf, 1);
            bsp_display_text(bx - 6 - w, 26, buf, TH_FG, TH_BG, 1);
        }
    }

    /* 标题下的分隔线（2px，规范要求结构线不要细于 2px） */
    bsp_display_fill_rect(0, 44, 240, 2, TH_PANEL);

    /* ---------------- 4 个闹钟 ---------------- */
    static const char *WD = "一二三四五六日";
    int y = 52;
    for (int i = 0; i < ALARM_MAX; i++) {
        const alarm_t *a = &s_alarms[i];
        uint16_t c_num  = a->en ? TH_FG : TH_DIM;
        uint16_t c_time = a->en ? TH_FG : TH_DIM;

        /* ① 序号 */
        snprintf(buf, sizeof(buf), "%d", i + 1);
        bsp_display_text(COL_NUM, y + 8, buf, c_num, TH_BG, 1);

        /* ② 时间：2 倍字号，固定列线 */
        if (a->en) {
            snprintf(buf, sizeof(buf), "%02d:%02d", a->hour, a->min);
        } else {
            snprintf(buf, sizeof(buf), "--:--");
        }
        bsp_display_text(COL_TIME, y, buf, c_time, TH_BG, 2);

        /* ③ 星期：固定列线，垂直居中（行高 32，1 倍字高 16 → y+8） */
        if (a->en) {
            if (a->mask == 0 || (a->mask & 0x7F) == 0x7F) {
                bsp_display_text(COL_WD, y + 8, "每天", TH_INFO, TH_BG, 1);
            } else {
                int days[7];
                int cnt = 0;
                for (int d = 0; d < 7; d++) {
                    if (a->mask & (1 << d)) {
                        days[cnt++] = d;
                    }
                }
                char wd[20];
                int n = 0;
                if (cnt <= 3) {
                    for (int k = 0; k < cnt; k++) {
                        memcpy(wd + n, &WD[days[k] * 3], 3);
                        n += 3;
                    }
                } else {
                    memcpy(wd + n, &WD[days[0] * 3], 3);
                    n += 3;
                    wd[n++] = '~';
                    memcpy(wd + n, &WD[days[cnt - 1] * 3], 3);
                    n += 3;
                }
                wd[n] = '\0';
                bsp_display_text(COL_WD, y + 8, wd, TH_INFO, TH_BG, 1);
            }
        }

        /* ④ 开关：固定列线 */
        bsp_display_text(COL_EN, y + 8, a->en ? "开" : "关",
                         a->en ? TH_OK : TH_DIM, TH_BG, 1);

        y += 34;
    }

    /* ---------------- 分隔线 ---------------- */
    bsp_display_fill_rect(0, 186, 240, 2, TH_PANEL);

    /* ---------------- 倒计时（次要重点，用 2 倍字号） ---------------- */
    int64_t now = esp_timer_get_time() / 1000;
    int64_t left;
    const char *tst;
    uint16_t tc;

    switch (s_timer_state) {
    case 1:
        left = s_timer_end_ms - now;
        if (left < 0) {
            left = 0;
        }
        tst = "运行中";
        tc = (left <= 10000) ? TH_WARN : TH_OK;
        break;
    case 2:
        left = s_timer_left_ms;
        tst = "暂停";
        tc = TH_ACCENT;
        break;
    case 3:
        left = 0;
        tst = "到点";
        tc = TH_WARN;
        break;
    default:
        left = (int64_t) s_timer_min * 60000;
        tst = "待机";
        tc = TH_FG;
        break;
    }

    int sec = (int) ((left + 999) / 1000);
    /* 标签 3 个汉字 = 24px（x=8..32），数字从 x=72 起，中间留 40px 空隙 */
    bsp_display_text(COL_NUM, 201, "倒计时", TH_DIM, TH_BG, 1);
    snprintf(buf, sizeof(buf), "%02d:%02d", sec / 60, sec % 60);
    bsp_display_text(72, 193, buf, tc, TH_BG, 2);
    bsp_display_text(168, 201, tst, tc, TH_BG, 1);
}



/* 账号打码：系统页常被拍照/截图，长号只留前 3 后 4 */
static void mask_user(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= 9) {
        snprintf(dst, cap, "%.3s****%.4s", src, src + n - 4);
    } else if (n > 0) {
        snprintf(dst, cap, "****");
    } else {
        snprintf(dst, cap, "未配置");
    }
}

/* 系统信息页：固件、内存、WiFi、账号、模型 */
/* 固件体积：校验一次要 200ms，缓存起来，别每帧都做 */
static uint32_t fw_size_kb(void)
{
    static uint32_t cached = 0;
    static bool done = false;
    if (!done) {
        done = true;
        const esp_partition_t *run = esp_ota_get_running_partition();
        if (run) {
            esp_image_metadata_t meta;
            esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
            if (esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta) == ESP_OK) {
                cached = meta.image_len / 1024;
            }
        }
    }
    return cached;
}

static void render_weight(void)
{
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);
    int y = 28;
    char buf[48];

    scale_reading_t s;
    if (!scale_scan_get(&s)) {
        y = draw_row(y, "体重", "无数据", TH_DIM);
        y = draw_row(y, "提示", "站上秤并在扫描页", TH_DIM);
        y = draw_row(y, "说明", "体脂秤只在称重时广播", TH_DIM);
        return;
    }

    int w100 = scale_weight_x100(&s);   /* 按分辨率换算，单位由秤决定（unit） */
    int o10  = scale_imp_x10(&s);       /* 0.1Ω */
    const char *uname = (s.unit == 0) ? "kg" :
                        (s.unit == 1) ? "斤" :
                        (s.unit == 2) ? "lb" : "st";

    snprintf(buf, sizeof(buf), "%d.%02d %s", w100 / 100, w100 % 100, uname);
    y = draw_row(y, "体重", buf, s.stable ? TH_OK : TH_WARN);

    snprintf(buf, sizeof(buf), "%d.%d ohm", o10 / 10, o10 % 10);
    y = draw_row(y, "阻抗", buf, TH_INFO);

    y = draw_row(y, "状态", s.stable ? "稳定" : "测量中", s.stable ? TH_OK : TH_WARN);

    snprintf(buf, sizeof(buf), "%lld 秒前", (long long) (s.age_ms / 1000));
    y = draw_row(y, "更新", buf, TH_DIM);

    y = draw_row(y, "体脂率", "按App身高年龄算", TH_DIM);
}

static void render_sys(void)
{
    char buf[64];
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    app_settings_t cfg;
    config_store_snapshot(&cfg);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_mb = 0;
    esp_flash_get_size(NULL, &flash_mb);
    flash_mb /= (1024 * 1024);

    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();

    /* 当前固件的真实体积（只解析一次，缓存在 fw_size_kb 里） */
    uint32_t fw_kb = fw_size_kb();

    int y = 28;
    snprintf(buf, sizeof(buf), "v%s 正式版", desc ? desc->version : "?");
    y = draw_row(y, "固件", buf, TH_OK);

    snprintf(buf, sizeof(buf), "%.11s %s", desc ? desc->date : "--", FW_AUTHOR);
    y = draw_row(y, "编译", buf, TH_DIM);

    fmt_duration(app_state_uptime_s(), buf, sizeof(buf));
    y = draw_row(y, "运行", buf, TH_INFO);

    size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t heap_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    snprintf(buf, sizeof(buf), "%uK 低%uK",
             (unsigned) (heap_free / 1024), (unsigned) (heap_min / 1024));
    y = draw_row(y, "内存", buf, heap_min < 20 * 1024 ? TH_WARN : TH_OK);

    if (run && fw_kb) {
        snprintf(buf, sizeof(buf), "%uK/%uM %u%%", (unsigned) fw_kb,
                 (unsigned) (run->size / (1024 * 1024)),
                 (unsigned) (fw_kb * 1024 * 100 / run->size));
        y = draw_row(y, "固件占用", buf, TH_FG);
    } else {
        y = draw_row(y, "固件占用", "--", TH_DIM);
    }


    /* 模型 */
    size_t msz = captcha_model_size();
    if (msz > 0) {
        snprintf(buf, sizeof(buf), "%uK 已加载", (unsigned) (msz / 1024));
        y = draw_row(y, "模型", buf, TH_OK);
    } else {
        y = draw_row(y, "模型", "未烧录", TH_WARN);
    }

    y = draw_row(y, "WiFi", wifi_sta_connected() ? wifi_sta_ssid() : "--",
                 wifi_sta_connected() ? TH_FG : TH_DIM);
    y = draw_row(y, "IP", wifi_sta_connected() ? wifi_sta_ip() : "--", TH_FG);

    if (wifi_sta_connected()) {
        int rssi = wifi_sta_rssi();
        snprintf(buf, sizeof(buf), "%d dBm", rssi);
        y = draw_row(y, "信号", buf,
                     rssi > -60 ? TH_OK : (rssi > -75 ? TH_ACCENT : TH_WARN));
    } else {
        y = draw_row(y, "信号", "--", TH_DIM);
    }

    char umask[40];
    mask_user(umask, sizeof(umask), cfg.user);
    y = draw_row(y, "账号", umask, TH_FG);

    /* 底部：复位原因 + 提示 */
    snprintf(buf, sizeof(buf), "%s", app_reset_text((int) esp_reset_reason()));
    bsp_display_text(6, 216, buf, TH_DIM, TH_BG, 1);
    {
        uint32_t boots = 0, abn = 0;
        app_bootlog_get(&boots, &abn, NULL);
        if (abn > 0) {
            /* 有异常重启才占用这块位置：正常时仍显示操作提示 */
            snprintf(buf, sizeof(buf), "重启%u 崩%u", (unsigned) boots, (unsigned) abn);
            bsp_display_text(150, 216, buf, TH_WARN, TH_BG, 1);
        } else {
            bsp_display_text(150, 216, "BOOT 重试", TH_DIM, TH_BG, 1);
        }
    }
}

/* UTF-8 字符字节数（只处理 1/2/3/4 字节常见情况） */
static int utf8_bytes(unsigned char c)
{
    if ((c & 0x80) == 0x00) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    /* 孤立的续字节 0x80..0xBF（截断串常见）：按 1 字节处理，
       别当成 4 字节前导，否则 s+=nb 会越过字符串末尾的 '\0' 越界读 */
    return 1;
}

/* 按"显示宽度"切块：ASCII 宽 1，中文宽 2；最多切成 max_chunk 块。
   返回实际块数，块内容写进 out（每块最多 cols 个显示位，'\0' 结尾） */
static int utf8_chunk(const char *s, int cols, char out[][64], int max_chunk)
{
    int n = 0;                 /* 已产生的块数 */
    int col = 0;
    int len = 0;
    out[0][0] = '\0';

    while (*s != '\0' && n < max_chunk) {
        int nb = utf8_bytes((unsigned char) *s);
        int w = (nb >= 3) ? 2 : 1;      /* 中文/全角算 2 位 */

        /* 末尾残缺多字节：实际能拷几个字节就拷几个，按实际消费前进，
           不能无条件 s += nb 越过 '\0'（会读到字符串外的内存） */
        int adv = 0;
        while (adv < nb && s[adv] != '\0') {
            adv++;
        }
        if (adv == 0) {
            break;
        }
        bool truncated = (adv < nb);    /* 末尾残缺：拷完这块就收尾 */
        nb = adv;

        if (col + w > cols) {
            out[n][len] = '\0';
            n++;
            if (n >= max_chunk) {
                break;
            }
            col = 0;
            len = 0;
            out[n][0] = '\0';
        }
        for (int i = 0; i < nb; i++) {
            if (len < 63) {
                out[n][len++] = s[i];
            }
        }
        col += w;
        s += nb;
        if (truncated) {
            break;
        }
    }
    if (n < max_chunk) {
        out[n][len] = '\0';
        n++;
    }
    return n;
}

static void render_diag(void)
{
    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    /* ---------- 标题栏 ---------- */
    bsp_display_fill_rect(0, 24, 240, 20, TH_PANEL);
    bsp_display_text(8, 27, "板载日志", TH_FG, TH_PANEL, 1);
    uint16_t stc = TH_FG;
    const char *st = state_text(s_state, &stc);
    int sw = bsp_display_text_width(st, 1);
    bsp_display_text(232 - sw, 27, st, stc, TH_PANEL, 1);

    /* ---------- 日志面板 ---------- */
    const int panel_y = 46;
    const int row_h = 16;
    const int rows = 10;                 /* 面板能放的行数 */
    bsp_display_fill_rect(0, panel_y, 240, row_h * rows + 4, 0x0841);
    bsp_display_fill_rect(0, panel_y, 240, 1, 0x2945);

    EXT_RAM_BSS_ATTR static char logbuf[4096];
    logring_tail(logbuf, sizeof(logbuf), 10);

    /* 切出日志行指针 */
    const char *ln[12];
    int cnt = 0;
    const char *p = logbuf;
    while (*p != '\0' && cnt < 12) {
        const char *nl = strchr(p, '\n');
        if (nl == NULL) {
            /* 这一行没有换行符：说明是环形缓冲被覆盖后剩下的残行，
               丢掉，否则会和下一条日志粘在一起 */
            break;
        }
        /* 只收"看起来完整"的行：至少有 "I (" 这样的前缀 */
        if ((nl - p) >= 6 && (p[0] == 'I' || p[0] == 'W' || p[0] == 'E')) {
            ln[cnt++] = p;
        }
        p = nl + 1;
    }

    const int per_entry = 2;             /* 每条日志最多占 2 行 */
    int max_entry = rows / per_entry;    /* 10/2 = 5 条 */
    int first = (cnt > max_entry) ? (cnt - max_entry) : 0;

    int64_t nowm = esp_timer_get_time() / 1000;
    int y = panel_y + 2;

    for (int i = first; i < cnt; i++) {
        const char *raw = ln[i];

        /* 级别 + 色块颜色 */
        const char *s = raw;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        char lv = (*s == 'E' || *s == 'W' || *s == 'I') ? *s : 'I';
        uint16_t chip = (lv == 'E') ? TH_WARN
                      : (lv == 'W') ? TH_ACCENT : TH_OK;

        /* 去掉 "I (12345) " 前缀 */
        const char *msg = s;
        const char *paren = strchr(s, ')');
        if (paren != NULL && paren < s + 20) {
            msg = paren + 1;
            while (*msg == ' ') {
                msg++;
            }
        }

        /* 压缩空格，提高信息密度 */
        static char compact[192];
        int ci = 0;
        bool last_space = false;
        for (const char *q = msg; *q != '\0' && ci < (int) sizeof(compact) - 1; q++) {
            char c = *q;
            /* 跳过控制字符（\r 是串口换行留下的，显示出来会变成 '?'） */
            if ((unsigned char) c < 0x20) {
                continue;
            }
            if (c == ' ' || c == '\t' || c == ':') {
                if (!last_space) {
                    compact[ci++] = ' ';
                    last_space = true;
                }
            } else {
                compact[ci++] = c;
                last_space = false;
            }
        }
        compact[ci] = '\0';

        /* 切成 28 显示位的块 */
        static char chunks[8][64];
        int nc = utf8_chunk(compact, 28, chunks, 8);

        /* 超过 2 块就滚动：每 700ms 前进一块 */
        int win = 0;
        if (nc > per_entry) {
            win = (int) ((nowm / 700) % (nc - per_entry + 1));
        }

        /* 颜色：越旧越暗 */
        int age = cnt - 1 - i;
        uint16_t fg = (age == 0) ? TH_FG
                    : (age <= 2) ? 0xCE79
                    : (age <= 4) ? 0x8C71 : 0x630C;

        for (int r = 0; r < per_entry && (win + r) < nc; r++) {
            if (r == 0) {
                /* 第一行：彩色级别块 */
                bsp_display_fill_rect(3, y + 6, 3, 5, chip);
            } else {
                /* 续行：暗色竖线，提示"接上一条" */
                bsp_display_fill_rect(4, y + 2, 1, 12, 0x4208);
            }
            /* 正文两行都从 x=10 开始，纵向对齐 */
            bsp_display_text(10, y, chunks[win + r], fg, 0x0841, 1);
            y += row_h;
        }
        if (y > panel_y + row_h * rows - row_h) {
            break;
        }
    }

    if (cnt == 0) {
        bsp_display_text(10, panel_y + 8, "暂无日志", TH_DIM, 0x0841, 1);
    }

    /* ---------- 底部：内存 ---------- */
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t big_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    char foot[48];
    snprintf(foot, sizeof(foot), "内存 %uK  最大块 %uK",
             (unsigned) (free_int / 1024), (unsigned) (big_int / 1024));
    bsp_display_text(8, 214, foot, big_int > 20000 ? 0x5AEB : TH_ACCENT, TH_BG, 1);
}


/* 有背景图时传 bg_pixels（指向 s_clock_bg 中 24x24 区域），非图标像素用背景图的
   实际像素；无背景图传 NULL，用 TH_BG。原来固定 TH_BG，在有背景图的时钟页会盖黑方块。 */
static void draw_weather_icon(int ox, int oy, int code, const uint16_t *bg_pixels)
{
    enum { S = 24 };
    static uint16_t buf[S * S];
    const uint16_t SUN = 0xFE60, CLOUD = 0xCE79, RAIN = 0x4D5F, SNOW = 0xE71C;

    bool rain = (code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95;
    bool snow = (code >= 71 && code <= 77);
    bool cloudy = (code >= 2 && code <= 48) || rain || snow;
    bool sun = (code <= 1);

    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            uint16_t c = bg_pixels ? bg_pixels[y * S + x] : TH_BG;
            if (sun) {
                int dx = x - 12, dy = y - 12;
                if (dx * dx + dy * dy <= 36) c = SUN;
                else if ((x == 12 || y == 12 || abs(dx) == abs(dy)) &&
                         (abs(dx) > 8 || abs(dy) > 8) &&
                         (dx * dx + dy * dy < 121)) c = SUN;
            }
            if (cloudy) {
                int cx1 = x - 9, cy1 = y - 14;
                int cx2 = x - 15, cy2 = y - 11;
                bool body = (y >= 12 && y <= 18 && x >= 4 && x <= 20);
                if (cx1 * cx1 + cy1 * cy1 <= 16 || cx2 * cx2 + cy2 * cy2 <= 9 || body) c = CLOUD;
            }
            if (rain && y >= 19 && y <= 22 && (x % 5) == 2) c = RAIN;
            if (snow && y >= 19 && y <= 22 && (x % 6) == 3) c = SNOW;
            buf[y * S + x] = c;
        }
    }
    bsp_display_blit(ox, oy, S, S, buf);
}

/* 时钟页底部的声音条：麦克风实时音量 + 跑马灯 */



/* 时钟页的背景副本（PSRAM，115200 字节）。
   原来时钟页每跳一秒就 bg_draw() 一次：从 flash 读 115KB + 整屏重画 +
   整屏 15 带 SPI 推送。240x240 的画面里只有时间/日期那几十行变了，
   却全屏在动 —— 看上去就是"闪"。改成内存里留一份底图，
   每秒只把文字区域擦回背景再画字。 */
static uint16_t *s_clock_bg = NULL;
static bool s_clock_bg_ok = false;      /* 缓存可用（已成功读过一次） */

static void render_clock(void)
{
    char buf[64];
    time_weather_t tw;
    time_weather_get(&tw);

    bool has_bg = bg_has_image();

    bool bg_drawn = false;
    bool full_page = s_clock_full;      /* 这一帧要整页重画（顶部元素也重画） */
    if (s_clock_full) {
        if (has_bg) {
            /* 整页重画时才需要完整底图；顺便把底图缓存下来
               （换背景后 s_force_redraw 会再走一次这里，缓存随之更新） */
            if (s_clock_bg == NULL) {
                s_clock_bg = heap_caps_malloc(BG_BYTES, MALLOC_CAP_SPIRAM);
            }
            s_clock_bg_ok = (s_clock_bg != NULL) &&
                            (bg_read_pixels(s_clock_bg) == ESP_OK);
            if (s_clock_bg_ok) {
                bsp_display_blit(0, 0, 240, 240, s_clock_bg);
            } else {
                bg_draw();              /* 缓存拿不到就退回老路，功能不受影响 */
            }
            bg_drawn = true;
        } else {
            bsp_display_fill_rect(0, 0, 240, 240, TH_BG);
            s_clock_bg_ok = false;
        }
        s_clock_full = false;
        s_clock_second = -999;      /* 进页面强制整页画一次 */
        s_clock_invalid_drawn = false;
        s_clock_date_last[0] = '\0';
    }

    int second_of_day = tw.time_valid ? (tw.hour * 3600 + tw.minute * 60 + tw.second) : -2;
    uint16_t bg_color = has_bg ? COLOR_BLACK : TH_BG;

    if (!tw.time_valid) {
        /* 还没对上时间：只画一次"对时中"，别每 150ms 整屏重画（有背景图时会拖慢刷屏） */
        if (s_clock_invalid_drawn) {
            return;
        }
        s_clock_invalid_drawn = true;
    } else {
        s_clock_invalid_drawn = false;
        if (second_of_day == s_clock_second) {
            return;                                 /* 时间没变，什么都不用重画 */
        }
        s_clock_second = second_of_day;
    }

    /* 有背景图：不垫黑条，只把文字那几条擦回底图，文字直接压上去（透明底） */
    int bar_y = has_bg ? 148 : 74;
    if (has_bg) {
        if (s_clock_bg_ok) {
            /* 纯内存拷贝 92 行，不碰 flash */
            bsp_display_blit(0, bar_y, 240, 240 - bar_y,
                             s_clock_bg + (size_t) bar_y * 240);
        } else if (!bg_drawn) {
            bg_draw();
        }
    } else {
        /* 无背景图：只擦时间+日期那几十行。原来擦 74~240 整块，
           每秒都在刷大半个屏幕，同样是"看着在闪"的来源之一。
           84 行 = 时间（84~132）+ 日期（136~152），再留点余量。 */
        bsp_display_fill_rect(0, bar_y, 240, 84, bg_color);
    }
    int text_bg = has_bg ? -1 : (int) bg_color;

    if (tw.time_valid) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tw.hour, tw.minute, tw.second);
        int w = text_w(buf, 3);
        int ty = bar_y + (has_bg ? 4 : 10);
        int tx = (240 - w) / 2;
        if (has_bg) {
            /* 透明底 + 1px 黑色描边：压在亮背景上也看得清 */
            bsp_display_text(tx + 2, ty + 2, buf, COLOR_BLACK, -1, 3);
        }
        bsp_display_text(tx, ty, buf, TH_FG, text_bg, 3);

        static const char *wd[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
        const char *day = (tw.weekday >= 0 && tw.weekday < 7) ? wd[tw.weekday] : "";

        cal_day_t cd;
        cal_lookup(tw.year, tw.month, tw.day, &cd);
        app_settings_t bcfg;
        config_store_snapshot(&bcfg);
        int bbm = (bcfg.birthday / 100) % 100;
        int bbd = bcfg.birthday % 100;
        bool today_bday = (bbm == tw.month && bbd == tw.day && bbd > 0);
        char datebuf[64];
        if (today_bday) {
            snprintf(datebuf, sizeof(datebuf), "%d月%d日 %s 生日快乐", tw.month, tw.day, day);
        } else if (cd.name != NULL) {
            snprintf(datebuf, sizeof(datebuf), "%d月%d日 %s %s", tw.month, tw.day, day, cd.name);
        } else {
            snprintf(datebuf, sizeof(datebuf), "%d月%d日 %s", tw.month, tw.day, day);
        }
        /* 有背景图时文字是透明底，日期串长度一变就会留残影。
           现在每秒都会把整条文字区擦回底图，残影不会再出现，
           这里只记一下字符串，不再整图重画（那是每秒 115KB flash 读取的来源）。 */
        snprintf(s_clock_date_last, sizeof(s_clock_date_last), "%s", datebuf);
        if (has_bg) {
            int dw = text_w(datebuf, 1);
            bsp_display_text((240 - dw) / 2 + 1, bar_y + 57, datebuf, COLOR_BLACK, -1, 1);
        }
        bsp_display_text_center(bar_y + (has_bg ? 56 : 62), datebuf, TH_DIM, text_bg, 1);
    } else {
        bsp_display_text_center(bar_y + 20, "对时中", TH_ACCENT, text_bg, 2);
    }

    /* 顶部 4 像素细条显示门户认证状态：绿=已认证 黄=登录中 红=失败 灰=未连接。
       只在颜色变了才画：每帧重画会把脏区撑到屏幕最上面，
       底下"只刷 6 个带"的优化就白做了。 */
    {
        uint16_t sc;
        state_text(s_state, &sc);
        if (full_page || sc != s_clock_bar_color) {
            bsp_display_fill_rect(0, 0, 240, 4, sc);
            s_clock_bar_color = sc;
        }
    }

    {
        bool charging = bsp_power_is_charging();
        /* 天气区签名：把"会变的东西"压成一个数，比逐字段比较更难漏。
           原来逐字段比，只要有一个字段（比如充电检测脚）每帧抖一下，
           整个顶部就会每秒重画一次，在有背景图的时钟页上表现为"闪"。 */
        uint32_t sig = 2166136261u;
        sig = (sig ^ (uint32_t) (tw.weather_valid ? 1 : 0)) * 16777619u;
        sig = (sig ^ (uint32_t) (charging ? 1 : 0)) * 16777619u;
        sig = (sig ^ (uint32_t) tw.code) * 16777619u;
        sig = (sig ^ (uint32_t) (tw.temp_c + 200)) * 16777619u;
        for (const char *q = tw.desc ? tw.desc : ""; *q; q++) {
            sig = (sig ^ (uint32_t) (uint8_t) *q) * 16777619u;
        }
        bool wx_changed = full_page || sig != s_clock_wx_sig;

        if (wx_changed) {
            s_clock_wx_sig = sig;

            /* 重画前先把整条天气区（图标+文字）恢复成底图：
               文字变短时透明底不会自己擦掉多余字符，会留鬼字；
               有背景图时"无天气"若直接填黑会在背景上留一块黑方块。 */
            if (has_bg && s_clock_bg_ok) {
                bsp_display_blit(4, 16, 228, 26, s_clock_bg + (size_t) 16 * 240 + 4);
            } else if (!has_bg) {
                bsp_display_fill_rect(4, 16, 228, 26, bg_color);
            }

            if (tw.weather_valid) {
                /* 有背景图时把底图像素传进去，图标外的点保持背景原样 */
                const uint16_t *icon_bg = (has_bg && s_clock_bg_ok)
                                          ? s_clock_bg + (size_t) 18 * 240 + 6 : NULL;
                draw_weather_icon(6, 18, tw.code, icon_bg);
                if (charging) {
                    snprintf(buf, sizeof(buf), "%s %d°C 充电", tw.desc, tw.temp_c);
                } else {
                    snprintf(buf, sizeof(buf), "%s %d°C", tw.desc, tw.temp_c);
                }
                if (has_bg) {
                    bsp_display_text(6 + 26 + 1, 22 + 1, buf, COLOR_BLACK, -1, 1);
                }
                bsp_display_text(6 + 26, 22, buf, TH_FG, has_bg ? -1 : COLOR_BLACK, 1);
            } else {
                /* 没有天气数据：把图标位置擦干净，再按需要显示"充电" */
                bsp_display_fill_rect(6, 18, 24, 24, has_bg ? COLOR_BLACK : bg_color);
                if (charging) {
                    if (has_bg) {
                        bsp_display_text(7, 23, "充电", COLOR_BLACK, -1, 1);
                    }
                    bsp_display_text(6, 22, "充电", TH_OK, has_bg ? -1 : COLOR_BLACK, 1);
                }
            }
        }
    }

    if (!has_bg && full_page) {
        /* 这两句是固定提示，只在整页重画时写一次 */
        bsp_display_text_center(164, "网页上传图片可换背景", TH_DIM, bg_color, 1);
        /* 页脚操作提示：时钟页没有标题栏，第一次用的人不知道该按哪个键翻页 */
        bsp_display_text_center(228, "UP/DN 切页 · 长按 BOOT 回状态", TH_DIM, bg_color, 1);
    }
}

/* ------------------------------------------------ 夜间极简时钟（省电）
 * 与 22:00~06:00 关 WiFi 同时启用。这里只做一件事：把 HH:MM 画在黑底上。
 * 不读 flash 背景图、不画天气/日期/状态条/装饰角标，分钟没变就一点都不刷。
 * 屏幕刷新由调用方在 minutes 变化时执行，空闲时 UI 任务 30 秒才醒一次。 */
static bool render_night_lite(void)
{
    time_weather_t tw;
    time_weather_get(&tw);

    if (!tw.time_valid) {
        if (!s_night_lite_dirty) {
            return false;               /* "对时中"只画一次 */
        }
        bsp_display_fill_rect(0, 0, 240, 240, COLOR_BLACK);
        bsp_display_text_center(112, "对时中", TH_ACCENT, COLOR_BLACK, 2);
        s_night_lite_dirty = false;
        return true;
    }

    int minute = tw.hour * 60 + tw.minute;
    if (!s_night_lite_dirty && minute == s_night_lite_min) {
        return false;                   /* 同一分钟不再动屏，省 SPI 和 CPU */
    }
    s_night_lite_min = minute;
    s_night_lite_dirty = false;

    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", tw.hour, tw.minute);
    uint8_t scale = 5;
    while (scale > 2 && text_w(buf, scale) > 228) {
        scale--;                        /* 字体太宽就降档，别画出屏外 */
    }
    bsp_display_fill_rect(0, 0, 240, 240, COLOR_BLACK);
    bsp_display_text((240 - text_w(buf, scale)) / 2, 104, buf,
                     COLOR_WHITE, COLOR_BLACK, scale);
    return true;
}


/* -------------------------------------------------------------- 日历屏 */

/* 同一天内容不变，只有翻天才重画 */
static int s_cal_day = -1;

static void render_calendar(void)
{
    time_weather_t tw;
    time_weather_get(&tw);

    if (!tw.time_valid || tw.year < 2024) {
        bsp_display_fill_rect(0, 24, 240, 216, TH_BG);
        bsp_display_text_center(110, "对时后显示日历", TH_ACCENT, TH_BG, 1);
        return;
    }

    /* 用 年月日 拼成 key，翻天才重画 */
    int key = tw.year * 10000 + tw.month * 100 + tw.day;
    if (key == s_cal_day) {
        return;
    }
    s_cal_day = key;

    char buf[64];

    bsp_display_fill_rect(0, 24, 240, 216, TH_BG);

    /* 月份标题 + 农历月份 */
    lunar_date_t ld;
    lunar_from_solar(tw.year, tw.month, tw.day, &ld);
    if (ld.valid) {
        snprintf(buf, sizeof(buf), "%d年%d月  农历%s", tw.year, tw.month,
                 lunar_month_name(ld.month));
    } else {
        snprintf(buf, sizeof(buf), "%d年%d月", tw.year, tw.month);
    }
    bsp_display_text_center(30, buf, TH_FG, TH_BG, 1);

    /* 星期表头 */
    static const char *wd[] = {"日", "一", "二", "三", "四", "五", "六"};
    const int cell_w = 34, row_h = 22, x0 = 1, y0 = 72;

    for (int i = 0; i < 7; i++) {
        int cx = x0 + i * cell_w + (cell_w - 16) / 2;
        bsp_display_text(cx, 52, wd[i], TH_DIM, TH_BG, 1);
    }

    app_settings_t cal_cfg;
    config_store_snapshot(&cal_cfg);
    int cal_bm = (cal_cfg.birthday / 100) % 100;
    int cal_bd = cal_cfg.birthday % 100;
    bool bday_set = (cal_bm >= 1 && cal_bm <= 12 && cal_bd >= 1 && cal_bd <= 31);

    int first = cal_first_weekday(tw.year, tw.month);
    int days = cal_days_in_month(tw.year, tw.month);

    for (int d = 1; d <= days; d++) {
        int idx = first + d - 1;
        int col = idx % 7, row = idx / 7;
        int cx = x0 + col * cell_w;
        int cy = y0 + row * row_h;

        cal_day_t cd;
        cal_lookup(tw.year, tw.month, d, &cd);

        uint16_t fg = TH_FG;
        if (cd.flags & CAL_FLAG_OFF) {
            fg = TH_WARN;                 /* 法定放假 */
        } else if (cd.flags & CAL_FLAG_WORK) {
            fg = COLOR_ORANGE;              /* 调休上班 */
        } else if (cd.flags & CAL_FLAG_TRAD) {
            fg = TH_INFO;                /* 传统节日 */
        }

        snprintf(buf, sizeof(buf), "%d", d);
        int w = text_w(buf, 1);

        bool this_bday = bday_set && (tw.month == cal_bm && d == cal_bd);
        if (this_bday && d != tw.day) {
            /* 生日那天：红字 + 下面一个小红点 */
            bsp_display_text(cx + (cell_w - w) / 2, cy + 3, buf, TH_WARN, TH_BG, 1);
            int dotx = cx + cell_w / 2 - 2;
            bsp_display_fill_rect(dotx, cy + row_h - 6, 4, 3, TH_WARN);
            continue;
        }

        if (d == tw.day) {
            bsp_display_fill_rect(cx + 2, cy, cell_w - 4, row_h - 2, TH_INFO);
            bsp_display_text(cx + (cell_w - w) / 2, cy + 3, buf,
                             COLOR_BLACK, TH_INFO, 1);
        } else {
            bsp_display_text(cx + (cell_w - w) / 2, cy + 3, buf, fg, TH_BG, 1);
        }
    }

    /* 今天是什么日子 + 下一个假期 */
    cal_day_t today;
    cal_lookup(tw.year, tw.month, tw.day, &today);

    int bm = cal_bm;
    int bd = cal_bd;
    bool is_bday = bday_set && (tw.month == bm && tw.day == bd);

    const char *term = solar_term_of(tw.year, tw.month, tw.day);
    if (is_bday) {
        bsp_display_text(8, 202, "今天 生日快乐！", TH_WARN, TH_BG, 1);
    } else if (today.name != NULL) {
        snprintf(buf, sizeof(buf), "今天 %s", today.name);
        bsp_display_text(8, 202, buf, TH_ACCENT, TH_BG, 1);
    } else if (term != NULL) {
        snprintf(buf, sizeof(buf), "今天 %s", term);
        bsp_display_text(8, 202, buf, TH_INFO, TH_BG, 1);
    } else if (ld.valid) {
        snprintf(buf, sizeof(buf), "今天 农历%s", lunar_day_name(ld.day));
        bsp_display_text(8, 202, buf, TH_DIM, TH_BG, 1);
    } else {
        bsp_display_text(8, 202, "今天", TH_DIM, TH_BG, 1);
    }

    /* 生日倒计时（60 天内优先显示），否则显示下一个假期 */
    int bdays = -1;
    if (bday_set) {
        int y = tw.year;
        bool passed = (tw.month > bm) || (tw.month == bm && tw.day > bd);
        if (passed) {
            y++;
        }
        struct tm a = {0}, b = {0};
        a.tm_year = tw.year - 1900; a.tm_mon = tw.month - 1; a.tm_mday = tw.day;
        b.tm_year = y - 1900; b.tm_mon = bm - 1; b.tm_mday = bd;
        time_t ta = mktime(&a), tb = mktime(&b);
        if (ta != (time_t) -1 && tb != (time_t) -1) {
            bdays = (int) ((tb - ta) / 86400);
        }
    }

    if (is_bday) {
        bsp_display_text(8, 220, "生日快乐，今天你是主角", TH_DIM, TH_BG, 1);
    } else if (bdays >= 0 && bdays <= 60) {
        snprintf(buf, sizeof(buf), "距生日 %d/%d 还有 %d 天", bm, bd, bdays);
        bsp_display_text(8, 220, buf, TH_INFO, TH_BG, 1);
    } else {
        int ahead = 0;
        const char *hname = NULL;
        if (cal_next_holiday(tw.year, tw.month, tw.day, &ahead, &hname)) {
            if (ahead == 0) {
                snprintf(buf, sizeof(buf), "%s 放假中", hname);
            } else {
                snprintf(buf, sizeof(buf), "距%s %d 天", hname, ahead);
            }
            bsp_display_text(8, 220, buf, TH_DIM, TH_BG, 1);
        }
    }
}

/* ------------------------------------------------------------ 验证码界面 */

static void render_captcha(const portal_captcha_t *cap)
{
    char buf[64];

    bsp_display_clear(TH_BG);
    bsp_display_fill_rect(0, 0, 240, 24, TH_ACCENT);
    bsp_display_text(6, 4, "验证码", COLOR_BLACK, TH_ACCENT, 1);

    /* 62x25 放大 3 倍 = 186x75，居中 */
    int scale = 3;
    int w = cap->w * scale;
    int h = cap->h * scale;
    int x = (240 - w) / 2;
    int y = 44;

    bsp_display_fill_rect(x - 4, y - 4, w + 8, h + 8, TH_FG);
    bsp_display_image(x, y, cap->w, cap->h, cap->rgb, scale, false);

    snprintf(buf, sizeof(buf), "识别为 %s", cap->code);
    bsp_display_text(8, y + h + 24, buf, TH_FG, TH_BG, 2);

    bsp_display_text(8, y + h + 60, "识别错了就按 BOOT", TH_DIM, TH_BG, 1);
    bsp_display_text(8, 210, "3 秒后自动提交", TH_DIM, TH_BG, 1);
}

/* 验证码回调：显示 + 给用户 3 秒反悔时间 */
static bool on_captcha(const portal_captcha_t *cap, void *user)
{
    (void) user;

    s_screen = SC_CAPTCHA;
    s_boot_pressed = 0;

    render_captcha(cap);
    bsp_display_flush();

    for (int i = 0; i < 30; i++) {
        if (s_boot_pressed) {
            s_boot_pressed = 0;
            s_screen = SC_STATUS;
            set_state(ST_LOGIN, "换一张验证码");
            ESP_LOGW(TAG, "用户放弃这张验证码");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    s_screen = SC_STATUS;
    return true;
}

/* ------------------------------------------------------------ 诊断测试屏 */

#if DIAG_SCREEN
static void render_diag_test(void)
{
    bsp_display_fill_rect(0, 0, 240, 240, COLOR_BLACK);

    /* 1) 四个纯色方块：验证颜色映射 */
    bsp_display_fill_rect(10, 8, 52, 52, TH_WARN);
    bsp_display_fill_rect(70, 8, 52, 52, TH_OK);
    bsp_display_fill_rect(130, 8, 52, 52, COLOR_BLUE);
    bsp_display_fill_rect(190, 8, 52, 52, TH_FG);

    /* 2) 超大字符：验证字形 */
    bsp_display_text(10, 70, "风", TH_FG, COLOR_BLACK, 3);
    bsp_display_text(70, 70, "电", TH_FG, COLOR_BLACK, 3);
    bsp_display_text(130, 70, "A", TH_FG, COLOR_BLACK, 3);
    bsp_display_text(170, 70, "1", TH_FG, COLOR_BLACK, 3);

    /* 3) 普通字号的整行文字 */
    bsp_display_text(6, 126, "ABC abc 123 45%", TH_FG, COLOR_BLACK, 1);
    bsp_display_text(6, 148, "中文测试风扇灯", TH_INFO, COLOR_BLACK, 1);
    bsp_display_text(6, 170, "开关亮度定时", TH_ACCENT, COLOR_BLACK, 1);

    /* 4) 边框 */
    bsp_display_rect(4, 120, 232, 74, TH_DIM);

    bsp_display_text(6, 212, "DIAG-2", TH_DIM, COLOR_BLACK, 1);

    extern volatile uint32_t g_flush_ok, g_flush_timeout;
    static int64_t last_log;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - last_log > 2000) {
        last_log = now;
        ESP_LOGI("diag", "flush ok=%lu timeout=%lu heap=%u",
                 (unsigned long) g_flush_ok, (unsigned long) g_flush_timeout,
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
}
#endif

/* -------------------------------------------------------------- 界面任务 */

static void poll_longpress(void);
static void on_button(bsp_button_t btn, void *user);

static void ble_idle_release(void);

/* 开机 LOGO：品牌 + 版本 + 作者 */
static void draw_boot_logo(void)
{
    const esp_app_desc_t *ad = esp_app_get_description();
    bsp_display_clear(TH_BG);
    bsp_display_fill_rect(0, 0, 240, 4, TH_INFO);
    int lw = text_w("YING", 5);
    bsp_display_text((240 - lw) / 2, 76, "YING", TH_INFO, TH_BG, 5);
    char line[48];
    snprintf(line, sizeof(line), "YingWang v%s", ad ? ad->version : "?");
    bsp_display_text_center(146, line, TH_DIM, TH_BG, 1);
    bsp_display_text_center(164, "by YING", TH_DIM, TH_BG, 1);
    bsp_display_flush();
}

/* 开机动画：顶栏扫入 → 字母逐个出现 → 版本/作者 → 进度条 + 光斑
   speed 越大越慢（BOOTANIM 调试用），正常开机传 1 */
static void boot_hint(const char *text);      /* 定义在后面 */
static void boot_bar(int percent);

static void boot_animate(int speed)
{
    const esp_app_desc_t *ad = esp_app_get_description();
    if (speed < 1) {
        speed = 1;
    }
    const int STEP = 40 * speed;        /* 每帧延时 ms（speed>1 = 更慢，调试用） */

    /* ① 清屏 + 顶栏从左扫到右。
       注意用整屏 fill 而不是 bsp_display_clear：后者在有背景图时不会盖掉壁纸 */
    bsp_display_fill_rect(0, 0, 240, 240, TH_BG);
    bsp_display_flush();
    for (int x = 0; x <= 240; x += 40) {
        bsp_display_fill_rect(0, 0, x, 4, TH_INFO);
        bsp_display_flush();
        vTaskDelay(pdMS_TO_TICKS(STEP));
    }

    /* ② "YING" 字母逐个出现（缩放 5 倍，居中） */
    const char *brand = "YING";
    int lw = text_w(brand, 5);
    int bx = (240 - lw) / 2;
    for (int i = 0; i < 4; i++) {
        char one[2] = { brand[i], 0 };
        bsp_display_text(bx + i * text_w("Y", 5), 56, one, TH_INFO, TH_BG, 5);
        bsp_display_flush();
        vTaskDelay(pdMS_TO_TICKS(STEP + 20));
    }

    /* ③ 版本 + 作者逐行出现 */
    char line[48];
    snprintf(line, sizeof(line), "YingWang v%s", ad ? ad->version : "?");
    bsp_display_text_center(140, line, TH_DIM, TH_BG, 1);
    bsp_display_flush();
    vTaskDelay(pdMS_TO_TICKS(STEP + 30));
    bsp_display_text_center(160, "by YING", TH_DIM, TH_BG, 1);
    bsp_display_flush();
    vTaskDelay(pdMS_TO_TICKS(STEP));

    /* ④ 进度条：边框 + 填充 + 一道光斑从左扫到右 */
    const int py = 210, pw = 160, ph = 8, px = (240 - pw) / 2;
    /* 底 + 四条边框：不加边框的话填满后就是一条纯色线，看不出是进度条 */
    bsp_display_fill_rect(px, py, pw, ph, TH_PANEL);
    bsp_display_fill_rect(px - 1, py - 1, pw + 2, 1, TH_DIM);
    bsp_display_fill_rect(px - 1, py + ph, pw + 2, 1, TH_DIM);
    bsp_display_fill_rect(px - 1, py - 1, 1, ph + 2, TH_DIM);
    bsp_display_fill_rect(px + pw, py - 1, 1, ph + 2, TH_DIM);
    bsp_display_flush();

    /* 只走到 40%：剩下 60% 留给真实的连接/认证阶段，做成一段连续动画 */
    for (int step = 0; step <= 4; step++) {
        int w = pw * step / 4 * 40 / 100;
        if (w > 0) {
            bsp_display_fill_rect(px, py, w, ph, TH_ACCENT);
        }
        /* 光斑：进度条前端的一小段亮块 */
        if (w > 8 && w < pw) {
            bsp_display_fill_rect(px + w - 8, py, 8, ph, TH_INFO);
        }
        bsp_display_flush();
        vTaskDelay(pdMS_TO_TICKS(STEP + 10));
    }

    /* ⑤ 收尾：整条填满 + 底部一行提示 */
    /* ⑤ 停在 40%，显示"正在连接 WiFi 中"；后面由 boot_progress() 接着推进 */
    bsp_display_fill_rect(px, py, pw * 40 / 100, ph, TH_ACCENT);
    bsp_display_flush();
    boot_hint("正在连接 WiFi 中");
}

/* 开机阶段的底部提示：先擦掉这一条再写，避免字叠在一起 */
static void boot_hint(const char *text)
{
    /* 同一句话不重复画：重复调用会造成文字闪烁（踩过） */
    static const char *last = NULL;
    if (text == NULL) {
        return;
    }
    if (last != NULL && strcmp(last, text) == 0) {
        return;
    }
    last = text;
    /* 提示放在 LOGO 下方居中（原来贴在屏幕最底下，用户反馈"应该在中间"） */
    bsp_display_fill_rect(0, 180, 240, 24, TH_BG);
    bsp_display_text_center(186, text, TH_DIM, TH_BG, 1);
    bsp_display_flush();
    ESP_LOGI(TAG, "开机提示：%s", text);
}

/* 串口调试用：直接画一条开机提示（验证排版） */
/* 只更新进度条（0-100），坐标和 boot_animate 里一致 */
static void boot_bar(int percent)
{
    const int py = 210, pw = 160, ph = 8, px = (240 - pw) / 2;
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    bsp_display_fill_rect(px, py, pw, ph, TH_PANEL);          /* 先清空 */
    int w = pw * percent / 100;
    if (w > 0) {
        bsp_display_fill_rect(px, py, w, ph, TH_ACCENT);
    }
    bsp_display_flush();
}

/* 进度 + 提示一起更新：开机阶段所有状态都走这里，保证是一段连续动画 */
static void boot_progress(int percent, const char *text)
{
    boot_bar(percent);
    if (text != NULL) {
        boot_hint(text);
    }
}

void ui_boot_hint(const char *text)
{
    s_ui_freeze = true;      /* 调试用：不冻结会被主循环的时钟页立刻盖掉 */
    boot_hint(text ? text : "正在连接 WiFi 中");
}

/* 解冻并让界面重画（配合 BOOTHINT 0） */
void ui_unfreeze(void)
{
    s_ui_freeze = false;
    s_force_redraw = true;
}

/* 串口/网页调试用：重播一次开机动画（speed=4 表示慢 4 倍） */
/* OTA 自检确认：运行 OTA_CONFIRM_DELAY_MS 后仍存活，才把新镜像标记为有效。
   若新固件在延时内崩溃并重启，bootloader 会因处于 pending-verify 状态回滚到旧槽。
   延时取 5 分钟：1~2 分钟太短，06:10 自检、看门狗等正常重启会被误判成"新固件有问题"
   而回滚；5 分钟能跨过开机后的各类自检，又远小于一次正常使用周期。 */
#define OTA_CONFIRM_DELAY_MS 300000
static void ota_confirm_task(void *arg)
{
    (void) arg;
    vTaskDelay(pdMS_TO_TICKS(OTA_CONFIRM_DELAY_MS));
    esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "运行 %d 秒稳定，标记 OTA 镜像有效（此后不再自动回滚）",
             OTA_CONFIRM_DELAY_MS / 1000);
    vTaskDelete(NULL);
}

static void boot_anim_task(void *arg)
{
    int speed = (int) (intptr_t) arg;
    boot_animate(speed);
    /* 先别解冻：停在最后一帧方便截图（BOOTHINT 0 解冻） */
    s_force_redraw = true;
    vTaskDelete(NULL);
}

void ui_replay_boot_anim(int speed)
{
    if (speed < 1) {
        speed = 1;
    }
    s_ui_freeze = true;      /* 重播期间别让主循环把时钟画回来 */
    xTaskCreate(boot_anim_task, "bootanim", 3072, (void *) (intptr_t) speed, 4, NULL);
}

/* 串口调试用：把开机 LOGO 画出来并冻结界面，方便截图。
   3 秒后自动恢复，免得忘了 SPLASH 0 把界面冻死。 */
static esp_timer_handle_t s_logo_tmo = NULL;

static void logo_restore_cb(void *arg)
{
    (void) arg;
    s_ui_freeze = false;
    s_force_redraw = true;
}

void ui_show_logo(bool on)
{
    if (on) {
        draw_boot_logo();
        s_ui_freeze = true;
        if (s_logo_tmo == NULL) {
            const esp_timer_create_args_t args = {
                .callback = logo_restore_cb,
                .name = "logo_tmo",
            };
            esp_timer_create(&args, &s_logo_tmo);
        }
        if (s_logo_tmo) {
            esp_timer_stop(s_logo_tmo);
            esp_timer_start_once(s_logo_tmo, 3000LL * 1000);
        }
    } else {
        if (s_logo_tmo) {
            esp_timer_stop(s_logo_tmo);
        }
        s_ui_freeze = false;
        s_force_redraw = true;
    }
}

/* 串口调试用：切到指定页面 */
/* 截图期间冻结界面，避免抓出撕裂的帧 */
void ui_freeze(bool on)
{
    s_ui_freeze = on;
}

/* 串口/网页远程按键：只投递请求，由 UI 任务在它自己的上下文里执行，
   避免和按键任务/UI 任务并发改同一批状态 */
static volatile int s_pending_key = -1;
static TaskHandle_t s_ui_task_h = NULL;
static volatile int64_t s_key_at_us = 0;   /* 按键投递时刻，用来量响应延迟 */   /* 按键来了立刻叫醒界面任务 */

/* 启停板载网页（长按 BOOT / 串口 WEB 共用）。
   进去之后暂停其它后台，只留 WiFi+网页，避免抢内存和射频。 */
bool app_web_toggle(void)
{
    if (s_web_mode) {
        webui_stop();
        s_web_mode = false;
        time_weather_set_paused(false);
        s_screen = SC_STATUS;
        s_force_redraw = true;
        ESP_LOGI(TAG, "网页：已停止，恢复其它后台");
        return false;
    }
    if (webui_start() == ESP_OK) {
        s_web_mode = true;
        time_weather_set_paused(true);
        /* 必须同时切到"网页"页：ui_task 里有"离开网页页就自动关网页"的保护，
           否则刚起来 170ms 就被关掉（串口 WEB 命令踩过这个坑）。 */
        s_screen = SC_WEB;
        s_force_redraw = true;
        ESP_LOGI(TAG, "网页：已启动 http://%s/", wifi_sta_ip());
        return true;
    }
    ESP_LOGE(TAG, "网页服务启动失败，未进入专注模式");
    return false;
}

void ui_press(int which)
{
    if (which < 0 || which >= BSP_BTN_COUNT) {
        return;
    }
    s_pending_key = which;
    s_key_at_us = esp_timer_get_time();
    if (s_ui_task_h != NULL) {
        xTaskNotifyGive(s_ui_task_h);      /* 立刻处理，不用等下一轮 */
    }
}

/* 串口/网页切到倒计时或秒表页：0=倒计时 1=秒表 */
void ui_timer_mode(int sw)
{
    s_screen = sw ? SC_STOPWATCH : SC_TIMER;
    s_force_redraw = true;
    s_clock_full = true;
    s_cal_day = -1;
    s_ui_freeze = false;
}

/* 串口测试用：手动触发一次"环境很吵"提醒 */
void ui_noise_test(void)
{
    s_noise_alert = true;
    s_noise_until_ms = esp_timer_get_time() / 1000 + NOISE_SHOW_MS;
}

void ui_goto(int idx)
{
    /* 允许串口直接跳到模型页（SC_MODEL = 12），但验证码页不能手动切 */
    if (idx < 0 || idx >= SC_COUNT || idx == SC_CAPTCHA || idx == SC_DDL || idx == SC_TT) {
        return;
    }
    s_screen = idx;
    s_stats_drawn = false;
    s_force_redraw = true;
    s_clock_full = true;
    s_cal_day = -1;
    s_ui_freeze = false;      /* 切页时顺手解冻，避免截图后卡在冻结状态 */
    /* 夜间极简时主循环只画 HH:MM、不理会 s_screen，串口/网页切页会"没反应"。
       这里给一个和按键一样的临时唤醒窗口，60 秒内正常显示目标页，之后回极简。 */
    night_lite_wake_set(now_ms() + NIGHT_LITE_WAKE_MS);
}
static void ble_exclusive_begin(void);
static void ble_exclusive_end(void);
static void esl_finish_task(void *arg);

/* 按键推送倒计时：到点了真正开始推 */
static void esl_push_tick(void)
{
    if (s_esl_push_at_ms == 0) {
        return;
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (now < s_esl_push_at_ms) {
        s_force_redraw = true;          /* 让界面刷新倒计时数字 */
        return;
    }
    s_esl_push_at_ms = 0;
    bool test_card = s_esl_push_test_card;
    s_esl_push_test_card = false;
    s_force_redraw = true;

    esl_state_t es = esl_ble_state();
    if (!(es == ESL_IDLE || es == ESL_DONE || es == ESL_ERROR)) {
        ESP_LOGW(TAG, "价签正忙：%s，这次不推", esl_ble_status());
        return;
    }
    ESP_LOGI(TAG, "倒计时结束，开始推送%s", test_card ? "测试卡" : "信息页");
    ble_exclusive_begin();
    if (esl_ble_push_manual(!test_card) == ESP_OK) {
        xTaskCreate(esl_finish_task, "eslfin", 3072, NULL, 2, NULL);
    } else {
        ble_exclusive_end();
    }
}

/* ---------------- 外观自动化 ---------------- */

static int s_last_bg_bucket = -1;
static bool s_last_is_day = true;

/* 从 "HH:MM" 里取小时，失败返回 -1 */
static int hh_of(const char *s)
{
    if (!s || !s[0]) {
        return -1;
    }
    int h = 0;
    if (sscanf(s, "%d", &h) != 1) {
        return -1;
    }
    return (h >= 0 && h < 24) ? h : -1;
}

/* 该用白天还是夜晚主题：优先用天气里的日出日落，没有就按 7~19 点 */
static bool theme_is_day(void)
{
    time_weather_t tw;
    memset(&tw, 0, sizeof(tw));
    time_weather_get(&tw);
    if (tw.time_valid) {
        int sh = hh_of(tw.sunrise);
        int eh = hh_of(tw.sunset);
        if (sh >= 0 && eh >= 0 && eh > sh) {
            int h = tw.hour;
            return h >= sh && h < eh;
        }
        return tw.hour >= 7 && tw.hour < 19;
    }
    return true;
}

static void apply_auto_theme(void)
{
    const app_settings_t *cfg = config_store_get();
    if (!cfg->theme_auto) {
        return;
    }
    bool day = theme_is_day();
    if (day == s_last_is_day) {
        return;
    }
    s_last_is_day = day;
    int want = day ? cfg->theme_day : cfg->theme_night;
    if (want < 0 || want >= BSP_THEME_COUNT) {
        want = 0;
    }
    bsp_theme_load_preset(want);
    bsp_theme_ensure_readable(bg_has_image());
    ESP_LOGI("app", "自动切换主题：%s -> %s", day ? "白天" : "夜晚",
             bsp_theme_name(want) ? bsp_theme_name(want) : "?");
    s_force_redraw = true;
}

/* 背景图轮换：每小时 / 每天在两张图之间换 */
static void apply_bg_rotate(void)
{
    const app_settings_t *cfg = config_store_get();
    if (!cfg->bg_rotate || !bg_has_image_at(0) || !bg_has_image_at(1)) {
        return;
    }
    time_weather_t tw;
    memset(&tw, 0, sizeof(tw));
    time_weather_get(&tw);
    if (!tw.time_valid) {
        return;
    }
    int bucket = (cfg->bg_rotate == 1) ? (tw.day * 24 + tw.hour) : tw.day;
    if (bucket == s_last_bg_bucket) {
        return;
    }
    s_last_bg_bucket = bucket;
    int slot = bucket % 2;
    if (slot != bg_slot()) {
        bg_set_slot(slot);
        ESP_LOGI("app", "背景图轮换到槽 %d", slot);
        s_force_redraw = true;
    }
}

/* 夜间极简模式的进入/退出只在 UI 任务里做，避免夜间任务直接碰帧缓冲。
   night_wifi_task 只负责把 s_night_lite_req 和 s_night_idle 翻掉。 */
static void night_lite_sync(void)
{
    bool want = s_morning_lite ||
                (s_night_lite_req && config_night_lite(config_store_get()));
    int64_t now = now_ms();
    int64_t wake = night_lite_wake_get();

    if (wake != 0 && now >= wake) {
        /* 用户正在交互就别把他踢走：验证码页、跑着的倒计时/秒表、响着的闹钟，
           或者最近 60 秒内还在按键（正在翻页看状态/诊断/系统页）。
           续期 60 秒再查，等他真的走开再回极简。 */
        int64_t last_in = last_input_get();
        if (s_screen == SC_CAPTCHA || s_timer_state == 1 ||
            s_sw_running || s_alarm_ringing ||
            (last_in != 0 && now - last_in < NIGHT_LITE_WAKE_MS)) {
            night_lite_wake_set(now + NIGHT_LITE_WAKE_MS);
            return;
        }
        night_lite_wake_set(0);
        wake = 0;
        ESP_LOGI(TAG, "夜间临时唤醒结束，回到只显示时间的省电模式");
    }
    bool active = want && (wake == 0);

    if (active && !s_night_lite_on) {
        /* 不保存/恢复旧页面：早上醒来看到时钟页最自然；
           也不再覆盖用户在临时唤醒 60 秒里翻到的页面。 */
        s_screen = SC_CLOCK;
        s_night_lite_on = true;
        s_night_lite_dirty = true;
        s_night_lite_min = -1;
        s_screen_off = false;        /* 夜间是"低亮常显时间"，不是息屏 */
        s_aod = false;
        s_bl_level = NIGHT_LITE_BL;
        /* 先灭背光，等这一帧黑底时间画完再点亮，不然会看到旧画面在低亮下闪一下 */
        bsp_display_backlight(0);
        s_night_lite_pending_bl = NIGHT_LITE_BL;
        s_force_redraw = true;
        last_input_set(now);
        ESP_LOGI(TAG, "极简时钟：背光 %d%% + 只显示时间（%s）",
                 NIGHT_LITE_BL, s_morning_lite ? "早间低亮" : "夜间省电");
    } else if (!active && s_night_lite_on) {
        s_night_lite_on = false;
        s_night_lite_dirty = true;
        s_bl_level = -1;             /* 交给 pm_tick 按当前时段重算 */
        const app_settings_t *c = config_store_get();
        bsp_display_backlight(0);
        /* 22:00 切息屏时别先把旧画面点亮：背光直接归零，交给 pm_tick 清屏 */
        s_night_lite_pending_bl = s_sleep_screen_off ? 0
                                : (c->brightness > 0 ? c->brightness : 80);
        s_force_redraw = true;
        last_input_set(now);
        ESP_LOGI(TAG, "极简时钟退出：恢复正常显示");
    }
}

static void ui_task(void *arg)
{
    (void) arg;
    s_ui_task_h = xTaskGetCurrentTaskHandle();
    /* 按键一按下就通知 UI：极简模式睡 5 秒时也能立刻采样长按 */
    bsp_buttons_set_notify(s_ui_task_h);
    int last_screen = -1;
    int64_t last_mem_log = 0;
    int64_t last_anti_stick = 0;

    while (true) {
        night_lite_sync();      /* 夜间关 WiFi 时同步进入/退出极简时钟 */
        int sc = s_screen;

        /* 离开网页页自动关闭专注模式，避免忘记关闭导致其它后台一直暂停 */
        if (s_web_mode && sc != SC_WEB) {
            webui_stop();
            s_web_mode = false;
            time_weather_set_paused(false);
            s_force_redraw = true;
            ESP_LOGW(TAG, "离开网页页：自动关闭网页并恢复后台");
        }

        if (sc == SC_CAPTCHA) {
            /* 验证码界面由回调自己画，这里不动。
               但退出极简时背光被先灭到 0 等重画，得在这里也消费掉 pending，
               否则验证码这几秒是黑屏，用户看不到码也没法按键。 */
            if (s_night_lite_pending_bl >= 0) {
                bsp_display_backlight(s_sleep_screen_off ? 0 : s_night_lite_pending_bl);
                s_night_lite_pending_bl = -1;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        poll_longpress();
        esl_push_tick();

        ble_idle_release();

        pm_tick();

        int64_t tick_now = esp_timer_get_time() / 1000;

        /* 内存体检：开机先来一行，之后每分钟一行，方便看蓝牙起来后还剩多少。
           顺带打刷屏计数：某个 16 行的带如果 DMA 超时没刷上去，屏幕上就会留下
           上一页的字（帧缓冲是对的，所以截图看不出来）。 */
        if (last_mem_log == 0 || tick_now - last_mem_log >= 60000) {
            last_mem_log = tick_now;
            extern volatile uint32_t g_flush_ok, g_flush_timeout;
            ESP_LOGI(TAG, "内存：内部 %uK/%uK（最大块 %uK） PSRAM %uK 历史最低 %uK | BLE=%s | 刷屏 ok=%lu 超时=%lu",
                     (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned) (heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned) (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                     (unsigned) (heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     esl_ble_stack_up() ? "开" : "关",
                     (unsigned long) g_flush_ok, (unsigned long) g_flush_timeout);
        }

        /* 残影对策②：亮屏时每 30 分钟整屏翻一次 黑 → 白 → 黑 再重画。
           IPS 面板长时间显示同一幅高对比画面会留下"鬼影"（切页也不消失），
           定期把整屏像素反向充一次电能明显减轻。0 = 关闭。 */
        if (ANTI_STICK_MIN > 0 &&
            !s_morning_lite &&
            !(s_night_lite_req && config_night_lite(config_store_get())) &&
            (!s_screen_off || s_aod) &&
            tick_now - last_anti_stick >= (int64_t) ANTI_STICK_MIN * 60 * 1000) {
            last_anti_stick = tick_now;
            /* 翻转期间关背光：否则用户肉眼可见整屏黑→白→黑闪一下（240ms）。
               翻转完由 s_force_redraw 下一轮重画，再由 pending_bl 恢复亮度。 */
            int saved_bl = s_bl_level;
            bsp_display_backlight(0);
            bsp_display_clear(COLOR_BLACK);
            bsp_display_flush();
            vTaskDelay(pdMS_TO_TICKS(120));
            /* 第二帧必须是真正的白色：原来用 TH_FG，浅色主题下 TH_FG≈黑，
               变成黑→黑→重画，失去反向充电的防残影意义。 */
            bsp_display_clear(COLOR_WHITE);
            bsp_display_flush();
            vTaskDelay(pdMS_TO_TICKS(120));
            s_night_lite_pending_bl = saved_bl >= 0 ? saved_bl : 80;
            s_force_redraw = true;      /* 下一轮把当前页整页重画 */
            ESP_LOGI(TAG, "防残影：整屏翻转刷新一次");
        }

        /* 倒计时到点：响铃 + 自动跳回倒计时页，屏幕闪红 */
        if (s_timer_state == 1 && tick_now >= s_timer_end_ms) {
            s_timer_state = 3;
            s_timer_left_ms = 0;
            beep_alarm_start();
            if (s_screen != SC_TIMER) {
                s_screen = SC_TIMER;
                s_force_redraw = true;      /* 从别的页跳回来，整屏重画 */
            }
            ESP_LOGW(TAG, "倒计时结束：响铃并跳回倒计时页");
        }

        if (s_boot_phase) {
            /* 开机还没走完：让开机动画/进度条独占屏幕 */
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (s_ui_freeze) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /* 声控提醒已按需求关闭（麦克风改为按需使用） */

        /* 网页/串口的远程按键：在这里执行，和真实按键同一上下文 */
        int pk = s_pending_key;
        if (pk >= 0) {
            s_pending_key = -1;
            if (s_key_at_us > 0) {
                int64_t lat = (esp_timer_get_time() - s_key_at_us) / 1000;
                ESP_LOGI(TAG, "按键响应 %lld ms", (long long) lat);
                s_key_at_us = 0;
            }
            on_button((bsp_button_t) pk, NULL);
        }

        /* 夜间极简时钟：黑底只画 HH:MM。分钟没变就连 flush 都不做；
           空闲时 30 秒才醒一次查时间（按键/长按会立刻叫醒）。 */
        if (s_night_lite_on) {
            if (s_force_redraw) {
                s_force_redraw = false;
                s_night_lite_dirty = true;
            }
            if (render_night_lite()) {
                bsp_display_flush();
            } else {
                /* 分钟没变时 render 返回 false，但按键/远程命令/验证码回调
                   可能画过东西标了脏区；不 flush 会积压最长一分钟不显示。
                   flush 内部有脏区短路，没脏区时不产生任何 SPI 传输。 */
                bsp_display_flush();
            }
            /* 画面已经画好，现在才把背光从 0 提到目标值，避免旧画面闪一下 */
            if (s_night_lite_pending_bl >= 0) {
                bsp_display_backlight(s_sleep_screen_off ? 0 : s_night_lite_pending_bl);
                s_night_lite_pending_bl = -1;
            }
            /* 闹钟在极简模式也要能响并跳到闹钟页（否则 8 小时里提醒全丢） */
            alarm_tick();
            if (s_alarm_ringing) {
                night_lite_wake_set(now_ms() + NIGHT_LITE_WAKE_MS);
                s_force_redraw = true;
                continue;            /* 下一轮 sync 退出极简，显示闹钟页 */
            }
            /* 夜间跳过整屏翻转，但推进时间戳，免得退出时立刻补一次黑→白→黑闪屏 */
            last_anti_stick = tick_now;
            /* 按键已经请求临时唤醒：立刻让下一轮 sync 处理，别再睡 5 秒 */
            if (night_lite_wake_get() != 0) {
                continue;
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }

        /* 熄屏了就别画了：背光关着，画了也看不见，白耗 SPI 和 CPU。
           低亮度常显（s_aod）例外 —— 那种模式屏幕是亮的，要接着刷新时钟/数据。 */
        if (s_screen_off && !s_aod) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (s_force_redraw) {
            s_force_redraw = false;
            last_screen = -1;          /* 让下面整屏重画一次 */
            s_clock_full = true;
            s_cal_day = -1;
        }

#if DIAG_SCREEN
        render_diag_test();
        /* 不在诊断页超过 60 秒就把麦克风关掉（音频任务自己会停） */
        if (s_audio_on && sc != SC_DIAG && now_ms() - s_audio_idle_ms > 60000) {
            s_audio_on = false;
            audio_level_pause(true);
            ESP_LOGI(TAG, "离开诊断页 60 秒，停掉麦克风");
        }

        bsp_display_flush();
        vTaskDelay(pdMS_TO_TICKS(500));
        continue;
#endif

        if (sc != last_screen) {
            bsp_display_clear(TH_BG);
            s_clock_full = true;      /* 时钟屏整屏重画一次 */
            s_cal_day = -1;           /* 日历屏也重画 */
            bsp_deco_invalidate();    /* 角标文字被清掉了，下一帧要重画 */
            last_screen = sc;
        }

        switch (sc) {
        case SC_STATUS:
            draw_header("状态", s_state);
            render_status();
            break;
        case SC_INFO:
            draw_header("信息", s_state);
            render_info();
            break;
        case SC_CLOCK:
            render_clock();           /* 全屏背景，不画标题条 */
            break;
        case SC_CALENDAR:
            draw_header("日历", s_state);
            render_calendar();
            break;
        case SC_DIAG:
            /* 诊断页只显示日志，不开麦克风（声音条已去掉）。
               录音功能需要时会自己初始化麦克风。 */
            draw_header("诊断", s_state);
            render_diag();
            break;
        case SC_SYS:
            draw_header("系统", s_state);
            render_sys();
            break;
        case SC_ESL:
            draw_header("价签", s_state);
            render_esl();
            break;
        case SC_TIMER:
            draw_header("倒计时", s_state);
            render_timer();
            break;
        case SC_STOPWATCH:
            draw_header("秒表", s_state);
            render_stopwatch();
            break;
        case SC_ALARMS:
            draw_header("作息", s_state);
            render_alarms();
            break;
        case SC_ALARM:
            draw_header("闹钟", s_state);
            render_alarm();
            break;
        case SC_STATS:
            draw_header("统计", s_state);
            render_stats();
            break;
        case SC_TRACKER: {
            /* 扫描结束/开始时强制重绘，否则会一直停在"扫描中" */
            static bool last_busy = false;
            bool now_busy = tracker_scan_busy();
            if (now_busy != last_busy) {
                last_busy = now_busy;
                s_force_redraw = true;
            }
            if (now_busy) {
                s_force_redraw = true;    /* 扫描中：每帧重绘，进度条才动 */
            }
            draw_header("扫描", s_state);
            render_tracker();
            break;
        }
        case SC_WEATHER:
            render_weather();   /* 自带整屏渐变背景与标题，不用主题标题栏 */
            break;
        case SC_QR:
            draw_header("二维码", s_state);
            render_qr();
            break;
        case SC_DDL:
            render_ddl();
            break;
        case SC_TT:
            render_tt();
            break;
        case SC_WEB:
            render_web();
            break;
        case SC_WEIGHT:
            draw_header("体重", s_state);
            render_weight();
            break;
        
        case SC_MODEL:
            draw_header("模型", s_state);
            render_model();
            break;
        default:
            break;
        }

        apply_auto_theme();
        apply_bg_rotate();
        bsp_deco_draw();          /* 边框 / 角标图标 / 角标文字（可关） */
        bsp_display_flush();
        /* 退出极简时正常页已经画完，这时才恢复亮度（进入时同理在极简分支里做） */
        if (s_night_lite_pending_bl >= 0) {
            bsp_display_backlight(s_sleep_screen_off ? 0 : s_night_lite_pending_bl);
            s_night_lite_pending_bl = -1;
        }

        /* 倒计时/秒表要走到秒、时钟要跟手，其余页面可以慢一点；
           用 ulTaskNotifyTake：按键/长按立刻叫醒，不用等满一个周期 */
        alarm_tick();          /* 每秒查一次闹钟 */

        uint32_t wait_ms = (sc == SC_TIMER || sc == SC_STOPWATCH) ? 200
                           : (sc == SC_CLOCK ? 150
                           : (sc == SC_WEATHER ? 150
                           : (sc == SC_INFO ? 300 : 500)));
        if (s_aod) {
            wait_ms = 1000;            /* 低亮度常显：一秒刷一次足够，省点 CPU/SPI */
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

/* ------------------------------------------------------------------ 按键 */

/* ------------------------------------------------------------ 电源管理
 *
 * 板子没有电池电压 ADC（只有充电检测脚），所以做不了电量百分比。
 * 能省的电都在"屏幕"和"WiFi"上：
 *   - 背光：无操作 N 分钟后关掉，任意键唤醒（这块屏常亮是大头，20~40mA）
 *   - WiFi：息屏时进 WIFI_PS_MAX_MODEM，亮屏回 MIN_MODEM
 *
 * 不做深睡：设备要 7x24 在线认证，睡了就没人守门户了。
 */
#define PM_PS_DIM_MS  (APP_PS_DIM_WHEN_IDLE ? 1 : 0)


static int64_t now_ms(void)
{
    return (int64_t) (esp_timer_get_time() / 1000);
}

static void pm_wake(void)
{
    s_dimmed = false;
    const app_settings_t *c = config_store_get();
    /* 夜间极简模式：别被唤醒逻辑把背光拉回 80，那等于白省电。
       必须同步 s_bl_level：否则 pm_tick 夜间调暗时看到 s_bl_level 还是旧值 20，
       以为"已经是 20 了"不再设置，背光就整晚卡在按键前的 80%。 */
    int want_bl = s_night_lite_on ? NIGHT_LITE_BL
                  : (c->brightness > 0 ? c->brightness : 80);
    /* 退出极简时背光被先灭到 0 等重画，这里别抢先点亮旧画面 */
    if (s_night_lite_pending_bl < 0) {
        bsp_display_backlight(want_bl);
        s_bl_level = want_bl;
    }
    if (s_screen_off) {
        s_screen_off = false;
        s_aod = false;                 /* 退出低亮度常显 */
        s_force_redraw = true;         /* 背光关着的时候画面是旧的，唤醒要重画 */
        ESP_LOGI(TAG, "唤醒屏幕");
    }
    last_input_set(now_ms());
    if (PM_PS_DIM_MS) {
        esp_wifi_set_ps(WIFI_PS_NONE);   /* USB 供电，不省电，保证网页秒开 */
    }
}

/** 定期调用：判断该不该息屏 */
static void pm_tick(void)
{
    const app_settings_t *c = config_store_get();

    /* 22:00~06:00：强制息屏（背光全关 + 清屏）。
       按键可临时唤醒 60 秒，到点由这里自动关回去。 */
    if (s_sleep_screen_off) {
        int64_t wake = night_lite_wake_get();
        int64_t now = now_ms();
        if (wake != 0 && now < wake) {
            return;                     /* 临时唤醒期间保持亮屏 */
        }
        if (wake != 0) {
            night_lite_wake_set(0);
        }
        if (!s_screen_off) {
            bsp_display_backlight(0);
            bsp_display_clear(COLOR_BLACK);
            bsp_display_flush();
            s_screen_off = true;
            s_aod = false;
            s_bl_level = 0;
            ESP_LOGI(TAG, "夜间休眠：息屏（背光全关）");
        }
        return;
    }

    /* 夜间极简模式：背光固定 10、只走分钟级刷新，不走自动调暗/熄屏/AOD。
       临时唤醒的 60 秒里也别 1 分钟不到就熄屏，到点会自己回极简时钟。 */
    if (s_morning_lite ||
        (s_night_lite_req && config_night_lite(c))) {
        last_input_set(now_ms());   /* 退出夜间时不要立刻触发 1 分钟熄屏 */
        return;
    }

    int min = c->screen_off_min;

    /* 插着电（充电中）：默认保持常亮；网页里勾了「充电时也熄屏」才继续走省电逻辑 */
    if (bsp_power_is_charging() && !c->charge_off) {
        if (s_screen_off) {
            pm_wake();
        }
        last_input_set(now_ms());
        return;
    }

    if (min <= 0) {
        if (s_screen_off) {
            pm_wake();          /* 网页上改成常亮了，立刻点亮 */
        }
        return;
    }
    if (s_screen_off) {
        return;
    }
    /* G1 夜间自动调暗：22:00~07:00 且没充电时，背光压到 20% */
    {
        time_weather_t tw;
        time_weather_get(&tw);
        if (tw.time_valid) {
            bool night = (tw.hour >= 22 || tw.hour < 7);
            int want = night ? 20 : (c->brightness > 0 ? c->brightness : 80);
            if (want != s_bl_level) {
                s_bl_level = want;
                bsp_display_backlight(want);
            }
        }
    }

    int64_t idle = now_ms() - last_input_get();
    int64_t limit = (int64_t) min * 60 * 1000;

    /* 快到点前 30 秒先把背光降到 30%，提示"要熄屏了"，也更省电 */
    if (!s_dimmed && idle >= limit - 30000 && idle < limit) {
        s_dimmed = true;
        bsp_display_backlight(30);
        return;
    }
    if (idle < limit) {
        return;
    }
    uint8_t ob = c->off_bright;
    if (ob > c->brightness) {
        ob = c->brightness;          /* 熄屏亮度不该比正常亮度还高 */
    }
    if (ob == 0) {
        bsp_display_backlight(0);
        /* 残影对策①：面板会一直留着最后一幅静态画面（亮黄标题条 + 白字最狠），
           液晶长时间被同一组电压定住就会"记住"它。熄屏时顺手把整屏刷黑，
           等于给面板清场 —— 背光已经是 0，用户看不到这一下。 */
        bsp_display_clear(COLOR_BLACK);
        bsp_display_flush();
        ESP_LOGI(TAG, "无操作 %d 分钟，关背光省电（面板已清屏）", min);
    } else {
        /* 低亮度常显（AOD）：画面留着，只把背光压到 ob%。
           亮度低 → 液晶承受的电压低 → 残影比常亮慢得多，还能瞄一眼时间。 */
        bsp_display_backlight(ob);
        ESP_LOGI(TAG, "无操作 %d 分钟，背光降到 %u%% 常显", min, (unsigned) ob);
    }
    s_aod = (ob > 0);
    s_screen_off = true;
    if (PM_PS_DIM_MS) {
        esp_wifi_set_ps(WIFI_PS_NONE);   /* 不用深度省电，否则网页要等信标 */
    }
}

static void ble_idle_release(void)
{
    static int64_t idle_since = 0;
    esl_state_t est = esl_ble_state();
    bool busy = est == ESL_SCANNING || est == ESL_CONNECTING || est == ESL_PUSHING;

    if (busy || !esl_ble_stack_up()) {
        idle_since = 0;
        return;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (idle_since == 0) {
        idle_since = now_ms;
    } else if (now_ms - idle_since > 2000) {
        esl_ble_release();
        idle_since = 0;
    }
}
static volatile bool s_long_boot, s_long_up, s_long_down;

/* ---------------------------------------------- 蓝牙操作期间的内存保护
 *
 * 网页后台已经删掉了，这里保留空实现（调用点很多），
 * 将来接 USB 网页时再在这里做挂起/恢复。
 */
static void ble_exclusive_begin(void) { }
static void ble_exclusive_end(void) { }

static void esl_finish_task(void *arg);

/* ---------------------------------------- 定时推价签（夜间不推）
 *
 * 规则：
 *   23:00 ~ 07:00 只做网络认证，不推送
 *   其余时间每 3 小时推一次
 */
/* 预渲染任务：每 5 分钟把信息页画好，推送时直接发。
   独立任务的原因：主循环经常被门户登录/重连长时间占用，轮不到它。 */
static void esl_pre_task(void *arg)
{
    (void) arg;
    int64_t last = 0;
    while (true) {
        /* 夜间关 WiFi 时段不碰 BLE：预渲染会起蓝牙栈 + 刷整个价签，
           8 小时里白做 96 次，是隐藏的耗电大头。白天恢复后照常。 */
        if (s_web_mode) {                 /* 网页专注模式：停预渲染 */
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (s_night_idle) {
            last = now_ms();            /* 别攒着一恢复就立刻补做 */
            vTaskDelay(pdMS_TO_TICKS(60000));
            continue;
        }
        int64_t t = now_ms();
        if (t - last >= 5 * 60 * 1000) {
            esl_state_t es = esl_ble_state();
            if (es == ESL_IDLE || es == ESL_DONE || es == ESL_ERROR) {
                esp_err_t err = esl_ble_prepare(true);
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "已预渲染墨水屏信息页");
                    last = t;
                } else {
                    ESP_LOGW(TAG, "预渲染失败: %s", esp_err_to_name(err));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

#if ENABLE_PERIODIC_ESL_PUSH
static void esl_schedule_task(void *arg)
{
    (void) arg;
    int64_t retry_at_ms = 0;      /* 失败后 10 分钟重试的时刻 */

    /* 开机先等一下，等对时和网络稳定 */
    vTaskDelay(pdMS_TO_TICKS(90 * 1000));

    int last_push_yday = -1;        /* 上次推送的"一年中第几天"，保证每天只推一次 */

    while (true) {
        time_t now = 0;
        time(&now);
        struct tm t;
        localtime_r(&now, &t);

        if (s_web_mode) { vTaskDelay(pdMS_TO_TICKS(5000)); continue; }   /* 网页专注模式：停定时推送 */
        if (t.tm_year >= 120) {                 /* 时间已同步才有意义 */
            int hour = t.tm_hour;
            bool night = (hour >= 23 || hour < 7);

            if (!night) {
                /* 每天中午 12 点推一次（原来是每 3 小时）。
                   BLE 会抢 2.4G 射频，次数越少 WiFi 越稳 */
                int64_t nms = esp_timer_get_time() / 1000;
                bool at_noon = (hour == 12) &&
                               ((t.tm_yday != last_push_yday) ||
                                (retry_at_ms != 0 && nms >= retry_at_ms));
                if (at_noon) {
                    esl_state_t st = esl_ble_state();
                    if (st == ESL_IDLE || st == ESL_DONE || st == ESL_ERROR) {
                        last_push_yday = t.tm_yday;
                        size_t fi = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                        size_t fbk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                        if (fbk < 60000) {
                            /* 最大连续块不够，BLE 起不来。先整理一次再判 */
                            ESP_LOGW(TAG, "推价签前最大块只有 %uKB，先整理内存",
                                     (unsigned) (fbk / 1024));
                            app_mem_tidy("推价签前");
                            fi = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                            /* 整理后重新量一次最大块：BLE 要的是**连续**内存，
                               只看总空闲会误判（碎片多时总空闲够、最大块不够） */
                            fbk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                        }
                        if (fbk < 24000) {
                            /* 注意：这里绝对不能 continue，否则会跳过末尾的
                               vTaskDelay，变成 10ms 一次的刷屏死循环。
                               门槛 24K：BLE 栈分多块申请，实测最大块 26K 时整次
                               推图能走完；原来卡 60K，长期达不到，定时推送几乎
                               永远被跳过（手动推却正常）。 */
                            ESP_LOGW(TAG, "内存碎片太多（空闲 %uKB，最大块 %uKB），5 分钟后再试",
                                     (unsigned) (fi / 1024), (unsigned) (fbk / 1024));
                            retry_at_ms = esp_timer_get_time() / 1000 + 5LL * 60 * 1000;
                        } else {
                            ESP_LOGI(TAG, "定时推送价签（每 3 小时）");
                            ble_exclusive_begin();
                            if (esl_ble_push_info() == ESP_OK) {
                                /* 等这次推送出结论：失败就 10 分钟后再试 */
                                esl_state_t st2 = esl_ble_state();
                                for (int i = 0; i < 300; i++) {
                                    st2 = esl_ble_state();
                                    if (st2 != ESL_SCANNING && st2 != ESL_CONNECTING
                                        && st2 != ESL_PUSHING) {
                                        break;
                                    }
                                    vTaskDelay(pdMS_TO_TICKS(200));
                                }
                                if (st2 == ESL_ERROR) {
                                    ESP_LOGW(TAG, "价签推送失败（%s），10 分钟后再试",
                                             esl_ble_status());
                                    retry_at_ms = esp_timer_get_time() / 1000 + 10LL * 60 * 1000;
                                } else {
                                    retry_at_ms = 0;
                                }
                                xTaskCreate(esl_finish_task, "eslfin", 3072, NULL, 2, NULL);
                            } else {
                                ble_exclusive_end();
                            }
                        }
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(60 * 1000));   /* 每分钟查一次 */
    }
}
#endif  // ENABLE_PERIODIC_ESL_PUSH




/* 价签推送是异步的，等它结束再恢复网页 */
static void esl_finish_task(void *arg)
{
    (void) arg;
    for (int i = 0; i < 300; i++) {
        esl_state_t st = esl_ble_state();
        if (st == ESL_IDLE || st == ESL_DONE || st == ESL_ERROR) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ble_exclusive_end();
    vTaskDelete(NULL);
}

/* 用户最后一次手动翻页的时刻：登录流程结束时用它判断"该不该自动跳回时钟" */
static volatile int64_t s_page_key_ms = 0;
static void note_page_key(void)
{
    s_page_key_ms = esp_timer_get_time() / 1000;
}

/**
 * 认证流程结束后回到时钟页（默认首页）。
 *
 * 只在"页面是固件自己占用的状态页 / 验证码页"时才跳：
 * 用户如果自己在看统计、诊断、日历，别把他拽走。
 * 另外 15 秒内手动翻过页也不打扰（刚按下 UP 想看看结果，立刻被跳回去很烦）。
 */
static void ui_back_to_clock(void)
{
    if (s_screen != SC_STATUS && s_screen != SC_CAPTCHA) {
        return;
    }
    int64_t nm = esp_timer_get_time() / 1000;
    if (s_page_key_ms != 0 && nm - s_page_key_ms < 15000) {
        ESP_LOGI(TAG, "刚手动翻过页，暂不跳回时钟页");
        return;
    }
    if (s_screen != SC_CLOCK) {
        s_screen = SC_CLOCK;
        s_force_redraw = true;
        ESP_LOGI(TAG, "认证结束，回到时钟页");
    }
}

static void poll_longpress(void)
{
    static int64_t t0[3];
    static bool fired[3];
    static int64_t last_rep[3];      /* 长按连续翻页的上次时间 */
    const bsp_button_t btns[3] = {BSP_BTN_BOOT, BSP_BTN_UP, BSP_BTN_DOWN};
    int64_t now = esp_timer_get_time() / 1000;
    if (s_screen == SC_CAPTCHA) {
        t0[0] = t0[1] = t0[2] = 0;
        fired[0] = fired[1] = fired[2] = false;
        return;
    }

    for (int i = 0; i < 3; i++) {
        if (bsp_buttons_pressed(btns[i])) {
            /* 长按也先退出极简时钟，否则翻页动作会被极简渲染挡住。
               整个夜间时段都续期，60 秒窗口里再按键也重新计时。 */
            if (s_sleep_screen_off || s_morning_lite ||
                (s_night_lite_req && config_night_lite(config_store_get()))) {
                night_lite_wake_set(now + NIGHT_LITE_WAKE_MS);
            }
            if (t0[i] == 0) {
                t0[i] = now;
            } else if (!fired[i] && now - t0[i] > 900) {
                fired[i] = true;
                if (i == 0) {
                    if (s_screen == SC_ESL) {
                        s_esl_push_at_ms = esp_timer_get_time() / 1000 + 3000;
                        s_esl_push_test_card = true;
                        s_force_redraw = true;
                        ESP_LOGI(TAG, "长按：推送价签测试卡");
                    } else if (s_screen == SC_TIMER || s_screen == SC_STOPWATCH ||
                               s_screen == SC_MODEL) {
                        /* 倒计时/模型页：长按 BOOT 回状态页 */
                        s_screen = SC_STATUS;
                        s_force_redraw = true;
                        ESP_LOGI(TAG, "长按：回到状态页");
                    } else if (s_screen == SC_WEB) {
                        /* 长按：启停板载网页；启动时暂停其它后台，只留 WiFi+网页 */
                        /* 与串口 WEB 命令共用同一套逻辑 */
                        app_web_toggle();
                        s_force_redraw = true;
                    } else if (s_screen == SC_INFO) {
                        /* manual weather: di kaichang an li ji gengxin tianqi */
                        time_weather_force_refresh();
                        s_force_redraw = true;
                        ESP_LOGI(TAG, "长按：手动更新天气");
                    } else if (s_screen == SC_STATUS) {
                        /* 状态页长按：看验证码模型状态和版本（模型页只能这样进） */
                        s_screen = SC_MODEL;
                        s_force_redraw = true;
                        ESP_LOGI(TAG, "长按：查看模型信息");
                    } else {
                        /* 其它页（信息/时钟/日历/诊断/系统）长按 BOOT 回状态页 */
                        s_screen = SC_STATUS;
                        s_force_redraw = true;
                        ESP_LOGI(TAG, "长按：回到状态页");
                    }
                    s_long_boot = true;
                } else if (i == 1 || i == 2) {
                    last_rep[i] = now;
                    if (i == 1) {
                        s_screen = (s_screen + SC_CYCLABLE - 1) % SC_CYCLABLE;
                        note_page_key();
                        s_long_up = true;
                    } else {
                        s_screen = (s_screen + 1) % SC_CYCLABLE;
                        note_page_key();
                        s_long_down = true;
                    }
                    s_force_redraw = true;
                }
            } else if (fired[i] && (i == 1 || i == 2) && now - last_rep[i] >= 300) {
                /* 按住不放：继续翻页（每 300ms 一页），比反复点按键舒服 */
                last_rep[i] = now;
                if (i == 1) {
                    s_screen = (s_screen + SC_CYCLABLE - 1) % SC_CYCLABLE;
                    note_page_key();
                } else {
                    s_screen = (s_screen + 1) % SC_CYCLABLE;
                    note_page_key();
                }
                s_force_redraw = true;
            }
        } else {
            t0[i] = 0;
            fired[i] = false;
            last_rep[i] = 0;
        }
    }
}

/* ------------------------------------------------------ 扩展设置（G 组）
 * 单独用 NVS 命名空间 "ext"，不动主配置结构（避免结构体变化导致配置丢失）
 */
#define EXT_NS "ext"
static volatile bool s_tick_on = true;
static char s_mac_str[20];
static uint8_t  s_bat_hist[8];
static uint8_t  s_bat_hist_n = 0;

static void ext_load(void)
{
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = 1;
    if (nvs_get_u8(h, "tick", &v) == ESP_OK) {
        s_tick_on = (v != 0);
    }
    int32_t dl = 0;
    if (nvs_get_i32(h, "dlogin", &dl) == ESP_OK) {
        s_last_login_day = (int) dl;
    }
    int32_t ep = 0;
    if (nvs_get_i32(h, "eslpush", &ep) == ESP_OK) {
        s_esl_push_day = (int) ep;
    }
    /* 价签画面右上角印着固件版本号。刷完新固件时，如果"今天已推过"的记录还在，
       每日刷屏不会再触发，屏上就一直停在旧版本 —— 这里比对一下，
       版本变了就把这个记录作废，等联网后补推一次。
       （只在版本真的变了时才多闪这一次，平时不会增加刷新） */
    {
        char pushed[32] = { 0 };
        size_t pn = sizeof(pushed);
        const esp_app_desc_t *ad = esp_app_get_description();
        const char *cur = (ad && ad->version[0]) ? ad->version : "";
        if (nvs_get_str(h, "eslver", pushed, &pn) != ESP_OK) {
            pushed[0] = '\0';
        }
        if (cur[0] != '\0' && strcmp(pushed, cur) != 0) {
            ESP_LOGW(TAG, "价签上还是 '%s'，固件已到 '%s'：今天补推一次",
                     pushed[0] ? pushed : "(未知)", cur);
            s_esl_push_day = 0;
        }
    }
    uint8_t eslprt = 0;
    if (nvs_get_u8(h, "eslprt", &eslprt) == ESP_OK) {
        esl_ble_set_refresh_partial(eslprt != 0);
    }
    uint8_t pa = 1;
    if (nvs_get_u8(h, "portal", &pa) == ESP_OK) {
        s_portal_auth = (pa != 0);
    }
    ESP_LOGI(TAG, "门户认证: %s", s_portal_auth ? "开（由板子完成每日登录）" : "关（不自动登录）");

    size_t mn = sizeof(s_mac_str);
    if (nvs_get_str(h, "mac", s_mac_str, &mn) == ESP_OK && s_mac_str[0] != '\0' &&
        strcmp(s_mac_str, "reset") != 0) {
        ESP_LOGI(TAG, "从 NVS 读到 MAC 伪装: %s", s_mac_str);
    } else {
        s_mac_str[0] = '\0';
    }

    size_t n = sizeof(s_bat_hist);
    if (nvs_get_blob(h, "batr", s_bat_hist, &n) == ESP_OK && n > 0 && n <= sizeof(s_bat_hist)) {
        s_bat_hist_n = (uint8_t) n;
    }
    nvs_close(h);
    beep_set_tick_mute(!s_tick_on);
    ESP_LOGI(TAG, "扩展设置：按键音%s，电量历史 %d 条",
             s_tick_on ? "开" : "关", s_bat_hist_n);
}

/* 设置 MAC 伪装：立即应用 + 存 NVS（重启后仍生效） */
/* 强制走一次门户认证（串口 AUTH 命令 / 状态页三连按） */
/* 设置屏幕方向（0/90/180/270），存 NVS 并立刻生效 */
void app_set_rotation(int deg)
{
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) {
        deg = 0;
    }
    app_settings_t s;
    config_store_snapshot(&s);
    s.rot = (uint16_t) deg;
    config_store_save(&s);
    bsp_display_set_rotation(deg);
    s_force_redraw = true;
    ESP_LOGW(TAG, "屏幕方向 -> %d 度", deg);
}


/* 网页/串口改了夜间配置后叫醒 UI，免得等 5 秒轮询才生效 */
void app_ui_wake(void)
{
    if (s_ui_task_h != NULL) {
        xTaskNotifyGive(s_ui_task_h);
    }
}

/* 清掉"今天已推墨水屏"的标记：调完会重新走一次每日刷屏 */
/* 串口调试用：手动进入/退出夜间休眠（验证关掉后能开回来） */
void app_wifi_night(bool on)
{
    if (on) {
        s_night_idle = true;
        s_night_lite_req = false;
        s_morning_lite = false;
        s_sleep_screen_off = true;
        night_lite_wake_set(0);
        if (s_ui_task_h != NULL) {
            xTaskNotifyGive(s_ui_task_h);
        }
        wifi_sta_power(false);
        set_state(ST_NIGHT, "夜间休眠（息屏）");
    } else {
        s_night_idle = false;
        s_night_lite_req = false;
        s_morning_lite = false;
        s_sleep_screen_off = false;
        night_lite_wake_set(0);
        s_night_lite_pending_bl = -1;   /* 同自动退出：别让残留的 0 把背光关掉 */
        if (s_ui_task_h != NULL) {
            xTaskNotifyGive(s_ui_task_h);
        }
        wifi_sta_power(true);
        set_state(ST_WIFI, "手动开网");
    }
}

void app_reset_esl_push(void)
{
    s_esl_push_day = 0;
    s_esl_try_ms = 0;
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "eslpush", 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "已清除每日刷屏标记，下次联网会重新推送");
}

void app_force_auth(void)
{
    s_force_auth = true;
    /* 不再断开 WiFi：以前先重连，重连失败就白按了。
       现在直接用当前连接去做认证；真需要重连时由下面的等待逻辑处理。 */
    app_state_request(APP_ACT_RETRY);
    ESP_LOGW(TAG, "收到强制认证请求（不断开 WiFi，直接认证）");
}

/* 价签刷新方式（实验开关）：0 整屏 01 01 / 1 局部 01 00。
   只换最后那个控制字，数据照样整屏发，不会花屏。 */
void app_set_esl_partial(bool on)
{
    esl_ble_set_refresh_partial(on);
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "eslprt", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "价签刷新方式 -> %s（下次推送生效）",
             on ? "局部 01 00" : "整屏 01 01");
}

void app_set_portal_auth(bool on)
{
    s_portal_auth = on;
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "portal", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "门户认证 -> %s", on ? "开" : "关");
}

void app_set_mac(const char *macstr)
{
    if (wifi_sta_set_mac(macstr) != ESP_OK) {
        return;
    }
    snprintf(s_mac_str, sizeof(s_mac_str), "%s", macstr ? macstr : "");
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (s_mac_str[0] == '\0' || strcmp(s_mac_str, "reset") == 0) {
            nvs_erase_key(h, "mac");
        } else {
            nvs_set_str(h, "mac", s_mac_str);
        }
        nvs_commit(h);
        nvs_close(h);
    }
}

void ext_set_tick(bool on)
{
    s_tick_on = on;
    beep_set_tick_mute(!on);
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "tick", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "按键音 -> %s", on ? "开" : "关");
}

bool ext_tick_on(void)
{
    return s_tick_on;
}

void ext_note_battery(int pct)
{
    if (pct <= 0 || pct > 100) {
        return;
    }
    if (s_bat_hist_n > 0 && s_bat_hist[s_bat_hist_n - 1] == (uint8_t) pct) {
        return;
    }
    if (s_bat_hist_n < sizeof(s_bat_hist)) {
        s_bat_hist[s_bat_hist_n++] = (uint8_t) pct;
    } else {
        memmove(s_bat_hist, s_bat_hist + 1, sizeof(s_bat_hist) - 1);
        s_bat_hist[sizeof(s_bat_hist) - 1] = (uint8_t) pct;
    }
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "batr", s_bat_hist, s_bat_hist_n);
        nvs_commit(h);
        nvs_close(h);
    }
}

int ext_battery_trend(void)
{
    if (s_bat_hist_n < 2) {
        return 0;
    }
    return (int) s_bat_hist[s_bat_hist_n - 1] - (int) s_bat_hist[0];
}

int ext_battery_last(void)
{
    return s_bat_hist_n > 0 ? s_bat_hist[s_bat_hist_n - 1] : -1;
}

/* ------------------------------------------------------------ 闹钟存取 */
#define ALARM_NS "alarm"

static void alarm_load(void)
{
    nvs_handle_t h;
    if (nvs_open(ALARM_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    for (int i = 0; i < ALARM_MAX; i++) {
        char key[8], val[24];
        snprintf(key, sizeof(key), "a%d", i);
        size_t n = sizeof(val);
        if (nvs_get_str(h, key, val, &n) != ESP_OK) {
            continue;
        }
        int hh = 0, mm = 0, mask = 0, en = 0;
        if (sscanf(val, "%d:%d|%d|%d", &hh, &mm, &mask, &en) == 4) {
            s_alarms[i].hour = (uint8_t) hh;
            s_alarms[i].min = (uint8_t) mm;
            s_alarms[i].mask = (uint8_t) mask;
            s_alarms[i].en = en != 0;
        }
    }
    nvs_close(h);
}

/* 网页要显示当前闹钟设置，这里给个只读接口 */
bool app_alarm_get(int idx, int *hour, int *min, int *mask, bool *en)
{
    if (idx < 1 || idx > ALARM_MAX) {
        return false;
    }
    const alarm_t *a = &s_alarms[idx - 1];
    if (hour) *hour = a->hour;
    if (min)  *min  = a->min;
    if (mask) *mask = a->mask;
    if (en)   *en   = a->en;
    return true;
}

void alarm_set(int idx, int hour, int min, int mask, bool en)
{
    if (idx < 0 || idx >= ALARM_MAX) {
        return;
    }
    s_alarms[idx].hour = (uint8_t) hour;
    s_alarms[idx].min = (uint8_t) min;
    s_alarms[idx].mask = (uint8_t) mask;
    s_alarms[idx].en = en;
    nvs_handle_t h;
    if (nvs_open(ALARM_NS, NVS_READWRITE, &h) == ESP_OK) {
        char key[8], val[24];
        snprintf(key, sizeof(key), "a%d", idx);
        snprintf(val, sizeof(val), "%d:%d|%d|%d", hour, min, mask, en ? 1 : 0);
        nvs_set_str(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "闹钟%d = %02d:%02d 掩码%d %s", idx + 1, hour, min, mask, en ? "开" : "关");
}

const char *alarm_get(int idx)
{
    static char buf[24];
    if (idx < 0 || idx >= ALARM_MAX || !s_alarms[idx].en) {
        return "";
    }
    snprintf(buf, sizeof(buf), "%02d:%02d|%d|1", s_alarms[idx].hour,
             s_alarms[idx].min, s_alarms[idx].mask);
    return buf;
}

/* 每秒钟查一次：到点就响 */
static void alarm_tick(void)
{
    time_weather_t tw;
    time_weather_get(&tw);
    if (!tw.time_valid || s_alarm_ringing) {
        return;
    }
    int cur = tw.hour * 60 + tw.minute;
    /* 防重复键必须带日期：只存当日分钟数的话，单个每天闹钟第二天同一分钟
       会被这里挡掉，永不再响。 */
    int64_t cur_key = (int64_t) (tw.year * 100 + tw.month) * 100 + tw.day;
    cur_key = cur_key * 1440 + cur;
    if (cur_key == s_alarm_last_min) {
        return;
    }
    for (int i = 0; i < ALARM_MAX; i++) {
        if (!s_alarms[i].en) {
            continue;
        }
        if (s_alarms[i].hour != tw.hour || s_alarms[i].min != tw.minute) {
            continue;
        }
        if (s_alarms[i].mask != 0) {
            /* mask: bit0=周一 …；time_weather 的 weekday: 0=周日 */
            int wd = (tw.weekday + 6) % 7;      /* 转成 0=周一 */
            if (((s_alarms[i].mask >> wd) & 1) == 0) {
                continue;
            }
        }
        s_alarm_last_min = cur_key;
        s_alarm_ringing = true;
        s_screen = SC_ALARM;
        s_force_redraw = true;
        beep_alarm_start();
        ESP_LOGW(TAG, "闹钟响：%02d:%02d（第 %d 个）", tw.hour, tw.minute, i + 1);
        break;
    }
}

/* 短按 BOOT 触发一次水墨屏推送（任何页面都能用）。
   先倒计时 3 秒，这段时间里可以按一下价签把它唤醒；
   3 秒内再按一次 BOOT 取消。 */
static void btn_esl_push(void)
{
    esl_state_t es = esl_ble_state();
    if (es != ESL_IDLE && es != ESL_DONE && es != ESL_ERROR) {
        ESP_LOGW(TAG, "价签正忙：%s", esl_ble_status());
        return;
    }

    /* 拉天气/日历的 TLS 会临时占 30KB 左右，最多等 6 秒 */
    size_t free_int = 0;
    for (int i = 0; i < 20; i++) {
        free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (free_int >= 40000) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (free_int < 22000) {
        ESP_LOGE(TAG, "内存不足（%u），先别推价签", (unsigned) free_int);
        return;
    }
    if (free_int < 32000) {
        ESP_LOGW(TAG, "内存偏紧（%u），还是试一下", (unsigned) free_int);
    }

    if (s_esl_push_at_ms != 0) {
        s_esl_push_at_ms = 0;
        ESP_LOGI(TAG, "按键：取消本次推送");
        s_force_redraw = true;
        return;
    }
    s_esl_push_at_ms = esp_timer_get_time() / 1000 + 3000;
    s_esl_push_test_card = false;
    s_force_redraw = true;
    ESP_LOGI(TAG, "按键：3 秒后推送信息页（先唤醒价签）");
}

static void on_button(bsp_button_t btn, void *user)
{
    (void) user;

    pm_wake();          /* 任何按键都先唤醒屏幕 */
    /* 夜间时段内任何按键都临时唤醒并续期 60 秒。
       不能只在 s_night_lite_on 时设置：第一次按键后它已经被置 false，
       窗口内再按键就不会续期，到点会把用户正在看的页面踢走。 */
    if (s_sleep_screen_off || s_morning_lite ||
        (s_night_lite_req && config_night_lite(config_store_get()))) {
        night_lite_wake_set(now_ms() + NIGHT_LITE_WAKE_MS);
        ESP_LOGI(TAG, "夜间/早间按键：临时唤醒 60 秒");
    }
    if (s_tick_on) {
        beep_tick();    /* 短促按键音（可在网页/串口关掉） */
    }
    if (s_ui_task_h != NULL) {
        xTaskNotifyGive(s_ui_task_h);      /* 按键零等待，立刻重画 */
    }

    /* 闹钟在响：任意键按停，这一下不再触发别的动作；
       长按 BOOT 额外跳回状态页
       注意条件必须是 s_alarm_ringing（闹钟逻辑状态），不能用 beep_alarm_active()：
       蜂鸣器响满 BEEP_MAX_CYCLES(约3分钟)会自动停，之后 beep_alarm_active() 为 false，
       若用它做前提就再也清不掉 s_alarm_ringing —— alarm_tick 永久 return、UI 卡在闹钟页、
       夜间极简也因这个标志无限续期回不去。 */
    if (s_alarm_ringing || beep_alarm_active()) {
        bool to_status = (btn == BSP_BTN_BOOT && s_long_boot);
        bool was_alarm = s_alarm_ringing;
        beep_alarm_stop();
        if (was_alarm) {
            s_alarm_ringing = false;
            s_screen = SC_CLOCK;
            s_force_redraw = true;
        }
        /* 只清真正由这次响铃驱动的状态：倒计时到点(state=3)才复位，
           低电量提示/别的闹钟共用 beep 时不要动正在跑的倒计时。 */
        if (s_timer_state == 3 || was_alarm) {
            s_timer_state = 0;
        }
        s_long_boot = false;
        s_long_up = false;
        s_long_down = false;
        if (to_status) {
            s_screen = SC_STATUS;
            s_force_redraw = true;
            ESP_LOGI(TAG, "长按 BOOT：停止闹钟并回到状态页");
        } else {
            ESP_LOGI(TAG, "按键停止闹钟");
        }
        return;
    }

    /* 长按已经处理过：这次释放不再触发短按动作 */
    if (btn == BSP_BTN_BOOT && s_long_boot) { s_long_boot = false; return; }
    if (btn == BSP_BTN_UP && s_long_up) { s_long_up = false; return; }
    if (btn == BSP_BTN_DOWN && s_long_down) { s_long_down = false; return; }


    /* 扫描页：短按 BOOT 手动扫一次 */
    if (s_screen == SC_TRACKER && btn == BSP_BTN_BOOT) {
        if (esl_ble_tracker_scan_async(8000) == ESP_OK) {
            ESP_LOGI(TAG, "手动扫描：开始 8 秒（异步）");
        } else {
            ESP_LOGW(TAG, "手动扫描：正在扫或启动失败");
        }
        s_force_redraw = true;
        return;
    }

    /* 二维码页：短按 BOOT 在 WiFi / 仓库之间切换 */
    if (s_screen == SC_QR && btn == BSP_BTN_BOOT) {
        s_qr_mode = (s_qr_mode + 1) % 3;
        s_force_redraw = true;
        return;
    }

    /* 价签页：短按 BOOT 推送信息页 */
    if (s_screen == SC_ESL && btn == BSP_BTN_BOOT) {
        btn_esl_push();
        return;
    }

    

    /* 倒计时页：BOOT 开始/暂停/继续/复位，UP/DN 加减 1 分钟 */
    if (s_screen == SC_TIMER && !s_force_redraw) {
        int64_t now = esp_timer_get_time() / 1000;

        if (btn == BSP_BTN_BOOT) {
            if (s_timer_state == 0) {
                s_timer_end_ms = now + (int64_t) s_timer_min * 60000;
                s_timer_state = 1;
                ESP_LOGI(TAG, "倒计时开始：%d 分钟", s_timer_min);
            } else if (s_timer_state == 1) {
                s_timer_left_ms = s_timer_end_ms - now;
                if (s_timer_left_ms < 0) s_timer_left_ms = 0;
                s_timer_state = 2;
                ESP_LOGI(TAG, "倒计时暂停");
            } else if (s_timer_state == 2) {
                s_timer_end_ms = now + s_timer_left_ms;
                s_timer_state = 1;
                ESP_LOGI(TAG, "倒计时继续");
            } else {
                s_timer_state = 0;
                ESP_LOGI(TAG, "倒计时复位");
            }
            return;
        }
        if (btn == BSP_BTN_UP) {
            if (s_timer_state == 1 || s_timer_state == 2) {
                /* 倒计时在跑：UP/DN 直接翻页，去别的界面看状态 */
                s_screen = (s_screen + SC_CYCLABLE - 1) % SC_CYCLABLE;
                note_page_key();
                return;
            }
            if (s_timer_state == 0 || s_timer_state == 3) {
                s_timer_state = 0;
                if (s_timer_min < 99) {
                    s_timer_min++;
                }
                ESP_LOGI(TAG, "倒计时设为 %d 分钟", s_timer_min);
            }
            return;
        }
        if (btn == BSP_BTN_DOWN) {
            if (s_timer_state == 1 || s_timer_state == 2) {
                s_screen = (s_screen + 1) % SC_CYCLABLE;
                note_page_key();
                return;
            }
            if (s_timer_state == 0 || s_timer_state == 3) {
                s_timer_state = 0;
                if (s_timer_min > 1) {
                    s_timer_min--;
                }
                ESP_LOGI(TAG, "倒计时设为 %d 分钟", s_timer_min);
            }
            return;
        }
    }

    switch (btn) {
    case BSP_BTN_BOOT:
        if (s_screen == SC_CAPTCHA) {
            s_boot_pressed = 1;      /* 验证码页：换一张 */
            break;
        }
        /* 三连按在**任意页面**都生效：以前只在状态页计数，
           用户在其他页面按了等于白按。 */
        {
            int64_t tnow = esp_timer_get_time() / 1000;
            if (tnow - s_boot3_ms > 4000) {
                s_boot3_cnt = 0;        /* 超过 4 秒重新计数 */
            }
            s_boot3_ms = tnow;
            s_boot3_cnt++;
            ESP_LOGW(TAG, "BOOT 第 %d 次（4 秒内连按 3 次触发强制认证）", s_boot3_cnt);

            if (s_boot3_cnt >= 3) {
                s_boot3_cnt = 0;
                ESP_LOGW(TAG, "连按 3 次 BOOT：强制走一遍门户登录");
                set_state(ST_PROBE, "重新认证中");
                s_force_auth = true;          /* 无条件走一遍登录 */
                app_state_request(APP_ACT_RETRY);
                break;
            }
        }
        /* 下面是"单次按 BOOT"的原有行为，只在状态页做重试 */
        if (s_screen == SC_STATUS) {
            if (s_force_redraw) {
                s_boot3_cnt = 0;
                break;
            }
            s_boot_pressed = 1;
            ESP_LOGI(TAG, "手动触发重试（连按 %d 次）", s_boot3_cnt);
            set_state(ST_PROBE, "手动重试");
            app_state_request(APP_ACT_RETRY);
        }
        break;
    case BSP_BTN_UP:
        if (s_force_redraw) {
            break;
        }
        if (s_screen != SC_CAPTCHA) {
            s_screen = (s_screen + SC_CYCLABLE - 1) % SC_CYCLABLE;
            note_page_key();
        }
        break;
    case BSP_BTN_DOWN:
        if (s_force_redraw) {
            break;
        }
        if (s_screen != SC_CAPTCHA) {
            s_screen = (s_screen + 1) % SC_CYCLABLE;
            note_page_key();
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- 主逻辑 */

static bool wait_for_wifi(uint32_t timeout_ms)
{
    static bool shown_waiting = false;   /* 画过"正在连接"了吗 */
    static bool shown_result = false;    /* 画过结果了吗 */
    uint32_t waited = 0;
    while (!wifi_sta_connected()) {
        if (waited >= timeout_ms) {
            if (!shown_result) {
                boot_progress(60, "WiFi 没连上，先离线运行");
                shown_result = true;
            }
            return false;
        }
        /* 3 秒还没连上才提示一次；注意别在循环里反复画，否则文字一直闪 */
        if (!shown_waiting && waited >= 3000) {
            boot_progress(45, "正在连接 WiFi 中");
            shown_waiting = true;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        waited += 500;
    }
    if (!shown_result) {
        char line[40];
        snprintf(line, sizeof(line), "已连接 %s", wifi_sta_ip());
        boot_progress(70, line);
        shown_result = true;
    }
    return true;
}

/* 登录退避（定义在后面，这里先声明：do_login_round 要用） */
static bool login_backoff_active(void);
static void login_note_result(bool ok);


/* 登录一次会走 TLS + HTTP + 表单解析，缓冲区来来去去把内部 RAM 打成碎片：
   实测登录后"空闲 84KB / 最大块 40KB"，低于推墨水屏要的 60KB。
   ESP-IDF 没有堆压缩，能做的是把还挂着的连接关掉、让缓冲还回去，
   并把最大块打出来，好在日志里看清推送时机。 */
static void app_mem_tidy(const char *why)
{
    portal_keepalive_close();          /* 释放保活连接占的 socket 和缓冲 */
    vTaskDelay(pdMS_TO_TICKS(150));

    size_t fi = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t fb = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (fb < 24000) {
        ESP_LOGW(TAG, "内存整理(%s)：空闲 %uKB 最大块 %uKB —— 低于推送门槛 24KB",
                 why, (unsigned) (fi / 1024), (unsigned) (fb / 1024));
    } else {
        ESP_LOGI(TAG, "内存整理(%s)：空闲 %uKB 最大块 %uKB",
                 why, (unsigned) (fi / 1024), (unsigned) (fb / 1024));
    }
}

/* 返回：这次登录是否成功（OK 或 ALREADY）。
   调用方（force_auth 分支）要靠它决定要不要补 mark_login_done /
   刷新"最近联网"时间戳，不能靠猜。 */
static bool do_login_round(const portal_wlan_t *w)
{
    ESP_LOGI(TAG, "需要登录 (user_ip=%s ac_ip=%s)", w->wlan_user_ip, w->wlan_ac_ip);
    snprintf(s_last_ac, sizeof(s_last_ac), "%s", w->wlan_ac_ip);

    /* 账号密码从配置里读，网页后台随时能改 */
    app_settings_t cfg;
    config_store_snapshot(&cfg);

    char msg[PORTAL_MAX_MSG] = {0};
    portal_login_t r = portal_login(cfg.user, cfg.password, w, msg, sizeof(msg));
    bool ok = (r == PORTAL_LOGIN_OK || r == PORTAL_LOGIN_ALREADY);

    /* 兜底：登录被拒（含“已在线”顶号失败 / Errorcode 20 / 服务器拒绝）
       → 先注销本出口 IP 的会话（官方“下线”按钮走的就是 portalLogout），
         再完整重登一次。同一 IP 下清掉旧会话后重登，可避开跨 IP 抢占。 */
    if (!ok && r == PORTAL_LOGIN_FAILED) {
        char lmsg[PORTAL_MAX_MSG] = {0};
        ESP_LOGW(TAG, "登录被拒，兜底：注销本机会话后重登");
        portal_login_t lr = portal_logout(w, cfg.user, lmsg, sizeof(lmsg));
        ESP_LOGW(TAG, "兜底注销结果=%d msg=%s", (int) lr, lmsg[0] ? lmsg : "(无)");
        vTaskDelay(pdMS_TO_TICKS(4000));
        msg[0] = '\0';
        r = portal_login(cfg.user, cfg.password, w, msg, sizeof(msg));
        ok = (r == PORTAL_LOGIN_OK);
        ESP_LOGW(TAG, "兜底重登结果=%d %s", (int) r, ok ? "成功" : "仍失败");
    }

    login_note_result(ok);
    if (ok) {
        /* 只有"真成功"才计入成功统计，避免"账号已在线"虚高：
           - PORTAL_LOGIN_OK（真提交成功 / 顶号成功）直接记；
           - PORTAL_LOGIN_ALREADY 需实测能取到出口 IP，证明确实联网才记。 */
        int64_t okms = esp_timer_get_time() / 1000;
        /* 首次（尤其开机 60 秒内）也必须记：s_last_ok_ms 初值 0 不能挡住 */
        if (s_last_ok_ms == 0 || okms - s_last_ok_ms > 60000) {
            s_last_ok_ms = okms;
            bool real_ok = (r == PORTAL_LOGIN_OK);
            if (!real_ok) {
                char pip[32] = {0};
                real_ok = portal_get_public_ip(pip, sizeof(pip));
                ESP_LOGW(TAG, "账号已在线，实测出口 IP=%s，%s计入成功",
                         real_ok ? pip : "取不到", real_ok ? "" : "不");
            }
            if (real_ok) {
                stats_note_ok();
            }
            s_was_online = true;
        }
    }
    switch (r) {
    case PORTAL_LOGIN_OK:
        ESP_LOGI(TAG, "登录成功");
        app_evt_add(APP_EVT_LOGIN_OK, 0);   /* code=0：真提交了账号密码并成功 */
        set_state(ST_ONLINE, "登录成功");
        ui_back_to_clock();          /* 认证完成回时钟页，别把用户留在状态页 */
        break;
    case PORTAL_LOGIN_ALREADY:
        ESP_LOGI(TAG, "账号已在线：%s", msg);
        app_evt_add(APP_EVT_LOGIN_OK, 1);      /* code=1：门户说账号本来就在线 */
        set_state(ST_ONLINE, "账号已在线");
        ui_back_to_clock();
        break;
    case PORTAL_LOGIN_CAPTCHA:
        app_evt_add(APP_EVT_LOGIN_FAIL, (uint8_t) r);
        set_state(ST_ERROR, "验证码错误");
        break;
    case PORTAL_LOGIN_FAILED:
        app_evt_add(APP_EVT_LOGIN_FAIL, (uint8_t) r);
        ESP_LOGE(TAG, "登录失败：%s", msg);
        set_state(ST_ERROR, msg[0] ? msg : "服务器拒绝");
        break;
    default:
        app_evt_add(APP_EVT_LOGIN_FAIL, (uint8_t) r);
        set_state(ST_ERROR, "网络错误");
        break;
    }

    /* 登录流程结束：把残留连接放掉，顺手记一下内存状况 */
    app_mem_tidy("登录后");
    return ok;
}

/* 老版本的 app_config.h 里没有这三项：给个兜底，升级后不至于编译不过 */
#ifndef APP_PORTAL_BASE
#define APP_PORTAL_BASE "http://YOUR_PORTAL_IP:8090"
#endif
#ifndef APP_PORTAL_AC_IP
#define APP_PORTAL_AC_IP "YOUR_AC_IP"
#endif
#ifndef APP_PORTAL_SSID
#define APP_PORTAL_SSID "YOUR_CAMPUS_SSID"
#endif
#ifndef APP_SCHOOL
#define APP_SCHOOL "未配置"
#endif

/* 把编译期默认值填进配置结构，NVS 空的时候用 */
static void build_defaults(app_settings_t *d)
{
    memset(d, 0, sizeof(*d));
    strlcpy(d->wifi_ssid, APP_WIFI_SSID, sizeof(d->wifi_ssid));
    strlcpy(d->wifi_pass, APP_WIFI_PASS, sizeof(d->wifi_pass));
    strlcpy(d->user, APP_USER, sizeof(d->user));
    strlcpy(d->password, APP_PASSWORD, sizeof(d->password));
    strlcpy(d->lat, APP_WEATHER_LAT, sizeof(d->lat));
    strlcpy(d->lon, APP_WEATHER_LON, sizeof(d->lon));
    strlcpy(d->city, APP_WEATHER_CITY, sizeof(d->city));
    strlcpy(d->cal_url, APP_CAL_URL, sizeof(d->cal_url));
    strlcpy(d->static_ip, APP_STATIC_IP, sizeof(d->static_ip));
    strlcpy(d->portal_base, APP_PORTAL_BASE, sizeof(d->portal_base));
    strlcpy(d->portal_ac_ip, APP_PORTAL_AC_IP, sizeof(d->portal_ac_ip));
    strlcpy(d->portal_ssid, APP_PORTAL_SSID, sizeof(d->portal_ssid));
    strlcpy(d->portal_profile, "tyut_unicom", sizeof(d->portal_profile));
    /* 自定义学校（custom profile）：默认 POST + 国内门户最常见的字段名，
       用户只需改 custom_url（和必要的字段模板）即可接入任意学校 */
    strlcpy(d->portal_custom_method, "POST", sizeof(d->portal_custom_method));
    strlcpy(d->portal_custom_body,
            "userName={user}&passwd={pwd}&wlanAcIp={acip}&wlanUserIp={userip}",
            sizeof(d->portal_custom_body));
    d->rot = APP_ROT;
    d->brightness = APP_BRIGHTNESS;
    d->screen_off_min = APP_SCREEN_OFF_MIN;
    d->birthday = 0;        /* 0 = 不提醒生日 */
    /* 电池相关默认值（200mAh 电池）：以前 memset 后是 0，
       导致「低电量保持常亮」实际关着、和文档不一致（自查时发现） */
    d->batt_est_hours = 2;      /* 满电约 2 小时 */
    d->batt_low_min = 15;       /* 剩 15 分钟算低电量 */
    d->batt_low_keepon = 1;     /* 低电量时保持常亮 */
    d->probe_sec = 120;         /* 电池供电时 120 秒探测一次 */
    d->probe_plugged = 0;       /* 插电仍用 15 秒 */
    d->esl_opts = 0x0F;         /* 价签元素默认全开 */
    d->esl_opts_valid = 0;      /* 默认/老配置：0 仍按全开处理 */
    d->night_lite = 1;          /* 夜间关 WiFi 时只显示时间、亮度 10 */
    d->night_lite_valid = 1;    /* 新配置：显式生效（老 blob 读到 0 也按开启） */
}


/* ------------------------------------------------------- 日历在线补全 */

/*
 * 每 7 天拉一次（用户要求的频率）：
 *   - 内置表没覆盖当前年份 → 立刻补
 *   - 已经覆盖 → 7 天内不再拉（cal_remote_fetch 内部判断）
 *   - 拉不到就静默用内置表，日历照样能用
 */
static void cal_refresh_task(void *arg)
{
    (void) arg;

    /* 开机先让 WiFi、对时、登录这些正事跑完 */
    vTaskDelay(pdMS_TO_TICKS(20000));

    for (;;) {
        if (s_web_mode) {                 /* 网页专注模式：停日历刷新 */
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        time_weather_t tw;
        time_weather_get(&tw);

        const char *ip = wifi_sta_ip();
        bool online = ip != NULL && ip[0] != '\0';

        if (online && tw.time_valid && tw.year >= 2024) {
            if (!cal_remote_covers(tw.year)) {
                ESP_LOGI(TAG, "内置表没有 %d 年的安排，联网补一次", tw.year);
                cal_remote_fetch(tw.year, true);
            } else {
                /* 内部有 7 天限制，到点才会真的发请求 */
                cal_remote_fetch(tw.year, false);
            }

            /* 只拉当年。
               以前 11、12 月会顺手拉明年的，但明年的假期安排要等国务院公布，
               在那之前数据源里是空数组，拉了也只会多一条"没解析出数据"的警告。 */
        }

        vTaskDelay(pdMS_TO_TICKS(6 * 3600 * 1000));   /* 6 小时看一次 */
    }
}

/* ---------------------------------------------------------- 按键扫描固件 */
#if BTN_SCAN_MODE
/* 注意：GPIO19/20 是 ESP32-S3 的 USB D-/D+，绝不能当普通输入，
   否则 USB 直接掉线，串口和烧录都失联。43/44 是 UART 控制台，同理跳过。 */
static const int kScanPins[] = {
    0, 1, 2, 3, 4, 5, 6, 7,
    11, 12, 13, 14, 15, 16, 17, 18, 21,
    38, 39, 40, 41, 42, 45, 46, 47, 48,
};
#define SCAN_N ((int) (sizeof(kScanPins) / sizeof(kScanPins[0])))

static void button_scan_mode(void)
{
    int base[SCAN_N];

    for (int i = 0; i < SCAN_N; i++) {
        gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << kScanPins[i],
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&cfg);
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_LOGI(TAG, "===== 按键扫描开始 =====");
    for (int i = 0; i < SCAN_N; i++) {
        base[i] = gpio_get_level(kScanPins[i]);
        ESP_LOGI(TAG, "GPIO %2d 初始电平 %d", kScanPins[i], base[i]);
    }
    ESP_LOGI(TAG, "请依次按下每个按键，观察下面的变化日志");

    while (true) {
        for (int i = 0; i < SCAN_N; i++) {
            int v = gpio_get_level(kScanPins[i]);
            if (v != base[i]) {
                base[i] = v;
                ESP_LOGW(TAG, ">>> GPIO %d 电平 -> %d %s", kScanPins[i], v,
                         v == 0 ? "（按下？）" : "（松开）");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
#endif

/* ---------------------------------------------- 夜间 WiFi 省电
 *
 * 22:00 ~ 06:00：关闭 WiFi（这时候路由器一般是关的，开着只会刷 reason=201）。
 * 06:00：重新打开 WiFi，等联网后自动走门户认证。
 * 白天：WiFi 常开。
 */
static void night_wifi_task(void *arg)
{
    (void) arg;
    bool morning_sync_done = false;

    vTaskDelay(pdMS_TO_TICKS(120 * 1000));      /* 等开机流程稳定 */

    while (true) {
        if (s_web_mode) {                 /* 网页专注模式：别关 WiFi、别切极简 */
            vTaskDelay(pdMS_TO_TICKS(20000));
            continue;
        }
        time_t now = 0;
        time(&now);
        struct tm t;
        localtime_r(&now, &t);

        /* 必须用 SNTP 精确对过的时间才敢按"当前几点"关 WiFi。
           如果是 NVS 兜底恢复的估计时间（年份对但时分秒可能差几小时），
           估计值落在夜里就会误关 WiFi 好几个小时，正好错过早上认证窗口。
           这种情况宁可不省电，保持 WiFi 开着等 SNTP 校正。 */
        if (t.tm_year >= 120 && time_weather_is_exact()) {
            int hour = t.tm_hour;
            int minute = t.tm_min;
            /* 22:00~06:00 关 WiFi + 息屏；06:00~07:30 大字时间（低亮只显示 HH:MM） */
            /* 06:00 开网，夜间完全关闭 WiFi */
            bool night = (hour >= 22) || (hour < 6);
            /* 大字时间：06:00 起，到 07:30 结束（07:30:00 起恢复正常显示） */
            bool morning = (hour == 6) || (hour == 7 && minute < 30);

            if (night) {
                if (!s_night_idle) {
                    s_night_idle = true;
                    /* 需求：22:00~06:00 屏幕真正息屏；06:00 之后才是大字时间。
                       所以这里必须：不显示时间 + 强制息屏（背光全关、清屏）。 */
                    s_night_lite_req = false;
                    s_morning_lite = false;
                    s_sleep_screen_off = true;
                    night_lite_wake_set(0);
                    /* 关键：清掉"待恢复背光"，否则下一次普通页面绘制结束
                       会把背光按旧值重新点亮，表现为"夜里没熄屏"。 */
                    s_night_lite_pending_bl = 0;
                    if (s_ui_task_h != NULL) {
                        xTaskNotifyGive(s_ui_task_h);
                    }
                    wifi_sta_power(false);
                    set_state(ST_NIGHT, "夜间休眠（息屏）");
                    ESP_LOGW(TAG, "22:00~06:00 省电：关闭 WiFi，屏幕息屏（背光全关）");
                }
                morning_sync_done = false;
            } else {
                /* 白天：如果夜里关过网，这里重新打开 */
                if (s_night_idle) {
                    s_night_idle = false;
                    s_sleep_screen_off = false;
                    s_night_lite_req = false;
                    s_morning_lite = false;
                    night_lite_wake_set(0);
                    /* 进入夜间时 pending_bl 被设成了 0；退出时必须复位为 -1，
                       否则下帧绘制完会把背光设为 0，屏幕看起来是黑的。 */
                    s_night_lite_pending_bl = -1;
                    if (s_ui_task_h != NULL) {
                        xTaskNotifyGive(s_ui_task_h);
                    }
                    wifi_sta_power(true);
                    ESP_LOGW(TAG, "06:00 到了：重新打开 WiFi，等联网后自动认证");
                    app_evt_add(APP_EVT_NET_ON, 0);
                    set_state(ST_WIFI, "早上开网");
                }
                /* 06:00~07:30：低亮 10% 只显示 HH:MM；07:30 后恢复 */
                if (morning != s_morning_lite) {
                    s_morning_lite = morning;
                    if (s_ui_task_h != NULL) {
                        xTaskNotifyGive(s_ui_task_h);
                    }
                    ESP_LOGW(TAG, "%s", morning
                             ? "06:00~07:30 大字时间：背光 10%，只显示时间"
                             : "07:30 到了：退出大字时间，恢复正常显示");
                }

                /* 6 点这一段等联网对时（天气交给 8 点那次），一夜只做一次 */
                if (hour == 6 && !morning_sync_done) {
                    morning_sync_done = true;
                    for (int i = 0; i < 50 && !wifi_sta_connected(); i++) {
                        vTaskDelay(pdMS_TO_TICKS(500));
                    }
                    ESP_LOGI(TAG, "早上 6 点：只对时，天气交给 8 点那次");
                    /* 天气改成每天 8 点全量拉，这里不再重复请求 */
                }

                /* 6 点开网后自检兜底：
                   06:05 仍未联网 → 彻底重启 WiFi；06:10 仍未联网 → 软复位，今天只做一次。
                   注意：esp_restart 会把 .bss 清零，普通 static 标记活不过重启，
                   于是每次重启后条件再次成立 → 每 2.5 分钟重启一次直到 7 点
                   （路由器也夜里断电时就是重启风暴，把真正的关联机会全吃掉）。
                   所以「今天已软复位过」改用 RTC 保留内存 + 日期标记：
                   跨 esp_restart 保留，冷启动用 magic 判无效，第二天日期变了自动失效。 */
                {
#define PRE6_MAGIC 0x50524536u
                    static bool s_pre6_wifi_done = false;
                    RTC_NOINIT_ATTR static uint32_t s_pre6_magic;
                    RTC_NOINIT_ATTR static uint32_t s_pre6_day;
                    uint32_t today6 = (uint32_t) (t.tm_year + 1900) * 10000u
                                      + (uint32_t) (t.tm_mon + 1) * 100u
                                      + (uint32_t) t.tm_mday;
                    bool rebooted_today = (s_pre6_magic == PRE6_MAGIC &&
                                           s_pre6_day == today6);

                    /* 【无网场景】先看目标 AP 到底在不在附近。
                       reason=15（4-way 握手超时）很多时候不是板子的问题，
                       而是路由器还没上电 / 还没把 WiFi 起来 —— 这时硬重启、
                       甚至整机重启都毫无意义，只会打断仅有的关联机会、刷屏。
                       只有"AP 确实在附近（有真实 rssi）却连不上"才值得动手。
                       rssi 三个特殊值 -125/126/127 都算"看不见"。 */
                    const app_settings_t *cf6 = config_store_get();
                    int8_t rs6 = wifi_sta_target_rssi(cf6->wifi_ssid);
                    bool ap_visible = (rs6 > WIFI_RSSI_BUSY);

                    if (hour == 6 && minute >= 5 && minute < 10 &&
                        !s_pre6_wifi_done && !wifi_sta_connected()) {
                        s_pre6_wifi_done = true;
                        if (!ap_visible) {
                            ESP_LOGW(TAG, "06:05 自检：看不到目标 AP（rssi=%d），"
                                          "多半路由器还没上电，跳过硬重启，安静等", rs6);
                        } else {
                            ESP_LOGW(TAG, "06:05 自检：AP 在附近（rssi=%d）但未联网，彻底重启 WiFi", rs6);
                            wifi_sta_hard_restart();
                        }
                    }
                    if (hour == 6 && minute == 10 &&
                        !rebooted_today && !wifi_sta_connected()) {
                        if (!ap_visible) {
                            /* 不置 rebooted_today：等 AP 出现后仍有"软复位一次"的机会 */
                            ESP_LOGW(TAG, "06:10 自检：仍然看不到目标 AP，"
                                          "重启也连不上，不重启，继续等");
                        } else {
                            s_pre6_magic = PRE6_MAGIC;
                            s_pre6_day = today6;
                            ESP_LOGW(TAG, "06:10 自检：AP 在附近（rssi=%d）仍未联网，"
                                          "软复位兜底（今天只做一次）", rs6);
                            vTaskDelay(pdMS_TO_TICKS(3000));
                            esp_restart();
                        }
                    }
                    if (hour >= 7) {
                        s_pre6_wifi_done = false;   /* 硬重启标记是普通 static，跨重启无所谓 */
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20 * 1000));
    }
}


/* ---------------- 每日登录 ---------------- */
/* 校园网规则：登录一次，WiFi 下所有设备都能上网。
   板子负责每天完成这一次登录。
   每天 6:00 之后检查一次，当天没登录过就主动认证。 */
/* 只有登录成功（或确认已在线）才标记"今天已完成" */
static void mark_login_done(void)
{
    time_t now = time(NULL);
    if (now < 1600000000L) {
        return;
    }
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int day = (tm_now.tm_year + 1900) * 10000 + (tm_now.tm_mon + 1) * 100 + tm_now.tm_mday;
    if (s_last_login_day == day) {
        return;
    }
    s_last_login_day = day;
    nvs_handle_t h;
    if (nvs_open(EXT_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "dlogin", day);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "每日登录：今天(%d)已完成，标记成功", day);
}

/* 失败后至少隔 5 分钟再试 */
static int64_t s_last_login_try_ms = 0;

/* ---- 自动登录退避 ----
   失败后按 30 秒 / 1 分 / 2 分 / 5 分 / 10 分 / 30 分 逐级拉长，
   避免网络异常时每秒重试把门户刷爆（实测一夜几百次，有锁号风险）。
   手动触发（BOOT 连按 3 次、串口 AUTH）不走退避，随时可试。 */
static int64_t s_login_backoff_until = 0;   /* 早于这个时刻不再自动尝试 */
static int     s_login_fail_streak   = 0;

static bool login_backoff_active(void)
{
    if (s_login_backoff_until == 0) {
        return false;
    }
    return (esp_timer_get_time() / 1000) < s_login_backoff_until;
}

static void login_note_result(bool ok)
{
    if (ok) {
        if (s_login_fail_streak > 0) {
            ESP_LOGI(TAG, "自动登录成功，退避清零（之前连续失败 %d 次）",
                     s_login_fail_streak);
        }
        s_login_fail_streak = 0;
        s_login_backoff_until = 0;
        /* 认证成功就把 5 分钟节流也清掉。
           原来只有"网络从不通变通"才清（login_note_net_ok），
           验证码错/密码错这类"门户可达但登录失败"永远不会触发那条路径，
           结果成功一次后还要白等满 5 分钟才记得住"今天已登录"。 */
        s_last_login_try_ms = 0;
        return;
    }
    if (s_login_fail_streak < 6) {
        s_login_fail_streak++;
    }
    static const int steps[] = { 30, 60, 120, 300, 600, 1800 };
    int idx = s_login_fail_streak - 1;
    if (idx > 5) {
        idx = 5;
    }
    s_login_backoff_until = (esp_timer_get_time() / 1000)
                            + (int64_t) steps[idx] * 1000;
    ESP_LOGW(TAG, "自动登录失败第 %d 次，%d 秒内不再尝试",
             s_login_fail_streak, steps[idx]);
}

/* 网络"从不通变成通"时调用：立刻解除退避和节流。
   典型场景就是早上 6 点——路由器还没出网，认证连失败 6 次退避 30 分钟；
   等宽带在 6:10 通了，原来还要干等到 6:30 才重试。现在一探测通就立刻能登。
   只在"之前确实断过"时才调用（见 s_net_was_down），所以不会把门户刷爆。 */
static void login_note_net_ok(void)
{
    if (s_login_fail_streak > 0) {
        ESP_LOGI(TAG, "网络已恢复，清除登录退避（之前连续失败 %d 次）",
                 s_login_fail_streak);
    }
    s_login_fail_streak = 0;
    s_login_backoff_until = 0;
    s_last_login_try_ms = 0;       /* 顺手清掉"每天最多 5 分钟一次"的节流 */
}

/* 每日一言：后台任务拉一句，写回 esl_text 并更新价签 UI 缓冲。
   HTTP 吃栈，单独 8KB 任务跑（和串口 HITO 命令同一套逻辑，只是不回 JSON）。
   完成后置 s_daily_hito_done，主循环据此放行每日刷屏——保证推上去的是新句子。 */
static void daily_hito_task(void *arg)
{
    (void) arg;
    char sentence[96];
    bool ok = hitokoto_fetch(sentence, sizeof(sentence));
    if (ok) {
        /* save 前才重新快照，只改 esl_text 一个字段：
           拉取要几十秒，用任务开始时的旧快照整体 save 会回滚期间网页/串口
           改的配置（比如用户刚 SET daily_hito=0），这里避免 lost update。 */
        app_settings_t cfg;
        config_store_snapshot(&cfg);
        strlcpy(cfg.esl_text_long, sentence, sizeof(cfg.esl_text_long));
        cfg.esl_text_long_valid = 1;
        if (config_store_save(&cfg) == ESP_OK) {
            esl_ble_set_ui(cfg.esl_layout, config_esl_opts(&cfg), cfg.esl_text_long);
            ESP_LOGI(TAG, "每日一言已更新：%s", sentence);
        } else {
            ESP_LOGW(TAG, "每日一言保存失败，沿用旧句子");
        }
    } else {
        /* 拉不到（极端：四级兜底全失败）就沿用旧句子，别让今日刷屏卡住 */
        ESP_LOGW(TAG, "每日一言拉取失败，沿用旧句子");
    }
    /* 一次原子提交：清 running + 记完成日期。主循环只读 done_day，
       双核上不会出现"running 已清但 done 还没置"导致重复启动的窗口。
       必须用本地日期 YYYYMMDD（和主循环的 today/s_esl_push_day 同源）：
       用 time(NULL)/86400 的 UTC 天序号会在本地 08:00 翻转，与本地 00:00
       的推屏日期错配，导致次日 00:00~08:00 漏换一言。 */
    time_t done_now = time(NULL);
    struct tm done_tm;
    localtime_r(&done_now, &done_tm);
    int done_day = (done_tm.tm_year + 1900) * 10000
                   + (done_tm.tm_mon + 1) * 100 + done_tm.tm_mday;
    portENTER_CRITICAL(&s_daily_hito_lock);
    s_daily_hito_running = false;
    s_daily_hito_done_day = done_day;
    portEXIT_CRITICAL(&s_daily_hito_lock);
    vTaskDelete(NULL);
}

/* 是否在每日认证窗口 06:30~07:30（本地时间）。
   只有在这个窗口内才主动做门户认证；窗口外一律不主动登录，
   避免整天反复认证、一直卡“检测中”。已在线（探测 ONLINE）不受此限制。 */
static bool in_daily_login_window(void)
{
    time_t now = time(NULL);
    if (now < 1600000000L) {        /* 时间没同步，别乱判 */
        return false;
    }
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int m = tm_now.tm_hour * 60 + tm_now.tm_min;
    return (m >= 6 * 60 && m < 7 * 60 + 30);
}

static void daily_login_check(void)
{
    time_t now = time(NULL);
    if (now < 1600000000L) {        /* 时间还没同步，别乱登 */
        return;
    }
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int day = (tm_now.tm_year + 1900) * 10000 + (tm_now.tm_mon + 1) * 100 + tm_now.tm_mday;
    if (s_last_login_day == day) {
        return;                     /* 今天已经登过 */
    }
    /* 确保 6 点必过的节律：
       - 时间精确且处于 06:00~07:30 窗口 → 每 3 分钟重试（6:00~7:30 约 30 次机会）；
       - 时间不精确（RTC 掉电用 wx_ts 近似时间，无法可靠判断钟点）→ 每 8 分钟兜底尝试，防漏登；
       - 其它时间 → 每 30 分钟缓慢重试。
       成功/已在线后 s_last_login_day==今天 即停。 */
    bool exact = time_weather_is_exact();
    bool in_win = in_daily_login_window();
    int64_t cadence_ms;
    if (!exact) {
        cadence_ms = 8 * 60 * 1000;
    } else if (in_win) {
        cadence_ms = 3 * 60 * 1000;
    } else {
        cadence_ms = 30 * 60 * 1000;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_last_login_try_ms != 0 && now_ms - s_last_login_try_ms < cadence_ms) {
        return;
    }
    /* 关键窗口（6:00~7:30）内不受“失败退避”限制，保证这段一直在试；其它时间才退避。 */
    if (login_backoff_active() && exact && !in_win) {
        return;
    }
    s_last_login_try_ms = now_ms;
    ESP_LOGW(TAG, "每日登录：今天(%d)还没成功登录过，主动认证一次", day);
    s_force_auth = true;
    app_state_request(APP_ACT_RETRY);
}

void app_main(void)
{
    logring_start();       /* 越早越好：后面的日志都能留住 */
    /* 网络底层错误刷屏（DNS 202 / select timeout / TLS 连接失败）不代表固件故障，
       我们已用 W 级「探测失败(-1)」做摘要。实测一夜能刷 3500 条这种 E 级日志，
       把真正有用的信息全冲掉、还挤占 flog 环容量，所以在这里压掉它们。 */
    esp_log_level_set("esp-tls", ESP_LOG_NONE);
    esp_log_level_set("transport_base", ESP_LOG_NONE);
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
    ESP_LOGW(TAG, "复位原因：%s（code=%d）",
             app_reset_text((int) esp_reset_reason()), (int) esp_reset_reason());
#if BTN_SCAN_MODE
    button_scan_mode();
#endif

    /* OTA 回滚：旧实现在这里"一启动就标记有效"，等于把自动回滚彻底关掉
       （新固件即使能启动但随后崩溃，也不会退回旧槽）。
       现在改为：不在启动瞬间标记，而是延迟 OTA_CONFIRM_DELAY_MS 后仍存活才标记，
       让"能启动但短时间崩溃"的新固件能被 bootloader 回滚。
       只有存在 otadata 分区时才需要（单 factory 分区会报 not found otadata）。 */
    if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL) != NULL) {
        xTaskCreate(ota_confirm_task, "otaconf", 3072, NULL, 3, NULL);
    }
    {
        const esp_partition_t *run = esp_ota_get_running_partition();
        esp_app_desc_t desc;
        if (esp_ota_get_partition_description(run, &desc) == ESP_OK) {
            ESP_LOGI(TAG, "固件 %s 运行在分区 %s（编译 %s %s）",
                     desc.version, run ? run->label : "?", desc.date, desc.time);
        }
    }
    bsp_power_hold();     /* 电池供电必须锁电源，否则松手断电 */

    app_state_init();

    ESP_LOGI(TAG, "==================== 启动 ====================");
    ESP_LOGI(TAG, "CPU %u MHz | 内部 RAM %uK | PSRAM %uK",
             (unsigned) CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);
    ESP_LOGI(TAG, "芯片: %s %d 核  Flash %u MB",
             chip.model == CHIP_ESP32S3 ? "ESP32-S3" : "其它",
             chip.cores, (unsigned) (flash_size / (1024 * 1024)));

    if (bsp_display_init() != ESP_OK) {
        ESP_LOGE(TAG, "屏幕初始化失败，继续跑");
    } else {
        /* 开机动画（约 1.3 秒），结束后进主界面。
           USB 复位（调试时打开串口触发）走极速版，别让人干等。 */
        if (esp_reset_reason() == ESP_RST_USB) {
            boot_animate(6);
            vTaskDelay(pdMS_TO_TICKS(60));
            ESP_LOGW(TAG, "USB 复位：快速开机（不重播完整动画）");
        } else {
            boot_animate(1);
            vTaskDelay(pdMS_TO_TICKS(250));
        }
    }

    /* 按配置应用屏幕方向（0/90/180/270） */
    bsp_display_set_rotation((int) config_store_get()->rot);

    bsp_buttons_init();
    bsp_buttons_on_click(on_button, NULL);
    bsp_buttons_start();

    /* 界面任务尽早起来：WiFi 连接/对时的过程都能看到 */
    fw_size_kb();          /* 预热：系统页第一次打开就不用等 200ms */
    xTaskCreate(ui_task, "ui", 6144, NULL, 2, NULL);

    /* 环境声音按需启动：不再开机常开，进诊断页才开（省 CPU/内存）。
       见 ui_task 里对 SC_DIAG 的处理 */

    /* NVS 要先起，配置从里面读 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 启动统计：跨重启累计"启动次数 / 异常重启次数"。
       必须在 nvs_flash_init 之后、其它 NVS 用户之前。 */
    app_bootlog_init();
    {
        uint32_t boots = 0, abn = 0;
        int last = -1;
        app_bootlog_get(&boots, &abn, &last);
        if (abn > 0) {
            ESP_LOGW(TAG, "启动统计：第 %u 次启动，累计异常重启 %u 次（上次：%s）",
                     (unsigned) boots, (unsigned) abn,
                     last >= 0 ? app_reset_text(last) : "未知");
        } else {
            ESP_LOGI(TAG, "启动统计：第 %u 次启动，无异常重启记录", (unsigned) boots);
        }
    }

    bg_init();      /* 自定义背景图存在 storage 分区 */

    /* 配置：NVS 里有就用 NVS 的（网页改过），没有就用编译期默认值 */
    app_settings_t defaults;
    build_defaults(&defaults);
    config_store_init(&defaults);
    app_settings_t cfg;
    config_store_snapshot(&cfg);

    /* 站点参数交给门户组件：门户地址 / AC IP / 校园网 SSID 都能在网页或串口里改 */
    portal_profile_select(cfg.portal_profile);   /* 多学校 profile；默认 tyut_unicom */
    if (portal_profile_find(cfg.portal_profile) == NULL) {
        /* NVS 里残留了已删除/改名的 profile（例如升级后 ID 变了）：
           回退默认并落盘，否则每次启动都拿着一块无效配置跑 */
        ESP_LOGW(TAG, "profile \"%s\" 已不存在，回退 tyut_unicom", cfg.portal_profile);
        strlcpy(cfg.portal_profile, "tyut_unicom", sizeof(cfg.portal_profile));
        portal_profile_select(cfg.portal_profile);
        config_store_save(&cfg);
    }
    portal_set_site(cfg.portal_base, cfg.portal_ac_ip, cfg.portal_ssid);
    /* 自定义学校参数（custom profile 用），改完下一次认证即生效 */
    portal_set_custom(cfg.portal_custom_url, cfg.portal_custom_method,
                      cfg.portal_custom_body, cfg.portal_custom_ok,
                      cfg.portal_custom_fail);
    /* 主题：0..4 用内置，0xFF 用自定义（bg + accent） */
    if (cfg.theme_id == 0xFF) {
        bsp_theme_custom(cfg.theme_bg, cfg.theme_accent);
    } else if (cfg.theme_id < BSP_THEME_COUNT) {
        bsp_theme_load_preset(cfg.theme_id);
    } else {
        bsp_theme_load_preset(0);
    }
    bsp_theme_ensure_readable(bg_has_image());
    bsp_deco_set(cfg.deco_border, cfg.deco_icon, cfg.deco_tag);
    /* 墨水屏界面：0 选项 = 旧配置，用默认全开 */
    esl_ble_set_ui(cfg.esl_layout, config_esl_opts(&cfg), config_esl_text(&cfg));
    /* 主题昼夜 / 背景轮换：运行时直接读 config（下面 apply_* 里读） */

    usb_console_init();                      /* USB 串口网页（Web Serial）命令行 */
    stats_init();
    alarm_load();          /* 从 NVS 读闹钟 */
    ext_load();            /* 按键音开关 + 价签电量历史 */

    const esp_app_desc_t *desc = esp_app_get_description();
    ESP_LOGI(TAG, "YingWang v%s by %s（%s）", desc ? desc->version : "?",
             FW_AUTHOR, desc ? desc->date : "?");
    /* 日志里不打全账号和 SSID：诊断页、截图、提 issue 都会把日志带出去，
       账号是手机号（PII），SSID 里也可能带名字。只留够排错的头尾。 */
    char user_mask[32];
    char ssid_mask[40];
    {
        size_t n = strlen(cfg.user);
        if (n <= 7) {
            strlcpy(user_mask, "***", sizeof(user_mask));
        } else {
            snprintf(user_mask, sizeof(user_mask), "%.3s****%.4s", cfg.user,
                     cfg.user + n - 4);
        }
        size_t m = strlen(cfg.wifi_ssid);
        if (m <= 4) {
            strlcpy(ssid_mask, "***", sizeof(ssid_mask));
        } else {
            snprintf(ssid_mask, sizeof(ssid_mask), "%.3s***(%u 字符)",
                     cfg.wifi_ssid, (unsigned) m);
        }
    }
    ESP_LOGI(TAG, "账号: %s  WiFi: %s", user_mask, ssid_mask);

    cal_remote_init();                       /* 载入上次存下来的在线日历 */
    cal_remote_set_url(cfg.cal_url);
    xTaskCreate(cal_refresh_task, "cal", 6144, NULL, 3, NULL);

    bsp_display_backlight(cfg.brightness);
    last_input_set(now_ms());          /* 电源管理：从现在开始算空闲 */
    /* 关掉省电：这颗路由器的信标间隔 102ms，modem sleep 下
   每次收发都要等信标，网页会慢到打不开 */
    esp_wifi_set_ps(WIFI_PS_NONE);

    set_state(ST_WIFI, "等待路由器");
    if (s_mac_str[0] != '\0') {
        wifi_sta_set_mac(s_mac_str);      /* 必须在 start/connect 之前 */
    }
    wifi_sta_set_static_ip(cfg.static_ip);   /* 必须在 start 之前，否则先走了 DHCP */
    if (wifi_sta_start(cfg.wifi_ssid, cfg.wifi_pass) != ESP_OK) {
        ESP_LOGE(TAG, "WiFi 启动失败");
        set_state(ST_NOWIFI, "WiFi 启动失败");
        boot_hint("WiFi 启动失败");
        s_boot_phase = false;
        s_force_redraw = true;
    }

    /* 网络监控和天气要在联网后才有意义，先起任务让它们自己等 */

    /* 板载网页不随开机启动：在「网页」页长按 BOOT 才开启，避免常驻占用资源/射频 */

    /* 墨水屏页面预渲染（独立任务，每 5 分钟一次） */
    /* 5120 不是拍脑袋：实测 eslpre 在 3072 时高水位只剩 **16 字节**，一次更深的分支就会溢出。
           它要跑 BLE 起栈 + 整屏预渲染（snprintf/字体/PNG 路径都吃栈），原版 4096 也只剩 0.7K 余量。
           取 5120 = 实测用量 3.4K + 1.7K 余量，多花 2K 内部 RAM。 */
    xTaskCreate(esl_pre_task, "eslpre", 5120, NULL, 1, NULL);

#if ENABLE_PERIODIC_ESL_PUSH
    /* 定时推价签（已默认关闭，见 ENABLE_PERIODIC_ESL_PUSH 说明） */
    xTaskCreate(esl_schedule_task, "eslsch", 4096, NULL, 2, NULL);
#endif

    /* 夜间 WiFi 省电：23:00-07:00 只在整点开一会儿 */
    xTaskCreate(night_wifi_task, "nightwifi", 3072, NULL, 2, NULL);

    /* USB 复位（打开串口调试）时只等几秒，WiFi 在后台继续连 */
    /* USB 复位是调试场景：界面先出来，WiFi 后台连。
       但不能等 0 秒：那样会立刻判定没连上，把状态卡成未连接；
       而且 STA 正在关联时扫描会被拒，还会误判成目标不在附近。8 秒够快也够稳。 */
    uint32_t wifi_wait = (esp_reset_reason() == ESP_RST_USB) ? 8000 : 60000;
    if (!wait_for_wifi(wifi_wait)) {
        /* 只用一个 WiFi：连不上就继续后台重连，不换成别的配置。
           长时间连不上由「离线 30 分钟重启」兜底。 */
        ESP_LOGW(TAG, "%u 秒还没连上 WiFi，继续重连（后台）", (unsigned) (wifi_wait / 1000));
        set_state(ST_NOWIFI, "密码或信号有问题");
        s_boot_phase = false;      /* 不能让用户一直看开机画面 */
        s_force_redraw = true;
    } else {
        set_state(ST_PROBE, wifi_sta_ip());
        /* WiFi 起来后才能真正设置省电模式；开机那次太早，会被驱动忽略 */
        esp_wifi_set_ps(WIFI_PS_NONE);

        /* 开机画面上把第一次认证也走掉（最多 12 秒），
           这样底部能看到「网络已通 → 正在认证中 → 已认证」，
           而不是一闪而过就进主界面。 */
        boot_progress(80, "网络已通，正在认证中");
        {
            portal_wlan_t bw;
            memset(&bw, 0, sizeof(bw));
            portal_probe_t pr = portal_probe(&bw);
            if (pr == PORTAL_NEED_LOGIN && in_daily_login_window()) {
                /* 开机认证成功必须 mark_login_done：
                   现在登录成功会清 5 分钟节流，不记"今天已登"的话，
                   time_weather_start 对时成功后 daily_login_check 立刻看到
                   "今天没登过 + 节流已清"→ 几十秒内又白认证一遍。
                   mark_login_done 内部按日期幂等，重复调用无害。 */
                if (do_login_round(&bw)) {
                    mark_login_done();
                    int64_t bok = esp_timer_get_time() / 1000;
                    s_last_ok_probe_ms = bok;
                    s_last_net_ok_ms = bok;
                    s_net_was_down = false;
                }
                pr = portal_probe(&bw);
            }
            if (pr == PORTAL_ONLINE) {
                boot_progress(100, "已认证，进入主界面");
            } else {
                boot_progress(85, "认证未完成，进界面继续重试");
            }
            vTaskDelay(pdMS_TO_TICKS(600));
            /* 开机流程结束，交给 UI 任务 */
            s_boot_phase = false;
            s_force_redraw = true;
        }

        /* 网页后台不在这里自动启动：由状态页长按 BOOT 控制 */
    }

    time_weather_start(cfg.lat, cfg.lon, cfg.city);

    

    /* 验证码上屏 */
    portal_set_captcha_callback(on_captcha, NULL);

    ESP_LOGI(TAG, "空闲内存: %u KB",
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

    int fail_streak = 0;
    bool absent_logged = false;      /* "目标不在附近"只记一次日志 */
    const uint32_t ABSENT_WAIT_S = 60;
    bool was_connected = wifi_sta_connected();
    bool need_wifi_reload = false;

    for (;;) {
        /* 门户登录/探活始终运行：每日联网认证必须成功，网页专注模式也不暂停它 */
        /* 夜间省电：WiFi 关着，主循环先歇着，别去探测/重连。
           但重启请求得处理，不然网页点了"重启"要等到早上 7 点 */
        if (s_night_idle) {
            /* 夜间任务可能趁主循环执行到一半时把 s_night_idle 翻成 true，
               本轮后续的 set_state(ST_ERROR, ...) 会覆盖掉"夜间休眠"。
               这里每轮兜底纠正，确保状态页/串口/网页都显示"睡眠模式"。 */
            if (s_state != ST_NIGHT) {
                set_state(ST_NIGHT, "夜间休眠");
            }
            uint32_t night_acts = app_state_take_actions();
            if (night_acts & APP_ACT_REBOOT) {
                ESP_LOGW(TAG, "夜间收到重启请求");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
            /* 只重投真正需要白天做的动作。RECONNECT/RETRY 留着有意义，
               REDRAW 之类在 WiFi 关着的夜里重画纯属浪费，直接丢弃，
               免得攒了一夜白天集中消费触发多余重连。 */
            if (night_acts & (APP_ACT_RECONNECT | APP_ACT_RETRY)) {
                app_state_request(night_acts & (APP_ACT_RECONNECT | APP_ACT_RETRY));
            }
            /* 夜间 WiFi 本来就是固件主动关的，别在早上开网后误报一次掉线统计 */
            was_connected = false;
            /* 夜间屏幕 30 秒才刷一次，主循环也没必要 5 秒醒一次 */
            vTaskDelay(pdMS_TO_TICKS(30000));
            continue;
        }

        /* ---- 网页 / 按键发来的动作 ---- */
        uint32_t acts = app_state_take_actions();

        if (acts & APP_ACT_REBOOT) {
            ESP_LOGW(TAG, "收到重启请求");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        if (acts & APP_ACT_RECONNECT) {
            need_wifi_reload = true;
        }
        if (acts & APP_ACT_WIFI_FORCE) {
            /* 手动点了「重连 WiFi」：不能走 reload —— 它的去抖会以
               "凭据没变且还连着"为由直接返回，用户看到的就是"点了没反应"。
               这里显式断开重连，30 秒节流防住连点/网页自动重发。 */
            static int64_t s_force_ms = 0;
            int64_t nmf = esp_timer_get_time() / 1000;
            if (s_force_ms == 0 || nmf - s_force_ms >= 30000) {
                s_force_ms = nmf;
                ESP_LOGW(TAG, "收到手动重连请求，断开重连 WiFi");
                set_state(ST_WIFI, "手动重连");
                wifi_sta_force_reconnect();
            } else {
                ESP_LOGW(TAG, "手动重连请求太频繁（30 秒内重复），忽略");
            }
        }
        if (acts & APP_ACT_RETRY) {
            ESP_LOGI(TAG, "收到重试请求");
            fail_streak = 0;
            set_state(ST_PROBE, "手动重试");
        }
        if (acts & APP_ACT_REDRAW) {
            ESP_LOGI(TAG, "收到重画请求（背景图已更新）");
            s_force_redraw = true;
            s_clock_full = true;
            s_cal_day = -1;
        }

        if (need_wifi_reload) {
            need_wifi_reload = false;
            config_store_snapshot(&cfg);
            ESP_LOGW(TAG, "配置已更新，重连 WiFi: %s", cfg.wifi_ssid);
            set_state(ST_WIFI, "应用新配置");
            wifi_sta_reload(cfg.wifi_ssid, cfg.wifi_pass);

            if (!wait_for_wifi(120000)) {
                /* 只保留一组 WiFi：不改回去也不换别的，只报状态 */
                ESP_LOGW(TAG, "新配置 120 秒没连上，保持这组配置继续重连");
                set_state(ST_NOWIFI, "密码或信号有问题");
            }
            was_connected = wifi_sta_connected();
            continue;
        }

        /* ---- 连接状态 ---- */
        bool connected = wifi_sta_connected();

        /* 内存看门狗：真正卡死 TLS/BLE 的是"最大连续块"不足，不是总空闲。
           真机见过空闲 66KB 但最大块只剩 31KB，天气 EAGAIN、价签推不上去，
           而老判据（hfree<15K）永远不触发。改成双条件：
           - 总空闲 < 15K：极低，必重启
           - 最大块 < 20K 持续 5 分钟：严重碎片，重启自救
           推价签期间 BLE 会临时占 70KB+，这期间不判。 */
        {
            static int64_t frag_since = 0;
            size_t hfree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            size_t hblock = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
            bool esl_busy = (esl_ble_state() == ESL_PUSHING || esl_ble_state() == ESL_SCANNING);
            int64_t tnow = now_ms();
            if (hfree < 15000 && !esl_busy) {
                ESP_LOGE(TAG, "内部内存只剩 %u 字节，重启板子", (unsigned) hfree);
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
            if (hblock < 12000 && !esl_busy) {   /* 原 20000：正常水位就在 15~19K，等于长期踩线必被误杀 */
                if (frag_since == 0) {
                    frag_since = tnow;
                } else if (tnow - frag_since > 10 * 60 * 1000) {
                    ESP_LOGE(TAG, "内存碎片：最大连续块只剩 %u 字节（10 分钟未恢复），重启板子",
                             (unsigned) hblock);
                    /* 多等 800ms 让 flog 落盘，否则事后查不到"是谁重启的" */
                    vTaskDelay(pdMS_TO_TICKS(800));
                    esp_restart();
                }
            } else {
                frag_since = 0;
            }
        }

        /* 离线看门狗：连续 5 分钟连不上 WiFi 就重启一次。
           有些 AP/驱动卡死后，只有重启才能重新关联上。 */
        {
            static int64_t offline_since = 0;
            int64_t tnow = now_ms();
            if (connected) {
                offline_since = 0;
            } else if (offline_since == 0) {
                offline_since = tnow;
            } else if (tnow - offline_since >= OFFLINE_REBOOT_MS) {
                /* 以前这里是 esp_restart()。但"连不上"分两种：
                   驱动卡死（必须重启）和上游断网（重启没用）。
                   重启的代价是中断墨水屏推送、统计漏记，
                   表现成反复重启、屏幕不动，看起来像死机。
                   改成重连 WiFi，然后重新计时。 */
                ESP_LOGE(TAG, "离线已超过 %lld 分钟，重连 WiFi（不重启）",
                         (long long) (OFFLINE_REBOOT_MS / 60000));
                wifi_sta_force_reconnect();
                offline_since = tnow;          /* 再来一轮 */
            }
        }


        /* ---- 早高峰看门狗（06:00~07:30）----
           路由器刚开机时经常"关联成功又被踢"，一直对着同一个 AP 重试没用。
           连续 30 分钟「没拿到 IP」或「有 IP 但外网一直不通」，就把 WiFi 驱动
           整个重启一次继续试。
           以前只判前一种：6 点能拿到 IP、但 DNS 还没起来时它一次都不动作，
           板子对着一个半死的连接干等到 7:30（2026-11-25 实测就是这个形态）。 */
        {
            static int64_t s_wifi_down_ms = 0;
            time_t nowt = time(NULL);
            struct tm tmw;
            localtime_r(&nowt, &tmw);
            bool morning = (nowt > 1600000000L) &&
                           (tmw.tm_hour == 6 || (tmw.tm_hour == 7 && tmw.tm_min < 30));
            int64_t nm = esp_timer_get_time() / 1000;
            bool ip_ok = (wifi_sta_ip()[0] != '\0');
            bool net_ok = ip_ok && s_last_net_ok_ms != 0 &&
                          (nm - s_last_net_ok_ms < 30 * 60 * 1000);

            if (!morning || s_night_idle || net_ok) {
                s_wifi_down_ms = 0;
            } else if (s_wifi_down_ms == 0) {
                s_wifi_down_ms = nm;
            } else if (nm - s_wifi_down_ms >= 8 * 60 * 1000) {
                ESP_LOGE(TAG, "早上 8 分钟没真正联网（%s），硬重启 WiFi 再试",
                         ip_ok ? "有 IP 但外网不通" : "没拿到 IP");
                wifi_sta_hard_restart();
                s_wifi_down_ms = nm;       /* 再来一轮 30 分钟 */
            }
        }

        if (was_connected && !connected) {
            stats_note_drop();
            app_evt_add(APP_EVT_DROP, 0);
            s_hold_state = false;    /* 真掉线了：重新允许显示"检测中" */
            set_state(ST_WIFI, "掉线重连");
        }
        was_connected = connected;

        /* 备用 SSID：断开超过 45 秒就在 主 / 备2 / 备3 之间轮换（宿舍→教室→图书馆） */
        {
            static int alt_idx = 1;   /* 1=备2，首次切换别又回到刚失败的主 SSID */
            static int64_t alt_down_ms = 0;
            const app_settings_t *wf = config_store_get();
            int64_t nm = now_ms();
            if (connected) {
                alt_down_ms = 0;
            } else if (wf->wifi_alt_valid) {
                if (alt_down_ms == 0) {
                    alt_down_ms = nm;
                } else if (nm - alt_down_ms > 45000) {
                    const char *ss = NULL;
                    const char *pw = NULL;
                    switch (alt_idx % 3) {
                    case 0:  ss = wf->wifi_ssid;  pw = wf->wifi_pass;  break;
                    case 1:  ss = wf->wifi_ssid2; pw = wf->wifi_pass2; break;
                    default: ss = wf->wifi_ssid3; pw = wf->wifi_pass3; break;
                    }
                    if (ss != NULL && ss[0] != '\0') {
                        ESP_LOGW(TAG, "WiFi 断开 %lld 秒，切到备用 SSID：%.3s***",
                                 (long long) ((nm - alt_down_ms) / 1000), ss);
                        wifi_sta_reload(ss, pw != NULL ? pw : "");
                    }
                    alt_idx++;
                    alt_down_ms = nm;
                }
            }
        }

        if (connected) {
            portal_client_set_my_ip(wifi_sta_ip());
        }

        if (!connected) {
            esl_ble_set_net_ready(false);
        }

        if (!connected) {
            /*
             * 策略（和手机端一致）：
             *   目标热点不在附近 → 安静等着，不空转重连
             *   在附近 → 重连，最多等 30 秒拿 IP
             *
             * 注意 wifi_sta_target_rssi() 有三个"非普通值"，不能一律当成
             * 「不在附近」——扫描要切信道，会把握手打断，误判过一次：
             *   BUSY    正在关联，扫描会打断它 → 让驱动自己走完
             *   UNKNOWN 扫描没成功，其实什么都没看到 → 仍然去连
             *   ABSENT  确实扫不到，还要再对上 reason=201 才算数
             */
            app_settings_t cf;
            config_store_snapshot(&cf);
            int8_t rssi = wifi_sta_target_rssi(cf.wifi_ssid);

            if (rssi == WIFI_RSSI_BUSY) {
                /* 正在关联：别插手脚，等驱动把这一轮走完 */
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            if (rssi == WIFI_RSSI_UNKNOWN) {
                if (esp_timer_get_time() / 1000 < 25000) {
                    /* 开机早期驱动还在初始化，等它自己连上 */
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }
                /* 扫描被拒 ≠ 不在附近：往下照常重连 */
            } else if (rssi == WIFI_RSSI_ABSENT) {
                int lr = wifi_sta_last_reason();
                if (lr != 201) {
                    /* 扫不到，但上次断开不是 NO_AP_FOUND（201）：
                       203/204/15/8 都意味着 AP 就在附近，只是没连上。
                       最可能是扫描自己把关联打断了，或者刚好赶上 AP 换信道。
                       这种情况下"安静等着"会把故障放大成 60 秒不动。 */
                    ESP_LOGW(TAG, "扫描没看到 %s，但上次断开 reason=%d"
                             "（不像是不在附近），照样重连", cf.wifi_ssid, lr);
                } else {
                    set_state(ST_NOWIFI, "目标不在附近");
                    if (!absent_logged) {
                        ESP_LOGI(TAG, "附近没有 %s（reason=201），等着（不重连）",
                                 cf.wifi_ssid);
                        absent_logged = true;
                    }
                    vTaskDelay(pdMS_TO_TICKS(ABSENT_WAIT_S * 1000));
                    continue;
                }
            }
            absent_logged = false;
            char b[48];
            if (rssi > WIFI_RSSI_ABSENT) {
                snprintf(b, sizeof(b), "重连 %d dBm", rssi);
            } else {
                snprintf(b, sizeof(b), "重连（信号未知）");
            }
            set_state(ST_WIFI, b);
            wifi_sta_reload(cf.wifi_ssid, cf.wifi_pass);
            wait_for_wifi(30000);
            continue;
        }

        /* ---- 探测并登录 ---- */
        portal_wlan_t w;
        memset(&w, 0, sizeof(w));
        /* 已经在线就不要再弹"检测中"：静默探测，只有结果变了才改状态。
           否则每 15 秒屏幕闪一次，看着像一直在重连 */
        bool was_online = (s_state == ST_ONLINE);
        if (!was_online && fail_streak == 0 && !s_hold_state) {
            set_state(ST_PROBE, wifi_sta_ip());
        }
        daily_login_check();           /* 每天一次的主动登录 */

        /* 刚拿到 IP：这里补设 DNS（事件回调只置了标志，见 wifi_sta.h 的说明） */
        if (wifi_sta_take_dns_dirty()) {
            wifi_sta_reapply_dns();
        }

        /* DNS 解析失败 → 换一个候选。但**要退避**：
           6 点那次的现象是路由器压根没出网，DNS 换到哪个都一样，
           每 30 秒换一次只是持续扰动 lwIP 的 dns 表（历史上见过
           "unknown dns_table entry state" 的 panic），还占 CPU。
           改成 30s → 60s → 120s → 300s 封顶，探测一旦成功就复位。 */
        if (portal_take_dns_failed()) {
            s_net_was_down = true;      /* 解析不了 = 出口有问题，恢复后要清退避 */
            static const int dns_backoff_s[] = { 30, 60, 120, 300 };
            int bi = s_dns_fail_n;
            if (bi > 3) {
                bi = 3;
            }
            int64_t nowd = esp_timer_get_time() / 1000;
            if (nowd - s_last_dns_fix_ms > (int64_t) dns_backoff_s[bi] * 1000) {
                s_last_dns_fix_ms = nowd;
                if (s_dns_fail_n < 99) {
                    s_dns_fail_n++;
                }
                ESP_LOGW(TAG, "检测到 DNS 解析失败（连续 %d 次），换下一个候选，下次至少等 %d 秒",
                         s_dns_fail_n, dns_backoff_s[bi]);
                wifi_sta_dns_rotate();
            }
        }

        /* 按时间看门狗：只要"有 IP 但连续 N 分钟探测不成功"就动手，
           不再依赖探测返回的具体类型（以前卡在"检测中"就不会触发） */
        {
            int64_t nowm = esp_timer_get_time() / 1000;
            if (s_last_ok_probe_ms == 0) {
                s_last_ok_probe_ms = nowm;
            }
            int64_t no_ok_ms = nowm - s_last_ok_probe_ms;
            if (wifi_sta_ip()[0] != '\0' && no_ok_ms > 3 * 60 * 1000) {
                ESP_LOGE(TAG, "已 %lld 秒没有探测成功，主动重连 WiFi",
                         (long long) (no_ok_ms / 1000));
                s_last_ok_probe_ms = nowm;      /* 再来一轮 3 分钟 */
                s_stuck_cnt++;
                /* 只重连，不重启：
                   重启会让板子陷入"刚连上又重启"的循环，反而永远连不上。 */
                wifi_sta_force_reconnect();
            }
        }

        batt_model_tick();
        batt_low_tick();

        portal_probe_t probe = portal_probe(&w);

        /* 手动要求强制认证：不管探测怎么说，都直接走一遍门户登录。
           典型场景：你知道网络断了/认证过期，想立刻重登一次。 */
        if (s_force_auth) {
            /* 一次性请求：进来就消费掉，失败后靠下面的短重试节流再来，
               不能留着 true 让主循环每轮都傻等 30 秒 WiFi 刷爆门户。 */
            s_force_auth = false;
            ESP_LOGW(TAG, "强制认证请求（探测结果=%d）", (int) probe);

            /* 请求没走到 do_login_round 就失败时，把 5 分钟节流缩到 1 分钟：
               平时成功/失败由 login_note_result 管退避，这里只是别让一次
               "WiFi 还没连上"浪费掉整整 5 分钟的早高峰窗口。 */
            int64_t retry_now = esp_timer_get_time() / 1000;
            s_last_login_try_ms = retry_now - 4 * 60 * 1000;

            /* WiFi 没连上就先等它（最多 30 秒），否则发什么都白搭 */
            int waited = 0;
            while (wifi_sta_ip()[0] == '\0' && waited < 30) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                waited++;
            }
            if (wifi_sta_ip()[0] == '\0') {
                ESP_LOGE(TAG, "强制认证失败：WiFi 30 秒内没连上");
                set_state(ST_ERROR, "WiFi 没连上");
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }

            /* 真·强制：不管探测结果如何，都走一遍门户登录。
               但登录前必须有真实的 wlanUserIp（强制认证时没有 302 跳转，
               门户首页给的 IP 是空的，提交空值等于白烧验证码）。 */
            if (w.wlan_user_ip[0] == '\0' || w.wlan_ac_ip[0] == '\0') {
                if (!portal_refresh_params(&w)) {
                    set_state(ST_ERROR, "拿不到门户参数");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;       /* s_force_auth 已消费，1 分钟后由 daily_login 重试 */
                }
            }
            ESP_LOGW(TAG, "开始强制门户认证（user_ip=%s ac_ip=%s）",
                     w.wlan_user_ip, w.wlan_ac_ip);
            set_state(ST_LOGIN, "强制认证");
            bool login_ok = do_login_round(&w);

            /* 强制认证成功后，下面 PORTAL_ONLINE 的整段会 continue 跳过，
               这里必须自己补上：标记今天已登录 + 刷新"最近联网"时间戳。
               否则早高峰看门狗以为 30 分钟没联网，6:30 硬重启一个刚登好的 WiFi。
               失败时什么都不做：保留退避（login_note_result 已设置），下一轮再试。 */
            if (login_ok) {
                int64_t fok = esp_timer_get_time() / 1000;
                s_last_ok_probe_ms = fok;
                s_last_net_ok_ms = fok;
                s_net_was_down = false;
                mark_login_done();
            }
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        if (probe == PORTAL_ONLINE) {
            s_last_ok_probe_ms = esp_timer_get_time() / 1000;
            s_last_net_ok_ms = s_last_ok_probe_ms;
            s_stuck_cnt = 0;
            if (s_dns_fail_n != 0) {
                ESP_LOGI(TAG, "网络恢复，DNS 退避档位清零（之前连续失败 %d 次）", s_dns_fail_n);
                s_dns_fail_n = 0;
            }
            if (s_net_was_down) {
                s_net_was_down = false;
                login_note_net_ok();
            }
            mark_login_done();      /* 已在线 = 今天的登录任务已完成 */

            /* 每天第一次连上网之后，刷新一次墨水屏。
               等 30 秒是为了让天气/空气质量先拉下来，推上去的才是新数据。 */
            time_t now_t = time(NULL);
            if (now_t > 1600000000L && s_online_since_ms == 0) {
                s_online_since_ms = esp_timer_get_time() / 1000;
            }
            if (now_t > 1600000000L && s_online_since_ms != 0) {
                struct tm tm_now2;
                localtime_r(&now_t, &tm_now2);
                int today = (tm_now2.tm_year + 1900) * 10000
                            + (tm_now2.tm_mon + 1) * 100 + tm_now2.tm_mday;
                int64_t online_ms = (esp_timer_get_time() / 1000) - s_online_since_ms;
                int64_t now_m = esp_timer_get_time() / 1000;

                /* 天气必须就绪才推送：下面的 wx_ready 门禁保证不会推"暂无天气"，
                   推成功就记账、当天不再重试。天气晚到的场景由 wx_ready 处理
                   （没到就等下一轮，不记账），不需要在这里作废今日标记——
                   否则天气每小时刷新都会触发一次重复推屏（BLE 抢 2.4G、耗电）。 */

                /* 每日一言：今天第一次推送前，先把价签上那行字换成新的一言。
                   任务在后台跑（HTTP 吃栈），没完成前先不推，等下一轮循环——
                   这样推上去的就是新句子，不用为换句子多刷一次屏。 */
                /* 和任务里的 done_day 同源：都用本地日期 YYYYMMDD（today），
                   不要用 now_t/86400 的 UTC 天序号——它本地 08:00 才翻转，
                   会和本地 00:00 的推屏日期错配，次日早晨漏换一言。 */
                bool hito_ready = true;
                /* 今天已经推过屏（重启恢复的 eslpush）就不再拉，避免拉了却不上屏、
                   网页显示新句子而价签还是旧句子的不一致。 */
                if (config_daily_hito(config_store_get()) && s_esl_push_day != today &&
                    s_daily_hito_day != today) {
                    bool done, running;
                    portENTER_CRITICAL(&s_daily_hito_lock);
                    done = (s_daily_hito_done_day == today);
                    running = s_daily_hito_running;
                    portEXIT_CRITICAL(&s_daily_hito_lock);
                    if (done) {
                        s_daily_hito_day = today;   /* 任务已完成（成功或兜底沿用旧句） */
                    } else if (!running) {
                        running = true;
                        s_daily_hito_running = true;
                        /* 12KB：HTTPS 兜底源要做 mbedTLS 握手，8KB 水位偏低 */
                        if (xTaskCreate(daily_hito_task, "dyhito", 12288, NULL, 2, NULL) != pdPASS) {
                            s_daily_hito_running = false;
                            s_daily_hito_day = today;  /* 创建失败：跳过，别把刷屏卡死 */
                            ESP_LOGW(TAG, "每日一言任务创建失败，沿用旧句子");
                        }
                    }
                    if (s_daily_hito_day != today) {
                        hito_ready = false;            /* 还在拉，下一轮再看 */
                    }
                }

                /* 失败后 10 分钟再试一次；成功后今天不再推 */
                if (hito_ready && s_esl_push_day != today && online_ms > 30000 &&
                    (s_esl_try_ms == 0 || now_m - s_esl_try_ms >= 10 * 60 * 1000)) {
                    /* 注意：10 分钟节流只在真正尝试推送时才启动。天气没到就不推、
                       也不记账，更不能启动节流——否则天气 1 分钟后到达也要干等 10 分钟。 */
                    /* 天气还没到就不推：推上去也是"暂无天气"，
                       而且成功会记账导致当天再无机会。等下一轮。
                       用 wx_ready 控制，不能用 continue（会跳过下面的 delay 忙循环）。 */
                    bool wx_ready = true;
                    {
                        time_weather_t tw_push;
                        time_weather_get(&tw_push);
                        if (!tw_push.weather_valid) {
                            wx_ready = false;
                            ESP_LOGW(TAG, "每日刷屏：天气还没拉到，稍后再推（不记账）");
                        }
                    }
                    if (wx_ready) {
                    s_esl_try_ms = now_m;   /* 真要推了才开始节流计时 */
                    ESP_LOGW(TAG, "每日刷屏：今天(%d)第一次连上网，刷新墨水屏", today);
                    /* BLE 起来要一块 60KB 左右的连续内部内存。登录刚结束时
                       碎片多（实测空闲 82KB 但最大块只有 34KB），先整理一下
                       能明显提高这一步的成功率；整理完还是不够就让 prepare 自己
                       报错，交给下面"10 分钟后再试"的分支。 */
                    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 60000) {
                        app_mem_tidy("每日刷屏前");
                    }
                    /* 关键：prepare 只把画面渲染到内存，不会连价签。
                       真正发出去要用 push_info（扫描→连接→推图→断开）。 */
                    esp_err_t er = esl_ble_prepare(true);
                    if (er == ESP_OK) {
                        ESP_LOGI(TAG, "每日刷屏：画面已渲染，开始推送到价签");
                        er = esl_ble_push_info();
                    }
                    ESP_LOGI(TAG, "每日刷屏结果: %s", esp_err_to_name(er));
                    /* BLE 和 WiFi 共用 2.4G，推图期间 WiFi 容易漏 beacon
                       被 AP 判超时踢掉（日志里 reason=2 占了七成）。
                       推完先等 3 秒让射频稳住，再继续探测。 */
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    if (er == ESP_OK) {
                        /* 只有真的推成功才记账，当天不再重试 */
                        s_esl_push_day = today;
                        nvs_handle_t hh;
                        if (nvs_open(EXT_NS, NVS_READWRITE, &hh) == ESP_OK) {
                            nvs_set_i32(hh, "eslpush", today);
                            nvs_commit(hh);
                            nvs_close(hh);
                        }
                    } else {
                        ESP_LOGW(TAG, "推送没成功，10 分钟后再试");
                    }
                    } /* wx_ready */
                }
            }
            /* 只在"离线→在线"时记一次，且最少隔 60 秒：网络抖动不会刷爆计数。
               注意：下面会立刻把 s_was_online 置 true，所以"刚连上"要提前存下来，
               否则后面判断 !s_was_online 永远为假，预渲染一次都跑不到。 */
            bool first_online = !s_was_online;
            if (first_online) {
                s_was_online = true;
                int64_t now_ms = esp_timer_get_time() / 1000;
                /* 开机 60 秒内就探到在线也要记：s_last_ok_ms 初值 0 不能挡住 */
                if (s_last_ok_ms == 0 || now_ms - s_last_ok_ms > 60000) {
                    s_last_ok_ms = now_ms;
                    stats_note_ok();
                }
            }
            if (fail_streak) {
                ESP_LOGI(TAG, "网络已恢复");
                fail_streak = 0;
            }
            portal_client_set_my_ip(wifi_sta_ip());   /* 登录时用当前 IP */
            s_hold_state = false;                     /* 已经在线，恢复正常状态显示 */
            if (first_online) {
                /* 只记"离线→在线"这一次，否则每 15 秒一条把环形记录刷满。
                   这条表示"探测直接 204、没有提交门户登录"。 */
                app_evt_add(APP_EVT_ONLINE, 0);
            }
            set_state(ST_ONLINE, wifi_sta_ip());
            esl_ble_set_net_ready(true);      /* 允许推价签 */
            esl_ble_note_authed();        /* 墨水屏状态取最近 10 分钟的记录 */
            /* 预渲染一次，省掉推送时现场画的两秒。
               不能只在"刚连上"画：开机是 联网 → 预渲染 → 下发配置，
               set_ui 一改（哪怕只是把同样的配置再写一遍）缓存就作废了，
               预渲染等于白做。所以这里补一条"缓存空了就重画"，节流 60 秒，
               既不会每 15 秒探测都重画，也不会让推送永远走现画。 */
            {
                static int64_t s_pre_try_ms = 0;
                int64_t nowp = esp_timer_get_time() / 1000;
                bool cache_empty = !esl_ble_cache_valid();
                if (first_online || (cache_empty && nowp - s_pre_try_ms > 60000)) {
                    s_pre_try_ms = nowp;
                    esp_err_t perr = esl_ble_prepare(true);
                    if (perr != ESP_OK) {
                        ESP_LOGW(TAG, "预渲染失败(%s)，推送时再现场画", esp_err_to_name(perr));
                    } else {
                        ESP_LOGI(TAG, "已预渲染墨水屏信息页（%s）",
                                 first_online ? "首次联网" : "缓存被配置改动作废后补画");
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(check_interval_s() * 1000));
            continue;
        }

        if (probe == PORTAL_UNREACHABLE) {
            /* 有 IP 却完全不通：常见于 lwIP/DNS 卡死（今天实测卡了 4 小时）。
               自己不会恢复，需要主动重连甚至重启。 */
            s_net_was_down = true;      /* 记下来：等外网恢复时清退避 */
            if (wifi_sta_ip()[0] != '\0') {
                s_stuck_cnt++;
                if (s_stuck_cnt == 8) {
                    ESP_LOGW(TAG, "连续 %d 次有 IP 却不通，主动重连 WiFi", s_stuck_cnt);
                    wifi_sta_force_reconnect();
                } else if (s_stuck_cnt >= 40) {
                    /* 以前这里也重启。有 IP 但外网不通，通常是上游 DNS/网关问题，
                       重启解决不了，反而把推送和统计打断。改成重连并归零计数。 */
                    ESP_LOGE(TAG, "连续 %d 次不通（约 10 分钟），重连 WiFi（不重启）",
                             s_stuck_cnt);
                    wifi_sta_force_reconnect();
                    s_stuck_cnt = 0;
                    s_last_ok_probe_ms = esp_timer_get_time() / 1000;
                }
            }
            set_state(ST_ERROR, "网络不可达");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        s_stuck_cnt = 0;      /* 只要没走到"不可达"就清零 */

        /* 透明桥接：认证由路由器统一完成，板子不需要登录。
           这里绝不能提交门户登录，否则可能把整条会话顶掉。 */
        if (!s_portal_auth && !s_force_auth) {
            s_hold_state = true;      /* 下一轮别再弹"检测中"，保留这条提示 */
            set_state(ST_ERROR, "需要认证（已关闭自动登录）");
            vTaskDelay(pdMS_TO_TICKS(15000));
            continue;
        }

        /* 探测已经能拿到门户页面，说明外网刚恢复：先把退避/节流清掉，
           否则这一轮会被下面的 backoff 直接挡掉。 */
        s_last_net_ok_ms = esp_timer_get_time() / 1000;
        /* 看门狗以 s_last_ok_probe_ms 判"多久没探测成功"。
           NEED_LOGIN 也是探测成功（门户可达），必须同步刷新，
           否则持续需登录时每 3 分钟被误判为掉线、强行重连，
           打断登录退避节奏。
           例外：DNS 连续解析失败时，"门户可达"根本说明不了链路正常
           （实测门户把任意 HTTP 都劫持成 200，DNS 已死也判成需要登录），
           此时刷新看门狗会让 3 分钟自动重连永远不触发，卡"检测中"一整天，
           只能手动 RECONNECT 才恢复。所以这种情况故意不刷新。 */
        if (s_dns_fail_n == 0) {
            s_last_ok_probe_ms = s_last_net_ok_ms;
        }
        if (s_net_was_down) {
            s_net_was_down = false;
            login_note_net_ok();
        }
        /* 非 6:30~7:30 认证时段：不做门户登录（已在线在上面 PORTAL_ONLINE 已处理，
           不受此限）。避免非窗口时间反复认证、一直卡“检测中”；等窗口内再执行。 */
        if (!in_daily_login_window() && !s_force_auth) {
            s_hold_state = true;
            set_state(ST_ERROR, "非认证时段");
            vTaskDelay(pdMS_TO_TICKS(check_interval_s() * 1000));
            continue;
        }
        if (login_backoff_active()) {
            /* 退避中：只显示状态，不再提交，等退避时间到 */
            s_hold_state = true;
            set_state(ST_ERROR, "登录失败，退避中");
            vTaskDelay(pdMS_TO_TICKS(check_interval_s() * 1000));
            continue;
        }
        set_state(ST_LOGIN, w.wlan_ac_ip);
        do_login_round(&w);

        /* 连上之后盯 30 秒：门户一冒头就再登一次，通了立刻收工 */
        bool ok = false;
        for (int i = 0; i < 10; i++) {
            portal_wlan_t tmp;
            memset(&tmp, 0, sizeof(tmp));
            portal_probe_t pr2 = portal_probe(&tmp);
            if (pr2 == PORTAL_ONLINE) {
                ok = true;
                break;
            }
            if (pr2 == PORTAL_NEED_LOGIN) {
                ESP_LOGI(TAG, "又冒出门户，再登一次（第 %d 次）", i + 1);
                do_login_round(&tmp);
            }
            vTaskDelay(pdMS_TO_TICKS(3000));
        }

        if (ok) {
            fail_streak = 0;
            s_hold_state = false;
            set_state(ST_ONLINE, wifi_sta_ip());
            time_weather_refresh();     /* 刚联网，顺手更新天气 */
            vTaskDelay(pdMS_TO_TICKS(check_interval_s() * 1000));
        } else {
            fail_streak++;
            s_was_online = false;
            stats_note_fail();
            /* 失败退避：15 → 30 → 60 → 120 秒封顶 */
            uint32_t wait_s = 15u << (fail_streak > 3 ? 3 : (fail_streak - 1));
            if (wait_s > 120) wait_s = 120;
            char buf[40];
            snprintf(buf, sizeof(buf), "第 %d 次失败", fail_streak);
            set_state(ST_ERROR, buf);
            vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
        }
    }
}
