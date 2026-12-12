#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dump_bin —— 把验证码样本导出成 test/host_main.c 能读的裸数据

host_main.c 需要两个输入：
    <samples>.bin  每条 = H*W*3 字节 RGB（行优先）
    <expected>.txt 每行一个正确字符串（与 .bin 顺序一一对应）

此前仓库缺这个脚本，test/host_main.c 实际无法运行。现在补上：

    # 用训练集导出前 200 条
    python tools/captcha_train/dump_bin.py --data data/captcha -n 200 -o test_samples

    # 编译并运行主机端交叉验证
    gcc test/host_main.c components/captcha/captcha_infer.c \
        -Icomponents/captcha -O2 -o host_test
    ./host_test test_samples.bin test_samples.txt

注意：captcha_infer.c 的模型来源由你的工程配置决定（model_q 分区或 CM_* 头），
主机端运行时需要能加载到同一份权重，否则结果不可比。
"""
from __future__ import annotations

import argparse
import csv
import os
import sys

from PIL import Image


def main():
    ap = argparse.ArgumentParser(description="导出 host_main.c 用的样本裸数据")
    ap.add_argument("--data", default="data/captcha", help="含 labels.csv 与 samples/")
    ap.add_argument("-n", "--num", type=int, default=200, help="导出条数")
    ap.add_argument("--size", default="62x25", help="宽x高，须与固件一致")
    ap.add_argument("-o", "--out", default="test_samples", help="输出前缀")
    args = ap.parse_args()

    try:
        ws, hs = args.size.lower().split("x")
        W, H = int(ws), int(hs)
    except ValueError:
        raise SystemExit("--size 要写成 宽x高，例如 62x25")

    labels = os.path.join(args.data, "labels.csv")
    if not os.path.exists(labels):
        raise SystemExit(f"找不到 {labels}（用 tools/captcha_train/gen_dataset.py 生成或 harvest.py 采集）")

    rows = []
    with open(labels, encoding="utf-8") as f:
        for r in csv.DictReader(f):
            rows.append(r)

    want = H * W * 3
    got = 0
    skipped = 0
    with open(args.out + ".bin", "wb") as fb, \
         open(args.out + ".txt", "w", encoding="utf-8", newline="\n") as ft:
        for r in rows:
            if got >= args.num:
                break
            p = os.path.join(args.data, "samples", r["file"])
            if not os.path.exists(p):
                skipped += 1
                continue
            im = Image.open(p).convert("RGB")
            if im.size != (W, H):
                skipped += 1
                continue
            raw = im.tobytes()
            if len(raw) != want:
                skipped += 1
                continue
            fb.write(raw)
            ft.write(r["code"].strip() + "\n")
            got += 1

    print(f"导出 {got} 条 -> {args.out}.bin / {args.out}.txt（跳过 {skipped}）")
    if got == 0:
        sys.exit(1)


if __name__ == "__main__":
    main()