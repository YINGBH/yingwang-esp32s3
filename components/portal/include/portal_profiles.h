/*
 * 多学校 / 多运营商门户 profile 注册表
 *
 * 设计目标：
 *   - 把"学校 + 运营商"从硬编码的 *.wlan 协议里抽出来，变成一个可选择的 ID；
 *   - 当前只有 tyut_unicom 是完整适配器，其他 profile 先登记公开信息，
 *     状态标为 REGISTERED / PARTIAL，避免伪装成已支持；
 *   - 验证码模型仍由 storage 分区的 model_q.bin 提供，一个固件同一时刻只能
 *     装一个模型；profile 只描述验证码规格，不假装能动态切换模型权重。
 */
#ifndef PORTAL_PROFILES_H
#define PORTAL_PROFILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 门户协议家族。只有 WLAN 家族当前有完整适配器。 */
typedef enum {
    PORTAL_FAMILY_WLAN = 0,       /* index.wlan / portalLogin.wlan（TYUT 联通） */
    PORTAL_FAMILY_WLAN_EMBED,     /* indexs.wlan 框架页 + portal.wlan iframe（CMCC） */
    PORTAL_FAMILY_EPORTAL,        /* Dr.COM / ePortal JSONP（SCUT 等） */
    PORTAL_FAMILY_SRUN,           /* 深澜 srun challenge/login（CUP 等） */
    PORTAL_FAMILY_RUIJIE,         /* 锐捷 Web 认证 */
    PORTAL_FAMILY_CUSTOM,         /* 用户自定义：任意门户，参数在配置里填 */
    PORTAL_FAMILY_UNKNOWN
} portal_family_t;

/** 密码加密方式。 */
typedef enum {
    PORTAL_CRYPT_NONE = 0,        /* 明文提交（仅用于已确认 HTTPS 或校园内网） */
    PORTAL_CRYPT_RSA512_B64X2,    /* RSA-512 PKCS#1 v1.5 + 双重 Base64（TYUT） */
    PORTAL_CRYPT_XENCODE,         /* 深澜 xencode */
    PORTAL_CRYPT_MD5,             /* 锐捷 / ePortal 常见摘要 */
    PORTAL_CRYPT_OTHER
} portal_crypto_t;

/** 适配器实现状态，避免"登记了 = 能用"的误解。 */
typedef enum {
    PORTAL_ADAPTER_READY = 0,     /* 已真机跑通 */
    PORTAL_ADAPTER_PARTIAL,       /* 部分接口已实现，仍需现场抓包验证 */
    PORTAL_ADAPTER_REGISTERED     /* 只登记公开资料，协议适配器尚未实现 */
} portal_adapter_state_t;

typedef struct {
    const char *id;                  /* NVS 存的 ID，如 tyut_unicom */
    const char *name;                /* 展示名 */
    const char *school;
    const char *isp;
    portal_family_t family;
    portal_crypto_t crypto;
    portal_adapter_state_t state;

    const char *probe_url;
    const char *index_path;          /* NULL = 不用建会话 */
    const char *captcha_path;        /* NULL = 无验证码 */
    const char *login_path;
    const char *force_path;
    const char *logout_path;
    const char *redirect_path;

    bool  captcha_required;
    uint8_t captcha_digits;
    uint8_t captcha_width;
    uint8_t captcha_height;
    const char *captcha_chars;       /* NULL = 未确认 */

    const char *note;                /* 适配状态说明 */
    const char *source_url;          /* 公开资料来源 */
} portal_profile_t;

/* ---------------------------------------------------------------------------
 * 家族适配器接口 —— 公用框架的核心扩展点
 *
 * 各家族模块（如 wlan / eportal / srun）在启动时把自己的适配器注册进来，
 * portal_client 侧只按 family 查表调用，不再写死 if/switch。
 * 新增一所学校的完整流程因此变成：
 *   1) portal_profiles.c 加一条 profile；
 *   2) family 已注册 -> 直接用；否则注册一个新的 portal_family_adapter_t。
 *
 * login 用 const void* 传 wlan 参数，避免本头文件反向依赖 portal_client.h。
 * 返回值与 portal_login_t 的整数值一致（见 portal_client.h）。
 * ------------------------------------------------------------------------- */
typedef struct {
    portal_family_t family;
    const char *name;            /* 展示名，如 "wlan" */
    /* NULL = 该家族尚未实现，必须明确失败 */
    int (*login)(const portal_profile_t *pf,
                 const char *user, const char *password,
                 const void *wlan,
                 char *msg, size_t msg_len);
} portal_family_adapter_t;

/** 注册适配器。同 family 重复注册会被忽略（幂等）。返回是否可用。 */
bool portal_family_register(const portal_family_adapter_t *ad);

/** 按 family 查找适配器，未注册返回 NULL。 */
const portal_family_adapter_t *portal_family_lookup(portal_family_t f);

size_t portal_family_adapter_count(void);
const portal_family_adapter_t *portal_family_adapter_at(size_t idx);

/** 按 ID 精确查找，找不到返回 NULL。 */
const portal_profile_t *portal_profile_find(const char *id);

/** 当前生效 profile；永远非空（默认 tyut_unicom）。 */
const portal_profile_t *portal_profile_current(void);

/** 选择 profile。未知 ID 返回 false 且不改变当前值。 */
bool portal_profile_select(const char *id);

/** 注册表遍历。 */
size_t portal_profile_count(void);
const portal_profile_t *portal_profile_at(size_t idx);

/** 该 profile 是否有完整适配器。 */
bool portal_profile_ready(const portal_profile_t *p);

/** 家族名，用于日志与网页展示。 */
const char *portal_profile_family_name(portal_family_t f);

/** 适配器状态名。 */
const char *portal_profile_state_name(portal_adapter_state_t s);

#ifdef __cplusplus
}
#endif

#endif /* PORTAL_PROFILES_H */
