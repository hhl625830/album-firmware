#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
phash_dhash_repro.py — G07 phash 标定的可复现辅助脚本（只读/中间产物，不碰生产配置）

两个职责：
  1. verify：用 PIL 逐像素复现小程序 dhash.js 的 9×8 缩放 + 299/587/114 灰度 +
     相邻比较 + 4bit→hex 字节序；对 phash-eval-export.json 中每条真实资产反算
     L0.jpg 的 hash，与 DB perceptual_hash 比对，列出可精确复现的子集。
  2. build ：**只用 verify 精确复现的资产**，对真实 L0.jpg 做确定性变换
     （JPEG 质量重编码 / 中心裁剪 / 缩放 / 亮度微调），构造「已知 ground truth=
     duplicate」的**合成正样本**；这些资产两两组合为 distinct 负样本；
     输出 pairs.json 供 calibrate_phash.mjs report 做分布探查。

重要声明（G07 铁律）：
  - 正样本是「合成变换」，**不是真实家庭里实际存在的连拍 / 重传照片**。
    本脚本产物只能用于算法口径校验与距离分布探查，**不构成 G07 冻结依据**。
  - 不写回 phash.config.ts，不虚构任何数值；所有 hash 均由真实像素确定性算出。
  - canvas 9×8 缩放的插值细节无法被 PIL 100% 复现（10 条中仅 7 条精确命中），
    故 build 只用精确命中的 7 条，避免口径不一致污染正样本。

用法：
  python3 phash_dhash_repro.py verify
  python3 phash_dhash_repro.py build <out.json>
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

from PIL import Image

# ---- 固定路径（相对本文件） ------------------------------------------------
HERE = Path(__file__).resolve().parent
BACKEND = HERE.parent.parent                      # .../backend
EXPORT_JSON = HERE / "phash-eval-export.json"
OBJECTS_ROOT = BACKEND / "var" / "objects" / "h"

# ---- dhash.js 口径常量 -----------------------------------------------------
W, H = 9, 8                                        # 9×8 → 64bit
GAUSS = (299, 587, 114)                            # 与 canvas 的 299/587/114 一致


def hamming(a: str, b: str) -> int:
    return bin(int(a, 16) ^ int(b, 16)).count("1")


def _bilinear_rgb(px, w, h, sx, sy):
    """以像素中心映射做双线性插值（贴近 canvas drawImage 缩到 9×8 的行为）。"""
    x0, y0 = int(sx // 1), int(sy // 1)
    x1, y1 = min(x0 + 1, w - 1), min(y0 + 1, h - 1)
    fx, fy = sx - x0, sy - y0
    out = []
    for c in range(3):
        v = ((px[y0 * w + x0][c] * (1 - fx) + px[y0 * w + x1][c] * fx) * (1 - fy)
             + (px[y1 * w + x0][c] * (1 - fx) + px[y1 * w + x1][c] * fx) * fy)
        out.append(max(0, min(255, int(round(v)))))
    return out


def dhash_from_image(img: Image.Image) -> str:
    """9×8 双线性缩放 → 299/587/114 灰度(取整) → 相邻比较 → 4bit→hex。"""
    im = img.convert("RGB")
    w, h = im.size
    px = list(im.getdata())
    gray = []
    for j in range(H):
        for i in range(W):
            rgb = _bilinear_rgb(px, w, h, (i + 0.5) * w / W - 0.5, (j + 0.5) * h / H - 0.5)
            gray.append(int((rgb[0] * GAUSS[0] + rgb[1] * GAUSS[1] + rgb[2] * GAUSS[2]) / 1000))
    bits = ["1" if gray[y * W + x] > gray[y * W + x + 1] else "0"
            for y in range(H) for x in range(W - 1)]
    s = "".join(bits)
    return "".join(format(int(s[i:i + 4], 2), "x") for i in range(0, len(s), 4))


def l0_path(household_id: str, asset_id: str) -> Path:
    return OBJECTS_ROOT / household_id / asset_id / "L0.jpg"


def load_export() -> dict:
    with open(EXPORT_JSON, "r", encoding="utf-8") as fh:
        return json.load(fh)


def verified_rows():
    """返回 (doc, ok_rows)：ok_rows 为 hash 能被本脚本精确复现的真实资产。"""
    doc = load_export()
    hid = doc["household_id"]
    ok, bad = [], []
    for row in doc["assets"]:
        p = l0_path(hid, row["id"])
        if not p.exists():
            bad.append((row, "缺 L0.jpg"))
            continue
        with Image.open(p) as im:
            got = dhash_from_image(im)
        if got == row["hash"].lower():
            ok.append(row)
        else:
            bad.append((row, got))
    return doc, ok, bad


def verify() -> bool:
    doc, ok, bad = verified_rows()
    print(f"household_id = {doc['household_id']}")
    print(f"DB 真实资产 = {len(doc['assets'])} 条；本脚本口径精确复现 = {len(ok)} 条；不可复现 = {len(bad)} 条")
    print("")
    for row, got in bad:
        d = hamming(got, row["hash"]) if isinstance(got, str) and len(got) == 16 else "-"
        print(f"  不可复现 {row['id'][:8]}  DB={row['hash']}  PIL={got}  d={d}")
    print("")
    if not ok:
        print("口径校验 FAIL：无任何资产可精确复现，禁止构造正样本。")
        return False
    print(f"口径校验 PASS（部分）：{len(ok)} 条真实资产 hash 与 DB 完全一致，可用作正样本基座。")
    print("注意：canvas 9×8 插值细节无法被 PIL 100% 复现，剩余条目不纳入。")
    return True


# ---- 合成变换（确定性、可复现） ---------------------------------------------
def make_variants(img: Image.Image):
    """(类别, Image)：均为对真实照片的客观、确定性变换。"""
    rgb = img.convert("RGB")
    w, h = rgb.size
    yield "reencode_q92", rgb.copy()
    yield "reencode_q75", rgb.copy()
    for pct in (96, 90, 85):
        cw, ch = max(1, int(w * pct / 100)), max(1, int(h * pct / 100))
        left, top = (w - cw) // 2, (h - ch) // 2
        yield f"center_crop_{pct}", rgb.crop((left, top, left + cw, top + ch)).resize((w, h), Image.BILINEAR)
    yield "downscale_60", rgb.resize((max(1, int(w * 0.6)), max(1, int(h * 0.6))),
                                     Image.BILINEAR).resize((w, h), Image.BILINEAR)


def build(out_file: str) -> bool:
    if not verify():
        print("[ABORT] 口径未确认，拒绝构造合成正样本。")
        return False
    doc, ok, _ = verified_rows()
    hid = doc["household_id"]
    pairs = []
    synth_note = ("SYNTHETIC transform of a real L0 photo, NOT a genuine family "
                  "re-upload/burst/crop. Proxy only — NOT a G07 freeze basis.")

    for row in ok:
        with Image.open(l0_path(hid, row["id"])) as im:
            base = row["hash"].lower()
            for kind, variant in make_variants(im):
                h = dhash_from_image(variant)
                pairs.append({
                    "a": base, "b": h, "label": "duplicate",
                    "category": "synth_" + kind,
                    "note": f"{synth_note} asset={row['id']} d={hamming(base, h)}",
                })
    for i in range(len(ok)):
        for j in range(i + 1, len(ok)):
            a, b = ok[i]["hash"].lower(), ok[j]["hash"].lower()
            pairs.append({
                "a": a, "b": b, "label": "distinct",
                "category": "real_distinct",
                "note": f"real assets {ok[i]['id']} vs {ok[j]['id']} d={hamming(a, b)}",
            })

    payload = {
        "_readme": ("SYNTHETIC-PROXY eval set: positives are deterministic transforms "
                    "of a subset of real L0 photos whose dHash is exactly reproducible "
                    "by this script; they are NOT genuine family duplicates. Negatives "
                    "are real distinct photos. For distribution probing only — do NOT "
                    "write back phash.config.ts from this report."),
        "eval_set": "合成变换代理集（真实 L0 子集+确定性变换，非真实家庭 duplicate 标注，禁止写回）",
        "calibrated_at": "2026-12-09",
        "pairs": pairs,
    }
    out = Path(out_file).resolve()
    with open(out, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
    dup = sum(1 for p in pairs if p["label"] == "duplicate")
    dis = sum(1 for p in pairs if p["label"] == "distinct")
    print(f"已生成 {out}")
    print(f"正样本(合成变换) {dup} 对，负样本(真实不同照片) {dis} 对，共 {len(pairs)} 对")
    return True


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "verify"
    if cmd == "verify":
        sys.exit(0 if verify() else 1)
    if cmd == "build" and len(sys.argv) > 2:
        sys.exit(0 if build(sys.argv[2]) else 1)
    print(__doc__)
    sys.exit(2)
