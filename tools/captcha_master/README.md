# captcha_master — 电脑端验证码母程序

一个**多引擎调度器**：按验证码类型分派到最合适的识别引擎，跑在电脑上，开箱即用。

> 先说清楚："识别任何验证码"字面做不到。行为验证码（reCAPTCHA、旋转、轨迹）
> 和点选类不是图像分类能解决的。本程序能覆盖的是**字符型**（数字/字母/混合，
> 任意字符集、位数、尺寸）＋**算术题**＋**滑块**，其余类型会明确返回"不支持"，
> 绝不瞎猜。

## 能力矩阵

| kind | 引擎 | 覆盖 | 实测 |
|---|---|---|---|
| `text` | ddddocr | 数字/字母/混合，任意位数与尺寸 | 2 种合成规格各 **400/400 = 100%** |
| `arith` | ddddocr + 表达式求值 | 算术题 `3+5=?` | `3+5=` → **8** ✓ |
| `slider` | OpenCV 模板匹配 | 滑块拼图，算缺口位移 x | 需背景图 + 滑块小图 |
| `click` / `behavior` | — | 点选文字 / 行为验证码 | 明确 **unsupported**（不猜） |

## 安装

```bash
pip install -r requirements.txt
```

## 用法

```bash
# 单张（默认 text）
python master.py solve a.png

# 算术题
python master.py solve a.png --kind arith

# 滑块：给背景大图 + 滑块小图
python master.py solve bg.png --kind slider --slider slider.png

# 批量识别目录 -> CSV
python master.py batch ./imgs --out pred.csv

# 自动打标：生成 file,code,sha1,ts，直接喂 tools/captcha_train/train.py
python master.py label ./data/captcha

# 用带 labels.csv 的目录评估准确率
python master.py selftest ./data/captcha
```

输出统一 JSON：

```json
{"file":"a.png","kind":"text","engine":"ddddocr","ok":true,
 "answer":"0115","confidence":0.9,"note":""}
```

## 和训练管线的关系

`label` 命令产出的 `labels.csv` 格式与 `tools/captcha_train` 完全一致，
所以母程序可以当**自动标注器**：先批量采图 → 母程序打标 → 训练小模型 → 量化上板。
板子端小模型负责线上低延迟，电脑端母模型负责采样本时的高覆盖标注。

## 实测记录（合成数据）

| 数据 | 规格 | 整码 | 单字 |
|---|---|---|---|
| selftest | 4 位 0-8，红字 62×25 | 400/400 100% | 1600/1600 100% |
| selftest6 | 4 位 0-9，黑字 60×24 | 400/400 100% | 1600/1600 100% |

注意：以上是**合成数据**结果，用于证明程序可用；真实门户验证码通常带干扰线/噪声，
准确率会下降，届时可用 `label` 自动标注真图再训练专用小模型。

## 边界

- `click` / `behavior`：只有明确失败返回，需要专门方案（点选定位模型、轨迹模拟）。
- `slider`：模板匹配对纯色缺口有效；带阴影/半透明干扰的滑块需要更强方法。
- ddddocr 不返回置信度，`text` 的 `confidence` 是经验值（识别出即 0.90），
  不要把它当严格的概率用。
