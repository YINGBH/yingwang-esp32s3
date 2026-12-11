/*
 * campus_portal_captcha —— 实现（零项目依赖，只用 C 标准库）
 */
#include "campus_portal_captcha.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------- 内置规格表（默认值） */
static const cp_captcha_spec_t s_builtin_specs[] = {
    {
        .id = "tyut_62x25_4d_09",
        .kind = CP_CAPTCHA_IMAGE_TEXT,
        .digits = 4, .width = 62, .height = 25,
        .charset = "012345678", .ink = "red", .model_id = 0,
        .note = "太原理工/联通：4 位 0-8，红字白底 62x25",
    },
    {
        .id = "generic_60x24_6d_09",
        .kind = CP_CAPTCHA_IMAGE_TEXT,
        .digits = 6, .width = 60, .height = 24,
        .charset = "0123456789", .ink = "dark", .model_id = 1,
        .note = "通用示例：6 位 0-9，黑字白底 60x24（多模型索引 1）",
    },
    {
        .id = "slider_demo",
        .kind = CP_CAPTCHA_SLIDER,
        .digits = 0, .width = 0, .height = 0,
        .charset = NULL, .ink = NULL, .model_id = 0,
        .note = "滑块拼图：需注册 CP_CAPTCHA_SLIDER 的 solver（算缺口位移）",
    },
    {
        .id = "arith_demo",
        .kind = CP_CAPTCHA_ARITHMETIC,
        .digits = 0, .width = 0, .height = 0,
        .charset = NULL, .ink = NULL, .model_id = 0,
        .note = "算术题：需注册 CP_CAPTCHA_ARITHMETIC 的 solver（算表达式结果）",
    },
};
static const size_t s_builtin_n =
    sizeof(s_builtin_specs) / sizeof(s_builtin_specs[0]);

/* ------------------------------------------------------------------- 状态 */
#define CC_MAX_OWNED  24
#define CC_MAX_SOLVERS 8

static const cp_captcha_spec_t *s_table = s_builtin_specs;
static size_t s_table_n = 0;              /* 0 = 未初始化，首用补 default */

static cp_captcha_spec_t s_owned[CC_MAX_OWNED];
static char *s_owned_str[CC_MAX_OWNED * 4];   /* id/charset/ink/note */
static size_t s_owned_n = 0;

static char s_cur_id[64];

static struct { cp_captcha_kind_t kind; cp_captcha_solve_fn fn; } s_solvers[CC_MAX_SOLVERS];
static size_t s_solver_n = 0;

static void (*s_log)(const char *msg) = NULL;

void cp_captcha_set_log(void (*fn)(const char *msg)) { s_log = fn; }
static void cclog(const char *m) { if (s_log) s_log(m); }

/* ------------------------------------------------------------------ 工具 */
static char *cc_strdup(const char *s)
{
    if (s == NULL) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *) malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void ensure_init(void)
{
    if (s_table_n == 0 && s_table != NULL) {
        s_table_n = s_builtin_n;
    }
}

/* --------------------------------------------------------------- 名称 */
const char *cp_captcha_kind_name(cp_captcha_kind_t k)
{
    switch (k) {
        case CP_CAPTCHA_IMAGE_TEXT:  return "image-text";
        case CP_CAPTCHA_SLIDER:      return "slider";
        case CP_CAPTCHA_CLICK_TEXT:  return "click-text";
        case CP_CAPTCHA_ARITHMETIC:  return "arithmetic";
        default:                     return "unknown";
    }
}

/* --------------------------------------------------------------- solver */
bool cp_captcha_register_solver(cp_captcha_kind_t kind, cp_captcha_solve_fn fn)
{
    if (kind == CP_CAPTCHA_UNKNOWN || kind == CP_CAPTCHA_NONE || fn == NULL) {
        return false;
    }
    for (size_t i = 0; i < s_solver_n; i++) {
        if (s_solvers[i].kind == kind) {
            s_solvers[i].fn = fn;      /* 覆盖：允许后注册的替换 */
            return true;
        }
    }
    if (s_solver_n >= CC_MAX_SOLVERS) {
        cclog("solver 表已满");
        return false;
    }
    s_solvers[s_solver_n].kind = kind;
    s_solvers[s_solver_n].fn = fn;
    s_solver_n++;
    return true;
}

cp_captcha_solve_fn cp_captcha_find_solver(cp_captcha_kind_t kind)
{
    for (size_t i = 0; i < s_solver_n; i++) {
        if (s_solvers[i].kind == kind) return s_solvers[i].fn;
    }
    return NULL;
}

size_t cp_captcha_solver_count(void) { return s_solver_n; }

/* --------------------------------------------------------------- 规格表 */
void cp_captcha_set_builtin_specs(const cp_captcha_spec_t *table, size_t count)
{
    if (table == NULL || count == 0) {
        s_table = s_builtin_specs;
        s_table_n = s_builtin_n;
    } else {
        s_table = table;
        s_table_n = count;
    }
}

size_t cp_captcha_spec_count(void)
{
    ensure_init();
    return s_table_n + s_owned_n;
}

const cp_captcha_spec_t *cp_captcha_spec_at(size_t idx)
{
    ensure_init();
    if (idx < s_table_n) return &s_table[idx];
    idx -= s_table_n;
    if (idx < s_owned_n) return &s_owned[idx];
    return NULL;
}

const cp_captcha_spec_t *cp_captcha_find_spec(const char *id)
{
    ensure_init();
    if (id == NULL || id[0] == '\0') return NULL;
    for (size_t i = 0; i < s_table_n; i++) {
        if (s_table[i].id && strcmp(s_table[i].id, id) == 0) return &s_table[i];
    }
    for (size_t i = 0; i < s_owned_n; i++) {
        if (s_owned[i].id && strcmp(s_owned[i].id, id) == 0) return &s_owned[i];
    }
    return NULL;
}

bool cp_captcha_register_spec(const cp_captcha_spec_t *spec)
{
    ensure_init();
    if (spec == NULL || spec->id == NULL || spec->id[0] == '\0') return false;
    if (cp_captcha_find_spec(spec->id) != NULL) {
        cclog("spec id 已存在，忽略重复登记");
        return false;
    }
    if (s_owned_n >= CC_MAX_OWNED) { cclog("spec 表已满"); return false; }

    cp_captcha_spec_t *dst = &s_owned[s_owned_n];
    char **sp = &s_owned_str[s_owned_n * 4];
    dst->id      = sp[0] = cc_strdup(spec->id);
    dst->charset = sp[1] = cc_strdup(spec->charset);
    dst->ink     = sp[2] = cc_strdup(spec->ink);
    dst->note    = sp[3] = cc_strdup(spec->note);
    dst->kind = spec->kind;
    dst->digits = spec->digits;
    dst->width = spec->width;
    dst->height = spec->height;
    dst->model_id = spec->model_id;

    if (dst->id == NULL) return false;
    s_owned_n++;
    if (s_cur_id[0] == '\0') snprintf(s_cur_id, sizeof(s_cur_id), "%s", dst->id);
    return true;
}

bool cp_captcha_select_spec(const char *id)
{
    const cp_captcha_spec_t *s = cp_captcha_find_spec(id);
    if (s == NULL) { cclog("未知 spec ID"); return false; }
    snprintf(s_cur_id, sizeof(s_cur_id), "%s", s->id);
    return true;
}

const cp_captcha_spec_t *cp_captcha_current_spec(void)
{
    ensure_init();
    if (s_cur_id[0] != '\0') {
        const cp_captcha_spec_t *s = cp_captcha_find_spec(s_cur_id);
        if (s) return s;
    }
    return cp_captcha_spec_at(0);
}

/* --------------------------------------------------------------- 执行 */
cp_captcha_result_t cp_captcha_solve_current(const uint8_t *img, size_t img_len,
                                             char *answer, size_t ans_cap,
                                             float *conf, size_t conf_cap,
                                             float conf_min)
{
    ensure_init();
    const cp_captcha_spec_t *spec = cp_captcha_current_spec();
    if (spec == NULL) return CP_CAPTCHA_RESULT_NO_SPEC;
    if (answer && ans_cap) answer[0] = '\0';

    cp_captcha_solve_fn fn = cp_captcha_find_solver(spec->kind);
    if (fn == NULL) {
        cclog("该验证码类型没有注册 solver");
        return CP_CAPTCHA_RESULT_UNSUPPORTED;
    }

    if (!fn(spec, img, img_len, answer, ans_cap, conf, conf_cap)) {
        return CP_CAPTCHA_RESULT_FAIL;
    }

    /* 置信度校验：只对 IMAGE_TEXT 有意义（逐位 softmax 概率） */
    if (conf_min > 0.0f && conf != NULL && spec->kind == CP_CAPTCHA_IMAGE_TEXT
        && spec->digits > 0) {
        for (uint8_t i = 0; i < spec->digits && (size_t) i < conf_cap; i++) {
            if (conf[i] < conf_min) return CP_CAPTCHA_RESULT_LOW_CONF;
        }
    }
    return CP_CAPTCHA_RESULT_OK;
}
