/*
 * campus_portal —— 校园网门户「多学校 / 多运营商」可复用框架
 *
 * 设计目标（为什么这样切）：
 *   1. **零项目依赖**：只依赖 C 标准库。不 include 任何具体工程的 config_store /
 *      webui / bsp / captcha.h。别的固件复制整个目录即可用。
 *   2. **HTTP 可注入**：模块不绑定 esp_http_client。调用方通过 cp_set_http()
 *      注入自己的传输实现（esp_http_client / 别的栈 / 单元测试里的假实现都行）。
 *   3. **验证码不在模块里**：验证码模型是"学校特定 + 大文件"，放进框架只会让
 *      别人编译不过。WLAN 等家族由调用方写 adapter 实现，模块只提供框架与
 *      通用 custom 适配器。
 *   4. **profile 可裁剪**：内置表只是默认值，调用方可以 cp_set_builtin_profiles()
 *      换成自己的表，或用 cp_register_profile() 运行时追加。
 *
 * 一句话：这个模块解决"按 ID 选门户协议 + 通用兜底"，不解决"具体协议怎么发"。
 *
 * 协议家族：
 *   WLAN / WLAN_EMBED / EPORTAL / SRUN / RUIJIE —— 需要调用方注册 adapter
 *   CUSTOM —— 模块自带通用适配器（URL + 字段模板 + strstr 关键字判定）
 */
#ifndef CAMPUS_PORTAL_H
#define CAMPUS_PORTAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ 枚举 */
typedef enum {
    CP_FAMILY_WLAN = 0,      /* index.wlan / portalLogin.wlan（联通式） */
    CP_FAMILY_WLAN_EMBED,    /* indexs.wlan 框架页 + iframe */
    CP_FAMILY_EPORTAL,       /* Dr.COM / ePortal JSONP */
    CP_FAMILY_SRUN,          /* 深澜 srun challenge/login */
    CP_FAMILY_RUIJIE,        /* 锐捷 Web 认证 */
    CP_FAMILY_CUSTOM,        /* 通用兜底：URL + 字段模板 */
    CP_FAMILY_UNKNOWN
} cp_family_t;

typedef enum {
    CP_STATE_READY = 0,      /* 有可用适配器，真机验证过 */
    CP_STATE_PARTIAL,        /* 部分实现，需现场抓包 */
    CP_STATE_REGISTERED      /* 仅登记资料，调用会明确失败 */
} cp_state_t;

typedef enum {
    CP_LOGIN_OK = 0,
    CP_LOGIN_FAILED,
    CP_LOGIN_ALREADY,        /* 账号已在别处在线 */
    CP_LOGIN_CAPTCHA,        /* 验证码错误 */
    CP_LOGIN_NETERR,         /* 网络/框架错误，或不支持 */
    CP_LOGIN_NOT_READY       /* profile 未实现适配器 */
} cp_login_t;

/* ------------------------------------------------------------- profile */
typedef struct {
    const char *id;          /* 唯一 ID，如 "tyut_unicom" */
    const char *name;        /* 展示名 */
    const char *school;
    const char *isp;
    cp_family_t family;
    cp_state_t  state;
    const char *note;        /* 状态说明 / 适配要求 */
    const char *source_url;  /* 公开资料来源 */
    void       *user;        /* 调用方私有数据，adapter 可读 */
} cp_profile_t;

/* --------------------------------------------------------- 登录上下文 */
/* 调用方把当前网络/账号信息填进来；密码明文传入，由 adapter 自行加密 */
typedef struct {
    const char *user;
    const char *password;
    const char *user_ip;     /* 本机在校园网的 IP（可能为空） */
    const char *ac_ip;       /* AC / BAS IP（可能为空） */
    const char *ssid;
} cp_ctx_t;

/* ----------------------------------------------------------------- 适配器 */
/* 家族适配器：family 的登录实现。返回 cp_login_t。msg 用于回传原因。 */
typedef struct {
    cp_family_t family;
    const char *name;
    cp_login_t (*login)(const cp_profile_t *profile,
                        const cp_ctx_t *ctx,
                        char *msg, size_t msg_len);
} cp_adapter_t;

/* --------------------------------------------------------------- 传输注入 */
/*
 * HTTP 传输回调。返回 HTTP 状态码；<0 表示网络错误。
 * data==NULL 表示 GET；否则是 POST body（长度 data_len）。
 * resp/resp_cap 用于回收响应体；resp_len 返回实际长度（可为 NULL）。
 * 同一个 user 指针会在 cp_set_http 时登记，回调里原样带回。
 */
typedef int (*cp_http_fn)(void *user,
                          const char *url, const char *method,
                          const char *data, size_t data_len,
                          char *resp, size_t resp_cap, size_t *resp_len);

void cp_set_http(cp_http_fn fn, void *user);

/* ---------------------------------------------------- custom 适配器参数 */
/*
 * 通用兜底参数。字段模板支持占位符：
 *   {user} {pwd} {userip} {acip} {ssid}
 * ok/fail 是 strstr 关键字（空 = 不判）。
 * 若 ok/fail 都不命中，模块会请求 generate_204_url 判断是否已放行。
 */
typedef struct {
    const char *url;          /* 完整登录 URL，空 = 未配置 */
    const char *method;       /* "POST" / "GET"，默认 POST */
    const char *body;         /* 字段模板 */
    const char *ok;           /* 成功关键字 */
    const char *fail;         /* 失败关键字 */
    const char *probe_url;    /* generate_204 探针，空 = 用内置默认 */
} cp_custom_cfg_t;

void cp_set_custom(const cp_custom_cfg_t *cfg);

/* ------------------------------------------------------------- profile 管理 */
bool cp_select_profile(const char *id);            /* 未知 ID 返回 false */
const cp_profile_t *cp_current_profile(void);      /* 永远非空（默认第 0 条） */
const cp_profile_t *cp_find_profile(const char *id);
size_t cp_profile_count(void);
const cp_profile_t *cp_profile_at(size_t idx);

/* 运行时追加/覆盖一条 profile（按 id 去重）。数据会被深拷贝。 */
bool cp_register_profile(const cp_profile_t *p);

/* 替换整个内置表（调用方自管生命周期，须长期有效）。传 NULL/0 表示用默认内置表。 */
void cp_set_builtin_profiles(const cp_profile_t *table, size_t count);

/* ------------------------------------------------------------- 适配器管理 */
bool cp_register_adapter(const cp_adapter_t *a);   /* 同 family 幂等 */
const cp_adapter_t *cp_find_adapter(cp_family_t f);
size_t cp_adapter_count(void);
const cp_adapter_t *cp_adapter_at(size_t idx);

/* ------------------------------------------------------------------ 执行 */
/* 用当前 profile 登录。未注册适配器 / 未配置返回对应错误，绝不冒充成功。 */
cp_login_t cp_login(const cp_ctx_t *ctx, char *msg, size_t msg_len);

/* ---------------------------------------------------------------- 辅助名 */
const char *cp_family_name(cp_family_t f);
const char *cp_state_name(cp_state_t s);

/* 可选日志回调：默认静默。传 NULL 关闭。 */
void cp_set_log(void (*fn)(const char *msg));

#ifdef __cplusplus
}
#endif
#endif /* CAMPUS_PORTAL_H */
