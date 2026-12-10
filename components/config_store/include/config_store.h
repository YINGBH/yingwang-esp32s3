/*
 * 配置持久化（NVS）
 *
 * 之前 WiFi 密码和宽带账号是编译期常量，改一次就得重新编译烧录。
 * 现在存到 NVS：网页后台能直接改，掉电不丢，改完不用接电脑。
 *
 * 首次开机 NVS 是空的，用传进来的编译期默认值填充。
 */
#ifndef _CONFIG_STORE_H_
#define _CONFIG_STORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define CFG_SSID_MAX 33
#define CFG_PASS_MAX 65
#define CFG_USER_MAX 33
#define CFG_TEXT_MAX 32
#define CFG_URL_MAX  128
#define CFG_PROFILE_MAX 32

typedef struct {
    uint32_t magic;           /* 校验值放最前：以后加字段不会让旧配置失效 */
    char     wifi_ssid[CFG_SSID_MAX];
    char     wifi_pass[CFG_PASS_MAX];
    char     user[CFG_USER_MAX];
    char     password[CFG_PASS_MAX];
    char     lat[16];
    char     lon[16];
    char     city[CFG_TEXT_MAX];
    char     cal_url[CFG_URL_MAX];  /* 日历数据地址，{year} 占位 */
    uint8_t  brightness;      /* 背光 0-100 */
    uint8_t  screen_off_min;  /* 无操作多少分钟后息屏，0=常亮（复用原来的保留字节） */
    uint16_t birthday;        /* 生日 mm*100+dd（如 1031 = 10月31日），0=不设置 */
    char     static_ip[32];    /* 静态 IP，空=用 DHCP */
    uint16_t rot;              /* 屏幕方向 0/90/180/270 */

    /* ── 校园网门户（新加，放在末尾保证旧 blob 前缀不变）──────
       空字符串 = 用编译期默认值（app_config.h 里的 APP_PORTAL_*） */
    char     portal_base[CFG_URL_MAX];   /* 门户地址，如 http://10.0.0.1:8090 */
    char     portal_ac_ip[48];           /* AC IP（wlanacip） */
    char     portal_ssid[48];            /* 校园网 SSID（大小写敏感） */

    /* ── 熄屏策略（末尾追加，旧 blob 读出来是 0 = 老行为）──────
       charge_off : 插着电时也允许息屏（1=允许；0=插电常亮）
       off_bright : 息屏后背光；0=全关+清屏，1..100=低亮度常显（AOD，减轻残影） */
    uint8_t  charge_off;
    uint8_t  off_bright;

    /* ── 主题（末尾追加；旧 blob 读出来全是 0 = 深蓝默认主题）──────
       theme_id   : 内置主题序号 0..BSP_THEME_COUNT-1；0xFF = 自定义
       theme_bg   : 自定义背景色（RGB565）
       theme_fg_  : 保留 */
    uint8_t  theme_id;
    uint16_t theme_bg;
    uint16_t theme_accent;

    /* ── 装饰层（二次元定制）：边框 / 角标图标 / 角标文字 ────── */
    uint8_t  deco_border;     /* 0 无 1 细线 2 圆角 3 双线 */
    uint8_t  deco_icon;       /* 0 无 1 星星 2 爱心 3 音符 4 樱花 5 月亮 */
    char     deco_tag[16];    /* 左下角小字，空 = 不显示 */
    uint8_t  deco_grid;       /* 1 = 画淡网格背景 */

    /* ── 自动化：主题昼夜切换 / 背景图轮换（末尾追加）────── */
    uint8_t  theme_auto;      /* 1 = 按日出日落在 theme_day/theme_night 之间切 */
    uint8_t  theme_day;       /* 白天主题序号 */
    uint8_t  theme_night;     /* 夜里主题序号 */
    uint8_t  bg_rotate;       /* 0 关 / 1 每小时换 / 2 每天换 */

    /* ── 墨水屏界面（末尾追加）──────
       esl_layout : 0 标准（日历+天气） / 1 大字时间
       esl_opts   : bit0 日历 bit1 天气 bit2 日出日落 bit3 品牌版本
       0 = 旧配置读出来（用默认全开） */
    uint8_t  esl_layout;
    uint8_t  esl_opts;
    char     esl_text[48];    /* 自定义一行字 */
    uint16_t batt_used_min;   /* 电池供电累计分钟（充电时回补），续航估算用 */
    uint8_t  batt_est_hours;  /* 满电预计能用多少小时，0 = 默认 2（200mAh） */
    uint8_t  esl_img_mode;    /* 已废弃：自定义图片已移除，字段保留只为不破坏旧 blob 布局 */

    /* ↓ 新字段只能往这里追加，绝不能插到上面去：
       插在中间会让旧配置 blob 的偏移全部错位（踩过）。 */
    uint8_t  batt_low_min;    /* 剩余多少分钟算低电量，0 = 默认 15 */
    uint8_t  batt_low_keepon; /* 1 = 低电量时保持常亮（不自动息屏） */
    uint16_t probe_sec;       /* 电池供电时的探测间隔（秒），0 = 默认 120 */
    uint8_t  probe_plugged;   /* 1 = 插电时也用 probe_sec（默认 0：插电用 15 秒） */
    uint8_t  esl_opts_valid;  /* 1 = esl_opts 是用户显式设的（含 0=全关）；0 = 老配置，0 按全开兼容 */

    /* ── 夜间极简省电（和 22:00~06:00 关 WiFi 同时生效）──────
       night_lite      : 1 = 背光 10、只显示 HH:MM、分钟级刷新
       night_lite_valid: 0 = 老配置，按 1（开启）兼容；1 = 用户显式设过（含 0）
       仍然放在末尾：插到上面会让旧 blob 偏移错位（踩过）。 */
    uint8_t  night_lite;
    uint8_t  night_lite_valid;

    /* ── 每日一言（末位追加；插到中间会让旧 blob 偏移错位，踩过）──
       daily_hito      : 1 = 每天首次联网自动拉一句一言换掉 esl_text
       daily_hito_valid: 0 = 老配置，按 1（开启）兼容；1 = 用户显式设过（含 0） */
    uint8_t  daily_hito;
    uint8_t  daily_hito_valid;

    /* ── 长自定义文字（末位追加；插到中间会让旧 blob 偏移错位，踩过）──
       esl_text_long 存超过旧 esl_text[48] 容量的长句子（如最长一言 21 字/63 字节）。
       旧配置 blob 没有这个字段，读出来全 0 → config_esl_text() 回退到 esl_text。
       esl_text_long_valid: 1 = 用过长字段（哪怕清空）；0 = 老配置，用 esl_text。 */
    char     esl_text_long[96];
    uint8_t  esl_text_long_valid;

    /* ── 已废弃：股票功能已移除，这两个字段仅为保持 NVS blob 布局而保留 ──
       直接删除会让结构体变短，NVS 里旧 blob 的长度对不上，magic 校验失败会
       连 WiFi / 账号一起丢配置。不要再读写它们。 */
    char     stock_code[16];
    uint8_t  stock_code_valid;

    /* ── DDL 倒计时（末位追加；旧 blob 读出来全 0 = 未设置）──
       ddl_name[i] 显示名（≤11 字节），ddl_md[i] = mm*100+dd，0 = 未设置。
       设置方式：串口/网页 `SET ddl1=期末:01-15`（空值 = 清除）。 */
    char     ddl_name[3][12];
    uint16_t ddl_md[3];
    uint8_t  ddl_valid;

    /* ── 课表（末位追加；旧 blob 全 0 = 未设置）──
       tt_line[d]（d=0 周一 … 6 周日）格式：
       "08:00-09:40 高数 A101|10:00-11:40 英语 B202"，节与节用 | 分隔。 */
    char     tt_line[7][128];
    uint8_t  tt_valid;

    /* ── 备用 WiFi（末位追加；旧 blob 全 0 = 未设置）──
       断开超过 45 秒就在 主/备用2/备用3 之间轮换，适配宿舍/教室/图书馆。 */
    char     wifi_ssid2[32];
    char     wifi_pass2[64];
    char     wifi_ssid3[32];
    char     wifi_pass3[64];
    uint8_t  wifi_alt_valid;

    /* ── 多学校 profile（末位追加，旧 blob 读出来全 0 = 默认 tyut_unicom）──
       只存 ID，协议细节在 components/portal/portal_profiles.c 注册表里。 */
    /* ---- 自定义学校（custom profile）：任意门户的兜底通道 ----
       模板占位符：{user} {pwd} {userip} {acip} {ssid}
       有这套参数，任何学校都能接入，不必等注册表里新增适配器。 */
    char     portal_custom_url[192];     /* 完整登录 URL（含协议/主机/路径），空=未配置 */
    char     portal_custom_method[8];    /* POST / GET，默认 POST */
    char     portal_custom_body[512];    /* POST body 或 GET 查询串模板 */
    char     portal_custom_ok[96];       /* 成功关键字（strstr），空=靠 generate_204 判定 */
    char     portal_custom_fail[96];     /* 失败关键字（strstr），空=不判 */

    char     portal_profile[CFG_PROFILE_MAX];
} app_settings_t;

/**
 * 价签元素开关的生效值：
 *   - 用户显式设过（含 0）→ 原样返回
 *   - 老配置（未设过）→ 0 视作全开 0x0F
 */
uint8_t config_esl_opts(const app_settings_t *c);

/**
 * 夜间极简省电模式的生效值：
 *   - 用户显式设过（含 0）→ 原样返回
 *   - 老配置（未设过）→ 按开启（1）处理
 */
uint8_t config_night_lite(const app_settings_t *c);

/**
 * 每日一言的生效值：
 *   - 用户显式设过（含 0）→ 原样返回
 *   - 老配置（未设过）→ 按开启（1）处理
 */
uint8_t config_daily_hito(const app_settings_t *c);

/**
 * 价签自定义文字的生效值（长句支持）：
 *   - 新配置用了 esl_text_long → 返回它
 *   - 老配置（没用过长字段）→ 返回 esl_text
 * 两种情况下都保证是 NUL 结尾的合法 UTF-8。
 */
const char *config_esl_text(const app_settings_t *c);

/**
 * 初始化并加载配置。
 * @param defaults 编译期默认值（app_config.h），NVS 为空时使用
 */
esp_err_t config_store_init(const app_settings_t *defaults);

/** 取当前配置（只读指针，直接指向内部存储） */
const app_settings_t *config_store_get(void);

/**
 * 拷贝一份配置快照。
 * 网页线程和主线程会同时访问，用这个拿副本，别长期持有内部指针。
 */
void config_store_snapshot(app_settings_t *out);

/** 修改并保存。返回 ESP_OK 表示已写入 NVS */
esp_err_t config_store_save(const app_settings_t *s);

/** 恢复出厂设置（清掉 NVS 里的配置，下次开机用编译期默认值） */
esp_err_t config_store_reset(void);

/**
 * 这份配置是不是从 NVS 读出来的（而不是编译期默认值）。
 * 开机连不上 WiFi 时，主程序据此决定要不要退回默认配置救场。
 */
bool config_store_from_nvs(void);

/** 配置被改过几次（主程序用来判断要不要重连 WiFi） */
uint32_t config_store_generation(void);

/** 打码显示密码，日志和网页里用：abcdef → a****f */
void config_store_mask(const char *in, char *out, size_t cap);

#endif  // _CONFIG_STORE_H_