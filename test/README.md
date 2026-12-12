# 主机端交叉验证

`host_main.c` 用 PC 的 gcc 编译，喂入同一份权重与一批样本，检查 C 端推理结果
是否与训练侧一致（不需要 ESP32 硬件）。

## 1. 生成输入

`host_main.c` 需要 `<samples>.bin` 与 `<expected>.txt`，由 `dump_bin.py` 生成：

```bash
# 用训练集导 200 条（尺寸必须与固件一致，默认 62x25）
python tools/captcha_train/dump_bin.py --data data/captcha -n 200 -o test_samples
```

## 2. 编译

```bash
gcc host_main.c ../components/captcha/captcha_infer.c \
    -I../components/captcha -O2 -o host_test
```

（在 `test/` 目录执行；Windows 下可用 MinGW 或 WSL 的 gcc。）

## 3. 运行

```bash
./host_test test_samples.bin test_samples.txt
```

输出形如：

```
共 200 条，正确 198 条，准确率 99.00%
```

## 前提

- `captcha_infer.c` 的权重来源由工程配置决定（`model_q` 分区或 `CM_*` 头），
  主机端必须能加载**同一份**权重，否则结果不可比。
- 样本尺寸必须与 `CAPTCHA_IMG_W/H` 一致，`dump_bin.py` 会跳过尺寸不符的图。

## 现状说明

本仓库只提供上述脚本与测试程序；**没有内置样本与已编译二进制**（体积与隐私原因）。
需要自己用 `gen_dataset.py` 生成合成集，或 `harvest.py` 采集真机样本。