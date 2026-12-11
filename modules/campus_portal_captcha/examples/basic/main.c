/*
 * campus_portal_captcha 示例：假 solver 验证「多类型按 kind 分派」。
 * 主机编译：
 *   gcc -I../../include ../../campus_portal_captcha.c main.c -o cc_demo
 */
#include "campus_portal_captcha.h"
#include <stdio.h>
#include <string.h>

static bool fake_img_solver(const cp_captcha_spec_t *spec, const uint8_t *img,
                            size_t img_len, char *ans, size_t cap,
                            float *conf, size_t ccap)
{
    (void) img; (void) img_len;
    size_t n = spec->digits;
    if (n + 1 > cap) n = cap ? cap - 1 : 0;
    char c = (spec->charset && spec->charset[0]) ? spec->charset[0] : '0';
    for (size_t i = 0; i < n; i++) ans[i] = c;
    if (cap) ans[n] = '\0';
    for (size_t i = 0; i < spec->digits && i < ccap; i++) conf[i] = 0.98f;
    return true;
}

static bool fake_slider_solver(const cp_captcha_spec_t *spec, const uint8_t *img,
                               size_t img_len, char *ans, size_t cap,
                               float *conf, size_t ccap)
{
    (void) spec; (void) img; (void) img_len;
    if (cap) snprintf(ans, cap, "137");     /* 缺口位移 */
    if (ccap) conf[0] = 0.92f;
    return true;
}

static void log_cb(const char *m) { printf("[log] %s\n", m); }

int main(void)
{
    cp_captcha_set_log(log_cb);
    cp_captcha_register_solver(CP_CAPTCHA_IMAGE_TEXT, fake_img_solver);
    cp_captcha_register_solver(CP_CAPTCHA_SLIDER, fake_slider_solver);

    printf("specs=%zu solvers=%zu\n", cp_captcha_spec_count(), cp_captcha_solver_count());
    for (size_t i = 0; i < cp_captcha_spec_count(); i++) {
        const cp_captcha_spec_t *s = cp_captcha_spec_at(i);
        printf("  %-20s %-12s digits=%u %ux%u\n", s->id,
               cp_captcha_kind_name(s->kind), s->digits, s->width, s->height);
    }

    const char *tests[] = {
        "tyut_62x25_4d_09", "generic_60x24_6d_09", "slider_demo", "arith_demo",
    };
    uint8_t fake_img[16] = {0};
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!cp_captcha_select_spec(tests[i])) { printf("%s: select fail\n", tests[i]); continue; }
        char ans[64] = {0};
        float conf[8] = {0};
        cp_captcha_result_t r = cp_captcha_solve_current(fake_img, sizeof(fake_img),
                                                         ans, sizeof(ans), conf, 8, 0.90f);
        printf("%-20s -> result=%d ans=%s\n", tests[i], (int) r, ans);
    }
    return 0;
}
