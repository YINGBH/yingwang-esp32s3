/*
 * campus_portal 最小示例：不联网、不需要硬件，用假 HTTP 跑通框架逻辑。
 * 主机编译：  gcc -I../../include ../../campus_portal.c ../../campus_portal_builtin.c main.c -o demo
 */
#include "campus_portal.h"
#include <stdio.h>
#include <string.h>

/* 假 HTTP：任何 POST 返回 "认证成功"，任何 GET（探针）返回 204 */
static int fake_http(void *u, const char *url, const char *method,
                     const char *data, size_t dlen,
                     char *resp, size_t cap, size_t *rlen)
{
    (void) u; (void) url; (void) data; (void) dlen;
    if (method && strcmp(method, "GET") == 0) {
        if (resp && cap) resp[0] = '\0';
        if (rlen) *rlen = 0;
        return 204;
    }
    if (resp && cap) {
        snprintf(resp, cap, "认证成功");
        if (rlen) *rlen = strlen(resp);
    }
    return 200;
}

int main(void)
{
    cp_set_http(fake_http, NULL);

    cp_custom_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url    = "http://demo.portal/login";
    cfg.method = "POST";
    cfg.body   = "userName={user}&passwd={pwd}&wlanAcIp={acip}&wlanUserIp={userip}";
    cfg.ok     = "认证成功";
    cfg.fail   = "密码错误";
    cp_set_custom(&cfg);

    if (!cp_select_profile("custom")) {
        printf("选择 profile 失败\n");
        return 2;
    }

    cp_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.user     = "20230001";
    ctx.password = "p@ss&word=1";     /* 故意带特殊字符，验证 urlencode */
    ctx.user_ip  = "10.1.2.3";
    ctx.ac_ip    = "10.0.0.1";
    ctx.ssid     = "CAMPUS-WIFI";

    char msg[160] = {0};
    cp_login_t r = cp_login(&ctx, msg, sizeof(msg));
    printf("login=%d (%s)\n", (int) r, msg);

    printf("profiles=%zu adapters=%zu\n", cp_profile_count(), cp_adapter_count());
    for (size_t i = 0; i < cp_profile_count(); i++) {
        const cp_profile_t *p = cp_profile_at(i);
        printf("  %-14s %-10s %-10s %s\n", p->id, cp_state_name(p->state),
               cp_family_name(p->family), p->name ? p->name : "");
    }
    return r == CP_LOGIN_OK ? 0 : 1;
}
