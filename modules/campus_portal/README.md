# campus_portal — 校园网门户多学校框架（可复用模块）

把「学校 + 运营商」从硬编码的登录协议里抽出来，做成一个**零项目依赖**的小框架。
复制 `modules/campus_portal/` 到任何 ESP-IDF（甚至裸 C）工程即可用。

## 它解决什么 / 不解决什么

- **解决**：按 ID 选门户 profile；按「协议家族」查表分派；提供一个
  `custom` 通用兜底（URL + 字段模板 + 关键字判定），让"改几个字段名就能登录"的
  学校无需写适配器。
- **不解决**：具体协议怎么发（WLAN iframe、srun 加密、验证码识别）。那些由
  调用方注册 `cp_adapter_t` 实现。模块只提供框架，不假装能登录它不认识的系统。

## 依赖

- 仅 C 标准库（`stdio/stdlib/string/stdbool`）。
- HTTP 传输**不绑定** esp_http_client：通过 `cp_set_http()` 注入。单元测试里
  可以塞一个假实现，完全不需要联网。

## 最小用法

```c
#include "campus_portal.h"
#include "esp_http_client.h"          /* 用你自己的栈实现回调 */

/* 1) 实现传输回调（用 esp_http_client 或任意 HTTP 库） */
static int my_http(void *user, const char *url, const char *method,
                   const char *data, size_t dlen,
                   char *resp, size_t cap, size_t *rlen)
{
    /* ... esp_http_client_perform ... 返回状态码 */
}

/* 2) 注入 + 配置 custom */
void app_start(void)
{
    cp_set_http(my_http, NULL);

    cp_custom_cfg_t cfg = {
        .url    = "http://10.0.0.1:8080/eportal/portal/login",
        .method = "POST",
        .body   = "user_account={user}&user_password={pwd}"
                  "&wlan_user_ip={userip}&wlan_ac_ip={acip}",
        .ok     = "认证成功",
        .fail   = "密码错误",
    };
    cp_set_custom(&cfg);

    cp_select_profile("custom");

    cp_ctx_t ctx = {
        .user = "20230001", .password = "secret",
        .user_ip = "10.1.2.3", .ac_ip = "10.0.0.1", .ssid = "CAMPUS-WIFI",
    };
    char msg[160];
    cp_login_t r = cp_login(&ctx, msg, sizeof(msg));
    /* r == CP_LOGIN_OK ? ... : ... */
}
```

## 注册自己的协议适配器（比如 WLAN + 验证码）

```c
static cp_login_t my_wlan_login(const cp_profile_t *p, const cp_ctx_t *ctx,
                               char *msg, size_t msg_len)
{
    /* 你自己的 index.wlan / 验证码 / RSA 流程 */
}

static const cp_adapter_t wlan_adapter = {
    .family = CP_FAMILY_WLAN, .name = "wlan", .login = my_wlan_login,
};
cp_register_adapter(&wlan_adapter);      /* 幂等 */
```

注册后，把对应 profile 的 `state` 改成 `CP_STATE_READY`（或用
`cp_register_profile()` 追加一条同名 READY 覆盖，或 `cp_set_builtin_profiles()`
换整张表），`cp_login()` 才会真正调用它。

## 判定顺序（custom）

1. 响应命中 `fail` 关键字 → `CP_LOGIN_FAILED`
2. 响应命中 `ok` 关键字 → `CP_LOGIN_OK`
3. 都没命中 → 请求 `probe_url`（默认 generate_204），**204 = 已放行**

`{user}` / `{pwd}` 会自动 form-urlencode（`&` `=` `+` 空格 中文都安全）；
`{userip}` / `{acip}` / `{ssid}` 不编码。

## 接口一览

| 分类 | 函数 |
|---|---|
| 传输 | `cp_set_http` |
| profile | `cp_select_profile` / `cp_current_profile` / `cp_find_profile` / `cp_profile_count` / `cp_profile_at` / `cp_register_profile` / `cp_set_builtin_profiles` |
| 适配器 | `cp_register_adapter` / `cp_find_adapter` / `cp_adapter_count` / `cp_adapter_at` |
| custom | `cp_set_custom` |
| 执行 | `cp_login` |
| 辅助 | `cp_family_name` / `cp_state_name` / `cp_set_log` |

## 移植到非 ESP-IDF

直接把 `campus_portal.c` + `campus_portal_builtin.c` + `include/` 加进你的构建，
实现一个 `cp_http_fn` 即可，无其他依赖。

## 目录

```
campus_portal/
├── CMakeLists.txt              ESP-IDF 组件注册
├── include/campus_portal.h     唯一公共头
├── campus_portal.c             注册表 + 分派 + custom 适配器
├── campus_portal_builtin.c     内置 profile 表（可替换）
├── examples/basic/main.c       最小示例
└── README.md
```
