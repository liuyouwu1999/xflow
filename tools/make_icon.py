#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 icon-source.png（AI 生成的图标原画）生成 engine/launcher/app.ico。

纯标准库：PNG 解码（8bit RGB/RGBA/调色板，非隔行）→ 居中裁方 → 面积重采样
→ squircle 圆角透明蒙版 → 7 尺寸 32bpp BMP 条目 ICO。
原画是本仓库自有资产（AI 生成，非第三方素材）。重新生成: python tools/make_icon.py
"""
from __future__ import annotations

import math
import struct
import sys
import zlib
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "engine" / "launcher" / "icon-source.png"
OUT = ROOT / "engine" / "launcher" / "app.ico"

BASE, SS = 256, 3
M = BASE * SS  # 主画布 768，可被全部目标尺寸整除
SIZES = [16, 24, 32, 48, 64, 128, 256]
# Windows 风格小圆角矩形：全不透明像素占比 ~85%（用户定稿）；
# 半宽 119/256，圆角半径 28/256。
HALF, RADIUS = 119.5, 28.0


def decode_png(path: Path):
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("不是 PNG")
    i = 8
    idat = b""
    plte = None
    w = h = ctype = None
    while i < len(data):
        ln = struct.unpack(">I", data[i:i + 4])[0]
        kind = data[i + 4:i + 8]
        payload = data[i + 8:i + 8 + ln]
        if kind == b"IHDR":
            w, h, depth, ctype, _c, _f, inter = struct.unpack(">IIBBBBB", payload)
            if depth != 8 or inter != 0 or ctype not in (2, 3, 6):
                raise SystemExit(f"不支持的 PNG：depth={depth} ctype={ctype} interlace={inter}")
        elif kind == b"PLTE":
            plte = payload
        elif kind == b"IDAT":
            idat += payload
        elif kind == b"IEND":
            break
        i += 12 + ln
    if w is None:
        raise SystemExit("PNG 缺少 IHDR")
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * ch
    out = bytearray(h * stride)
    prev = bytearray(stride)
    pos = 0
    for y in range(h):
        f = raw[pos]
        pos += 1
        line = bytearray(raw[pos:pos + stride])
        pos += stride
        if f == 1:  # Sub
            for x in range(ch, stride):
                line[x] = (line[x] + line[x - ch]) & 0xFF
        elif f == 2:  # Up
            for x in range(stride):
                line[x] = (line[x] + prev[x]) & 0xFF
        elif f == 3:  # Average
            for x in range(stride):
                a = line[x - ch] if x >= ch else 0
                line[x] = (line[x] + ((a + prev[x]) >> 1)) & 0xFF
        elif f == 4:  # Paeth
            for x in range(stride):
                a = line[x - ch] if x >= ch else 0
                b = prev[x]
                c = prev[x - ch] if x >= ch else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[x] = (line[x] + pr) & 0xFF
        out[y * stride:(y + 1) * stride] = line
        prev = line
    rgba = bytearray(w * h * 4)
    if ctype == 6:
        rgba[:] = out
    elif ctype == 2:
        for i2 in range(w * h):
            rgba[i2 * 4] = out[i2 * 3]
            rgba[i2 * 4 + 1] = out[i2 * 3 + 1]
            rgba[i2 * 4 + 2] = out[i2 * 3 + 2]
            rgba[i2 * 4 + 3] = 255
    else:  # 调色板
        for i2 in range(w * h):
            idx = out[i2] * 3
            rgba[i2 * 4] = plte[idx]
            rgba[i2 * 4 + 1] = plte[idx + 1]
            rgba[i2 * 4 + 2] = plte[idx + 2]
            rgba[i2 * 4 + 3] = 255
    return w, h, rgba


def crop_square(w, h, rgba):
    if w == h:
        return w, rgba
    s = min(w, h)
    x0 = (w - s) // 2
    y0 = (h - s) // 2
    out = bytearray(s * s * 4)
    for y in range(s):
        soff = ((y0 + y) * w + x0) * 4
        out[y * s * 4:(y + 1) * s * 4] = rgba[soff:soff + s * 4]
    return s, out


def area_resize(rgba, sw, dw):
    """sw -> dw 面积平均（带分数覆盖），RGB 按 alpha 预乘避免透明边光晕。"""
    xs = []
    for dx in range(dw):
        x0 = dx * sw / dw
        x1 = (dx + 1) * sw / dw
        i0 = int(x0)
        i1 = min(sw, int(x1) + (1 if x1 > int(x1) else 0))
        xs.append((i0, i1, x0, x1))
    out = bytearray(dw * dw * 4)
    for dy in range(dw):
        y0 = dy * sw / dw
        y1 = (dy + 1) * sw / dw
        iy0 = int(y0)
        iy1 = min(sw, int(y1) + (1 if y1 > int(y1) else 0))
        for dx in range(dw):
            i0, i1, fx0, fx1 = xs[dx]
            o = (dy * dw + dx) * 4
            r = g = b = a = 0.0
            for sy in range(iy0, iy1):
                wy = min(y1, sy + 1) - max(y0, sy)
                if wy <= 0:
                    continue
                row = sy * sw * 4
                for sx in range(i0, i1):
                    wx = min(fx1, sx + 1) - max(fx0, sx)
                    if wx <= 0:
                        continue
                    wgt = wx * wy
                    o4 = row + sx * 4
                    al = rgba[o4 + 3]
                    a += al * wgt
                    r += rgba[o4] * al * wgt
                    g += rgba[o4 + 1] * al * wgt
                    b += rgba[o4 + 2] * al * wgt
            if a > 0:
                out[o] = int(r / a)
                out[o + 1] = int(g / a)
                out[o + 2] = int(b / a)
                scale2 = (sw / dw) ** 2
                out[o + 3] = max(0, min(255, int(a / scale2)))
            else:
                out[o + 3] = 0
    return out


def apply_round_mask(rgba):
    """主画布上做小圆角矩形透明蒙版：内部全不透明，只在边界 ~1.5 个 SS 像素内
    做 0->255 抗锯齿渐变。坐标：中心 M/2，半宽 HALF*SS，圆角 RADIUS*SS。
    SDF：length(max(qx,0), max(qy,0)) + min(max(qx,qy), 0) - r。"""
    c = M / 2.0
    hw = HALF * SS
    r = RADIUS * SS
    aa = 1.5 * SS  # 抗锯齿过渡带（SS 像素）
    for my in range(M):
        dy_abs = abs(my + 0.5 - c)
        row = my * M * 4
        for mx in range(M):
            dx_abs = abs(mx + 0.5 - c)
            qx = dx_abs - (hw - r)
            qy = dy_abs - (hw - r)
            qxn = qx if qx > 0 else 0.0
            qyn = qy if qy > 0.0 else 0.0
            sd = math.hypot(qxn, qyn) + min(max(qx, qy), 0.0) - r
            o3 = row + mx * 4 + 3
            t = (aa / 2.0 - sd) / aa
            rgba[o3] = 0 if t <= 0.0 else (255 if t >= 1.0 else max(0, min(255, int(255 * t))))


def downsample(rgba, size):
    f = M // size
    out = bytearray(size * size * 4)
    for dy in range(size):
        ro = dy * size * 4
        for dx in range(size):
            r = g = b = a = 0
            for sy in range(f):
                sr = (dy * f + sy) * M * 4
                for sx in range(f):
                    o = sr + (dx * f + sx) * 4
                    al = rgba[o + 3]
                    a += al
                    r += rgba[o] * al
                    g += rgba[o + 1] * al
                    b += rgba[o + 2] * al
            o2 = ro + dx * 4
            if a > 0:
                out[o2] = int(r / a)
                out[o2 + 1] = int(g / a)
                out[o2 + 2] = int(b / a)
                out[o2 + 3] = int(a / (f * f))
    return bytes(out)


def bmp_entry(bgra_bottomup, size):
    and_row = ((size + 31) // 32) * 4
    and_mask = bytes(and_row * size)
    header = struct.pack(
        "<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0,
        len(bgra_bottomup) + len(and_mask), 0, 0, 0, 0)
    return header + bgra_bottomup + and_mask


def write_ico(images):
    entries = []
    datas = []
    offset = 6 + 16 * len(images)
    for size in sorted(images):
        data = images[size]
        b = 0 if size >= 256 else size
        entries.append(struct.pack("<BBBBHHII", b, b, 0, 0, 1, 32, len(data), offset))
        datas.append(data)
        offset += len(data)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    with OUT.open("wb") as f:
        f.write(struct.pack("<HHH", 0, 1, len(images)))
        for e in entries:
            f.write(e)
        for d in datas:
            f.write(d)
    print(f"[icon] {OUT} ({OUT.stat().st_size} bytes, sizes={sorted(images)})")


def main() -> int:
    w, rgba = crop_square(*decode_png(SRC))
    print(f"[source] {w}x{w}")
    master = area_resize(rgba, w, M)
    apply_round_mask(master)
    images = {}
    for size in SIZES:
        d = downsample(master, size)
        # 转 BGRA 底向上（ICO XOR）
        bu = bytearray(size * size * 4)
        for y in range(size):
            src_row = (size - 1 - y) * size * 4
            dst_row = y * size * 4
            for x in range(size):
                s = src_row + x * 4
                dd = dst_row + x * 4
                bu[dd] = d[s + 2]
                bu[dd + 1] = d[s + 1]
                bu[dd + 2] = d[s]
                bu[dd + 3] = d[s + 3]
        images[size] = bmp_entry(bytes(bu), size)
    write_ico(images)
    return 0


if __name__ == "__main__":
    sys.exit(main())
