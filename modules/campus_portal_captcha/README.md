# campus_portal_captcha — 多类型验证码识别框架（可复用模块）

不同学校 / 门户的验证码「类型」不一样，本模块把**类型定义**和**识别实现**解耦：

- 图片文字型：只是字符集、位数（3/4/5/6…）、尺寸、颜色不同 —— 同一套 CNN 就够；
- 题型型：滑块拼图、点选文字、算术题 —— 识别原理完全不同，各写各的 solver。

## 它做什么 / 不做什么

- **做**：验证码规格（spec）注册表 + solver 注册表 + 按 `kind` 查表分派。
- **不做**：不内置任何识别算法和权重。图片文字型的 CNN、滑块的模板匹配都由
  调用方通过 `cp_captcha_register_solver()` 挂进来。所以模块零依赖、可复用，
  也不会把大模型塞进别人的固件。

## 用法

```c
#include "campus_portal_captcha.h"

/* 1) 你的图片文字 CNN solver（字符集/位数/尺寸都从 spec 读，所以一套代码通吃） */
static bool my_cnn_solver(const cp_captcha_spec_t *spec, const uint8_t *img,
                          size_t img_len, char *ans, size_t cap,
                          float *conf, size_t ccap)
{
    /* 用 spec->width/height/charset/digits/model_id 选模型 + 推理 */
    return true;
}

/* 2) 注册 + 选择规格 */
cp_captcha_register_solver(CP_CAPTCHA_IMAGE_TEXT, my_cnn_solver);
cp_captcha_select_spec("generic_60x24_6d_09");

/* 3) 统一入口：按当前 spec 的 kind 分派 */
char ans[32]; float conf[8];
cp_captcha_result_t r = cp_captcha_solve_current(img, img_len,
                                                 ans, sizeof(ans), conf, 8, 0.90f);
if (r == CP_CAPTCHA_RESULT_LOW_CONF) { /* 换一张图 */ }
```

## 多套模型并存

`spec->model_id` 是给 solver 看的「权重索引」。例如同一个 IMAGE_TEXT solver 里：

```c
switch (spec->model_id) {
    case 0: use_model(tyut_62x25_4d);   break;   /* 4 位 0-8 */
    case 1: use_model(generic_60x24_6d);break;   /* 6 位 0-9 */
}
```

权重怎么放（多个 storage 分区 / 一个包里放多个 / 按需烧一个）由你的工程决定，
模块不限制。

## 内置规格（默认，可整体替换）

| id | kind | 说明 |
|---|---|---|
| `tyut_62x25_4d_09` | image-text | 4 位 0-8，红字白底 62×25 |
| `generic_60x24_6d_09` | image-text | 6 位 0-9，黑字白底 60×24 |
| `slider_demo` | slider | 滑块（需你注册 SLIDER solver） |
| `arith_demo` | arithmetic | 算术题（需你注册 ARITHMETIC solver） |

用 `cp_captcha_set_builtin_specs()` 可整体换成你自己的表；
`cp_captcha_register_spec()` 可运行时追加（按 id 去重）。

## 训练侧配合（tools/captcha_train）

`train.py` 现在支持任意位数：

```bash
python train.py --chars 0123456789 --digits 6 --size 60x24 --ink dark
python quantize_model.py
```

`meta.json` 会带上 `digits / shape / charset`，量化产物与固件侧规格对上即可。

## 目录

```
campus_portal_captcha/
├── CMakeLists.txt
├── include/campus_portal_captcha.h
├── campus_portal_captcha.c
├── examples/basic/main.c     假 solver 演示 4 种类型分派
└── README.md
```
