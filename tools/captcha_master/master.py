#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
captcha_master —— 跑在电脑上的验证码「母程序」

思路：没有一个模型能字面意义上"识别任何验证码"。本程序做成**多引擎调度器**，
按验证码类型分派到最合适的引擎，并明确报告"不支持"的题型（绝不瞎猜）：

    kind       引擎                          覆盖
    text       ddddocr（通用字符识别）        数字/字母/混合，任意位数/尺寸  ← 最广
    arith      ddddocr + 表达式求值           算术题 "3+5=?"
    slider     OpenCV 模板匹配                滑块拼图，算缺口位移
    click      需扩展（OCR 定位 + 坐标）        点选文字，默认明确不支持
    （无）      行为验证码 / reCAPTCHA         明确 unsupported

用法：
    python master.py solve a.png                 # 自动（默认 text）
    python master.py solve a.png --kind arith
    python master.py solve bg.png --kind slider --slider slider.png
    python master.py batch ./imgs --out pred.csv
    python master.py label ./imgs --out labels.csv   # 自动打标，喂给 train.py

依赖：pip install -r requirements.txt
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import re
import sys
import time

# ---------------------------------------------------------------- 引擎：文字
_OCR = None

def _ocr():
    global _OCR
    if _OCR is None:
        import ddddocr  # 延迟导入，避免没装时 --help 都跑不了
        _OCR = ddddocr.DdddOcr(show_ad=False)
    return _OCR


def engine_text(img_bytes: bytes):
    """通用字符验证码。返回 (answer, confidence)；答不出返回 ("", 0.0)"""
    try:
        r = _ocr().classification(img_bytes)
    except Exception as e:  # noqa: BLE001
        return "", 0.0, f"ddddocr error: {e}"
    r = (r or "").strip()
    # ddddocr 不返回置信度，这里给一个经验值：识别出内容就当较高
    return r, (0.90 if r else 0.0), ""


def engine_arith(img_bytes: bytes):
    """算术验证码：先当文字识别，再解析表达式求值。"""
    text, conf, err = engine_text(img_bytes)
    if err:
        return "", 0.0, err
    expr = text.replace("=", "").replace("x", "*").replace("X", "*")
    expr = expr.replace("×", "*").replace("÷", "/").replace(" ", "")
    expr = re.sub(r"[^0-9+\-*/()]", "", expr)
    if not expr:
        return "", 0.0, f"未解析出表达式（OCR={text!r}）"
    try:
        val = eval(expr, {"__builtins__": {}}, {})   # 只允许数字和四则运算
        return str(int(val)), 0.95, ""
    except Exception as e:  # noqa: BLE001
        return "", 0.0, f"表达式求值失败（{expr!r}）: {e}"


# ---------------------------------------------------------------- 引擎：滑块
def engine_slider(bg_bytes: bytes, slider_bytes: bytes):
    """滑块拼图：在背景图里匹配滑块图，返回缺口左边 x 位移。"""
    try:
        import cv2
        import numpy as np
    except Exception as e:  # noqa: BLE001
        return "", 0.0, f"缺少 opencv: {e}"

    bg = cv2.imdecode(np.frombuffer(bg_bytes, np.uint8), cv2.IMREAD_GRAYSCALE)
    sl = cv2.imdecode(np.frombuffer(slider_bytes, np.uint8), cv2.IMREAD_UNCHANGED)
    if bg is None or sl is None:
        return "", 0.0, "图片解码失败"

    # 滑块图若带 alpha，用 alpha 当 mask，避免透明区干扰匹配
    mask = None
    if sl.ndim == 3 and sl.shape[2] == 4:
        alpha = sl[:, :, 3]
        mask = (alpha > 0).astype(np.uint8) * 255
        sl_gray = cv2.cvtColor(sl, cv2.COLOR_BGRA2GRAY)
    elif sl.ndim == 3:
        sl_gray = cv2.cvtColor(sl, cv2.COLOR_BGR2GRAY)
    else:
        sl_gray = sl

    if sl_gray.shape[0] > bg.shape[0] or sl_gray.shape[1] > bg.shape[1]:
        return "", 0.0, "滑块比背景还大，参数给反了？"

    res = cv2.matchTemplate(bg, sl_gray, cv2.TM_CCOEFF_NORMED, mask=mask) \
        if mask is not None else cv2.matchTemplate(bg, sl_gray, cv2.TM_CCOEFF_NORMED)
    _, maxval, _, maxloc = cv2.minMaxLoc(res)
    return str(int(maxloc[0])), float(maxval), ""


# ---------------------------------------------------------------- 调度
def solve_one(img_path: str, kind: str, slider_path: str | None):
    with open(img_path, "rb") as f:
        img = f.read()

    if kind == "text":
        ans, conf, err = engine_text(img)
        eng = "ddddocr"
    elif kind == "arith":
        ans, conf, err = engine_arith(img)
        eng = "ddddocr+eval"
    elif kind == "slider":
        if not slider_path:
            return _result(img_path, kind, "", 0.0, "slider 需要 --slider 指定滑块小图",
                           "opencv-match", ok=False)
        with open(slider_path, "rb") as f:
            sl = f.read()
        ans, conf, err = engine_slider(img, sl)
        eng = "opencv-match"
    elif kind in ("click", "behavior"):
        return _result(img_path, kind, "", 0.0,
                       f"{kind} 类型需要专门方案（点选定位 / 行为轨迹），本程序不猜",
                       "-", ok=False)
    else:
        return _result(img_path, kind, "", 0.0, f"未知 kind: {kind}", "-", ok=False)

    ok = bool(ans)
    return _result(img_path, kind, ans, conf, err, eng, ok=ok)


def _result(path, kind, answer, conf, err, engine, ok):
    return {
        "file": os.path.basename(path),
        "kind": kind,
        "engine": engine,
        "ok": ok,
        "answer": answer,
        "confidence": round(float(conf), 4),
        "note": err,
    }


# ---------------------------------------------------------------- 命令
def cmd_solve(args):
    r = solve_one(args.image, args.kind, args.slider)
    print(json.dumps(r, ensure_ascii=False))
    return 0 if r["ok"] else 1


def _iter_images(d):
    exts = (".png", ".jpg", ".jpeg", ".bmp", ".gif", ".webp")
    for root, _dirs, files in os.walk(d):
        for name in sorted(files):
            if name.lower().endswith(exts):
                yield os.path.join(root, name)


def cmd_batch(args):
    rows = []
    n_ok = 0
    for p in _iter_images(args.dir):
        r = solve_one(p, args.kind, args.slider)
        n_ok += 1 if r["ok"] else 0
        rows.append(r)
        if not args.quiet:
            print(f"{r['file']:>28} -> {r['answer']!r:12} {'OK' if r['ok'] else r['note']}")
    if args.out:
        with open(args.out, "w", newline="", encoding="utf-8") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0].keys()) if rows else ["file"])
            w.writeheader()
            w.writerows(rows)
        print(f"已写 {args.out}（{len(rows)} 条，识别成功 {n_ok}）")
    return 0


def cmd_label(args):
    """自动打标：输出 file,code,sha1,ts —— 直接喂 tools/captcha_train/train.py"""
    rows = []
    for p in _iter_images(args.dir):
        with open(p, "rb") as f:
            raw = f.read()
        ans, conf, err = engine_text(raw)
        if not ans:
            if not args.quiet:
                print(f"跳过 {os.path.basename(p)}: {err}")
            continue
        rows.append({
            "file": os.path.basename(p),
            "code": ans,
            "sha1": hashlib.sha1(raw).hexdigest(),
            "ts": int(time.time()),
        })
    out = args.out or os.path.join(args.dir, "labels.csv")
    with open(out, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["file", "code", "sha1", "ts"])
        w.writeheader()
        w.writerows(rows)
    print(f"已写 {out}（{len(rows)} 条）。注意：samples/ 需要是 62x25（或与 train.py --size 一致），"
          f"否则先用 --resize 训练。")
    return 0


def cmd_selftest(args):
    """用带 labels.csv 的目录评估准确率（整码 / 单字）。"""
    lab = os.path.join(args.dir, "labels.csv")
    if not os.path.exists(lab):
        print(f"找不到 {lab}", file=sys.stderr)
        return 2
    truth = {}
    with open(lab, encoding="utf-8") as f:
        for row in csv.DictReader(f):
            truth[row["file"]] = row["code"]
    ok = digit_ok = digit_tot = 0
    n = 0
    for fn, code in truth.items():
        p = os.path.join(args.dir, "samples", fn)
        if not os.path.exists(p):
            continue
        r = solve_one(p, "text", None)
        n += 1
        ok += (r["answer"] == code)
        for a, b in zip(r["answer"], code):
            digit_tot += 1
            digit_ok += (a == b)
    if n == 0:
        print("没有可比对的样本", file=sys.stderr)
        return 2
    print(f"样本 {n}：整码 {ok}/{n} = {ok/n*100:.1f}%   单字 {digit_ok}/{digit_tot} = "
          f"{(digit_ok/digit_tot*100 if digit_tot else 0):.1f}%")
    return 0


def main():
    ap = argparse.ArgumentParser(description="电脑端验证码母程序（多引擎调度）")
    sub = ap.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("solve", help="识别单张图片")
    s.add_argument("image")
    s.add_argument("--kind", default="text",
                   choices=["text", "arith", "slider", "click", "behavior"])
    s.add_argument("--slider", help="slider 类型时的滑块小图")
    s.set_defaults(func=cmd_solve)

    b = sub.add_parser("batch", help="批量识别目录")
    b.add_argument("dir")
    b.add_argument("--kind", default="text")
    b.add_argument("--slider")
    b.add_argument("--out")
    b.add_argument("--quiet", action="store_true")
    b.set_defaults(func=cmd_batch)

    l = sub.add_parser("label", help="自动打标生成 labels.csv（喂 train.py）")
    l.add_argument("dir")
    l.add_argument("--out")
    l.add_argument("--quiet", action="store_true")
    l.set_defaults(func=cmd_label)

    t = sub.add_parser("selftest", help="用 labels.csv 评估准确率")
    t.add_argument("dir")
    t.set_defaults(func=cmd_selftest)

    args = ap.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
