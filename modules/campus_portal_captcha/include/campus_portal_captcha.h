/*
 * campus_portal_captcha —— 多类型验证码识别框架（可复用、零项目依赖）
 *
 * 解决的问题：不同学校 / 不同门户的验证码"类型"不一样——
 *   - 图片文字型：只是字符集、位数（3/4/5/6）、尺寸、颜色不同；
 *   - 题型型：滑块拼图、点选文字、算术题，识别原理和图片分类完全不是一回事。
 *
 * 本模块只做「框架」：
 *   1. 用 cp_captcha_spec_t 描述一种验证码（可注册多条，按 ID 选择）；
 *   2. 用 cp_captcha_register_solver() 把「某一种 kind 的识别实现」挂进来；
 *   3. cp_captcha_solve_current() 按当前 spec 的 kind 查表分派。
 *
 * 它**不内置任何识别算法/权重**：图片文字型可以是同一个 CNN、换字符集/位数/尺寸；
 * 滑块/点选/算术需要各自完全不同的 solver。算法与权重由调用方提供，
 * 这样模块能复用、也不会把大模型塞进别人的固件。
 */
#ifndef CAMPUS_PORTAL_CAPTCHA_H
#define CAMPUS_PORTAL_CAPTCHA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CP_CAPTCHA_NONE = 0,
    CP_CAPTCHA_IMAGE_TEXT,   /* 图片文字：单字分类，支持任意位数/字符集/尺寸/颜色 */
    CP_CAPTCHA_SLIDER,       /* 滑块拼图：算缺口位移 */
    CP_CAPTCHA_CLICK_TEXT,   /* 点选文字：给出点击坐标序列 */
    CP_CAPTCHA_ARITHMETIC,   /* 算术题：算出表达式结果 */
    CP_CAPTCHA_UNKNOWN
} cp_captcha_kind_t;

typedef enum {
    CP_CAPTCHA_RESULT_OK = 0,
    CP_CAPTCHA_RESULT_LOW_CONF,     /* 识别出来了但置信度不够，建议换图 */
    CP_CAPTCHA_RESULT_UNSUPPORTED,  /* 该 kind 没注册 solver */
    CP_CAPTCHA_RESULT_NO_SPEC,      /* 没有当前 spec */
    CP_CAPTCHA_RESULT_FAIL
} cp_captcha_result_t;

/* ------------------------------------------------------------- 验证码规格 */
typedef struct {
    const char *id;          /* 规格 ID，如 "tyut_62x25_4d_09" */
    cp_captcha_kind_t kind;
    uint8_t  digits;         /* IMAGE_TEXT 的位数 */
    uint16_t width;
    uint16_t height;
    const char *charset;     /* IMAGE_TEXT 的字符集，如 "0123456789" */
    const char *ink;         /* IMAGE_TEXT 取色方式："red" / "dark" / "any" */
    int      model_id;       /* 多模型并存：同 kind 下不同权重的索引，由 solver 解释 */
    const char *note;
} cp_captcha_spec_t;

/* ----------------------------------------------------------------- solver */
/*
 * 识别实现。img 是解码后的像素缓冲（约定 RGB888、行优先），img_len 为字节数。
 * 成功时把答案写入 answer（IMAGE_TEXT 是整串；SLIDER 可写位移；CLICK_TEXT 写
 * "x1,y1;x2,y2"），并回填每位置信度（可只填前 digits 个）。
 * 返回 false = 无结果。
 */
typedef bool (*cp_captcha_solve_fn)(const cp_captcha_spec_t *spec,
                                    const uint8_t *img, size_t img_len,
                                    char *answer, size_t ans_cap,
                                    float *conf, size_t conf_cap);

/* solver 注册 / 查找（同 kind 幂等） */
bool cp_captcha_register_solver(cp_captcha_kind_t kind, cp_captcha_solve_fn fn);
cp_captcha_solve_fn cp_captcha_find_solver(cp_captcha_kind_t kind);
size_t cp_captcha_solver_count(void);

/* ------------------------------------------------------------ 规格注册表 */
bool cp_captcha_register_spec(const cp_captcha_spec_t *spec);   /* 深拷贝，按 id 去重 */
bool cp_captcha_select_spec(const char *id);
const cp_captcha_spec_t *cp_captcha_current_spec(void);         /* 永远非空（默认第 0 条） */
const cp_captcha_spec_t *cp_captcha_find_spec(const char *id);
size_t cp_captcha_spec_count(void);
const cp_captcha_spec_t *cp_captcha_spec_at(size_t idx);

/* 用内置表整体替换（传 NULL/0 恢复默认内置表） */
void cp_captcha_set_builtin_specs(const cp_captcha_spec_t *table, size_t count);

/* ---------------------------------------------------------------- 执行 */
/* 按当前 spec 的 kind 分派到 solver。conf_min <= 0 表示不校验置信度。 */
cp_captcha_result_t cp_captcha_solve_current(const uint8_t *img, size_t img_len,
                                             char *answer, size_t ans_cap,
                                             float *conf, size_t conf_cap,
                                             float conf_min);

const char *cp_captcha_kind_name(cp_captcha_kind_t k);

/* 可选日志回调（默认静默） */
void cp_captcha_set_log(void (*fn)(const char *msg));

#ifdef __cplusplus
}
#endif
#endif /* CAMPUS_PORTAL_CAPTCHA_H */
