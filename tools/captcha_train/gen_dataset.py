#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_dataset —— 验证码合成训练集生成器（可复用、参数化）

为什么需要它：真实采集慢且需要板子在线。先用合成数据把「训练→量化」链路和
基础精度跑起来；等有真机样本，再用 tools/captcha_master 的 label 命令自动标注真图，
和合成数据混着训（合成打底、真图校正）。

生成的数据格式与 tools/captcha_train/train.py 完全一致：
    <out>/labels.csv     file,code,sha1,ts
    <out>/samples/*.png

用法示例：
    # 太原理工/联通规格：4 位 0-8、红字白底 62x25、2 万张
    python gen_dataset.py --chars 012345678 --digits 4 --size 62x25 --ink red -n 20000

    # 另一规格：6 位 0-9、黑字 60x24
    python gen_dataset.py --chars 0123456789 --digits 6 --size 60x24 --ink dark -n 20000

    # 加干扰线和噪点（更接近真实门户）
    python gen_dataset.py ... --lines 2 --noise 40

设计要点：
- **多字体**：从系统字体里挑几款数字清晰的，逐字随机，逼迫模型学形状而非记忆像素。
- **逐字抖动**：字体大小/基线/水平位置都抖一点，模拟门户的轻微错位。
- **颜色抖动**：红字不是纯红，黑字不是纯黑，提升对压缩/色偏的鲁棒性。
- **可选干扰**：随机噪点、随机细线，模拟真实验证码的干扰。
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import os
import random

from PIL import Image, ImageDraw, ImageFont

# Windows 常见字体（存在就用）
FONT_CANDIDATES = [
    r"C:\Windows\Fonts\arial.ttf",
    r"C:\Windows\Fonts\arialbd.ttf",
    r"C:\Windows\Fonts\tahoma.ttf",
    r"C:\Windows\Fonts\verdanab.ttf",
    r"C:\Windows\Fonts\consolab.ttf",
    r"C:\Windows\Fonts\trebucbd.ttf",
    r"C:\Windows\Fonts\segoeuib.ttf",
]


def pick_fonts():
    fonts = [p for p in FONT_CANDIDATES if os.path.exists(p)]
    if not fonts:
        raise SystemExit("没找到可用字体，请检查 C:\\Windows\\Fonts")
    return fonts


def main():
    ap = argparse.ArgumentParser(description="验证码合成训练集生成器")
    ap.add_argument("--chars", default="012345678", help="字符集，如 0123456789")
    ap.add_argument("--digits", type=int, default=4, help="位数")
    ap.add_argument("--size", default="62x25", help="宽x高，如 62x25")
    ap.add_argument("--ink", choices=["red", "dark"], default="red",
                    help="red=红字白底；dark=黑字白底")
    ap.add_argument("-n", "--num", type=int, default=5000, help="生成张数")
    ap.add_argument("--out", default="data/captcha", help="输出目录")
    ap.add_argument("--lines", type=int, default=0, help="每张随机画几条干扰细线")
    ap.add_argument("--noise", type=int, default=0, help="每张随机撒几个噪点")
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    try:
        ws, hs = args.size.lower().split("x")
        W, H = int(ws), int(hs)
    except ValueError:
        raise SystemExit("--size 要写成 宽x高，例如 62x25")

    fonts = pick_fonts()
    rnd = random.Random(args.seed)

    samples = os.path.join(args.out, "samples")
    os.makedirs(samples, exist_ok=True)
    labels = os.path.join(args.out, "labels.csv")

    base_size = max(10, int(H * 0.78))          # 字号随高度自适应
    cell = W / args.digits

    rows = []
    for i in range(args.num):
        code = "".join(rnd.choice(args.chars) for _ in range(args.digits))
        img = Image.new("RGB", (W, H), "white")
        d = ImageDraw.Draw(img)

        for k, ch in enumerate(code):
            fsize = base_size + rnd.randint(-2, 2)
            font = ImageFont.truetype(rnd.choice(fonts), max(8, fsize))
            # 水平：单元格内抖一点；竖直：基线抖一点
            x = int(k * cell + rnd.uniform(-0.08, 0.08) * cell)
            y = int(rnd.uniform(-0.06, 0.08) * H)
            if args.ink == "red":
                color = (rnd.randint(180, 240), rnd.randint(0, 60), rnd.randint(0, 60))
            else:
                g = rnd.randint(0, 55)
                color = (g, g, g)
            d.text((x, y), ch, fill=color, font=font)

        # 干扰线
        for _ in range(args.lines):
            x1, y1 = rnd.randint(0, W - 1), rnd.randint(0, H - 1)
            x2, y2 = rnd.randint(0, W - 1), rnd.randint(0, H - 1)
            c = (rnd.randint(120, 220), rnd.randint(120, 220), rnd.randint(120, 220))
            d.line((x1, y1, x2, y2), fill=c, width=1)

        # 噪点
        for _ in range(args.noise):
            x, y = rnd.randint(0, W - 1), rnd.randint(0, H - 1)
            g = rnd.randint(90, 230)
            d.point((x, y), fill=(g, g, g))

        fn = f"{i:06d}.png"
        path = os.path.join(samples, fn)
        img.save(path)
        with open(path, "rb") as f:
            sha = hashlib.sha1(f.read()).hexdigest()
        rows.append((fn, code, sha, 0))

        if (i + 1) % 2000 == 0:
            print(f"  {i + 1}/{args.num}")

    with open(labels, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["file", "code", "sha1", "ts"])
        w.writerows(rows)

    print(f"完成：{args.num} 张 -> {args.out}")
    print(f"  labels: {labels}")
    print(f"  规格: {args.chars} / {args.digits} 位 / {W}x{H} / {args.ink}"
          f" / 干扰线 {args.lines} / 噪点 {args.noise}")
    print(f"  字体: {len(fonts)} 款")


if __name__ == "__main__":
    main()
