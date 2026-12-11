# 训练数据集

## tyut_4d_09_62x25_12000.zip

12000 张合成训练集：4 位、字符集 `0-8`、红字白底、62×25、1 条干扰线 + 20 噪点、7 款字体。

解压后结构（与 `train.py` 期望一致）：

```
data/captcha/
├── labels.csv        file,code,sha1,ts
└── samples/          000000.png ... 011999.png
```

解压：

```bash
unzip tyut_4d_09_62x25_12000.zip -d data/captcha
```

训练：

```bash
python tools/captcha_train/train.py --data data/captcha \
    --chars 012345678 --digits 4 --size 62x25 --ink red --epochs 12
python tools/captcha_train/quantize_model.py
```

## 复现 / 换规格

数据完全可由生成器复现（固定 `--seed`）：

```bash
python tools/captcha_train/gen_dataset.py \
    --chars 012345678 --digits 4 --size 62x25 --ink red \
    -n 12000 --lines 1 --noise 20 --seed 1 --out data/captcha
```

换学校/规格就改 `--chars/--digits/--size/--ink`。

## 训练产物

`../example_out/tyut_4d_09_62x25/` 是用本数据集训练的结果，供参考/复现：

| 文件 | 说明 |
|---|---|
| `weights.npz` | float32 权重（可再量化） |
| `model_q.bin` | int16 量化模型包，383,120 字节，烧 `0xC10000` |
| `meta.json` | charset=012345678, ncls=9, digits=4, shape=[25,62] |

> 该数据集为**合成数据**。真实门户字体/干扰不同，用前请按
> `docs/验证码数据扩充.md` 的做法：合成打底 + 真图（`tools/captcha_master label`
> 自动打标）混训，并用真图黄金集验收。
