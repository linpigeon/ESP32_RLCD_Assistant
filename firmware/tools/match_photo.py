#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把设备照片里的文字区域，和两种位序还原图做客观比对。

照片是斜拍的，所以先只做"行剖面"比对：取同一段文字所在的水平带，
统计每一列的暗像素比例，得到一条一维剖面，再和两种还原图做相关。
剖面比对不受透视影响（横向压缩对两者是一致的）。
"""

import sys

import numpy as np
from PIL import Image

photo = Image.open(sys.argv[1]).convert("L")
pa = np.asarray(photo, dtype=np.float32)

# 照片里屏幕大致范围（左上角黑边框内侧）
# 从照片看：屏幕面板约 x 500..1250, y 60..980
X0, X1, Y0, Y1 = 500, 1250, 60, 980

cands = {
    "A_col": "docs/bit_A_col.png",
    "B_row": "docs/bit_B_row.png",
    "C_inv": "docs/bit_C_inv.png",
    "D_swapcol": "docs/bit_D_swapcol.png",
    "E_swaprow": "docs/bit_E_swaprow.png",
}


def profile_from_img(img, box, nbins=200):
    a = np.asarray(img.convert("L"), dtype=np.float32)
    x0, y0, x1, y1 = box
    crop = a[y0:y1, x0:x1]
    dark = (crop < 128).astype(np.float32)
    col = dark.mean(axis=0)
    # 重采样到 nbins
    idx = np.linspace(0, len(col) - 1, nbins)
    return np.interp(idx, np.arange(len(col)), col)


# 照片剖面：只看"文字带"，避开屏幕边框
photo_prof = profile_from_img(photo, (X0 + 30, Y0 + 60, X1 - 30, Y1 - 100), 160)

print("照片剖面 vs 各还原图剖面（相关系数，越接近 1 越像）：")
best = None
for name, path in cands.items():
    img = Image.open(path)
    p = profile_from_img(img, (0, 0, img.width, img.height), 160)
    n = min(len(photo_prof), len(p))
    a = photo_prof[:n] - photo_prof[:n].mean()
    b = p[:n] - p[:n].mean()
    denom = (np.linalg.norm(a) * np.linalg.norm(b))
    c = float(np.dot(a, b) / denom) if denom > 0 else 0.0
    print("  %-10s %+.4f" % (name, c))
    if best is None or c > best[1]:
        best = (name, c)
print()
print("最匹配: %s (%.4f)" % best)
