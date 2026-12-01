#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""README 展示图片优化：解码 PNG → 可选缩到 max-width → 调色板量化（≤256 色）→
重新编码。UI 截图/图标这类平面图能从数百 KB 压到几十 KB，README 加载更快。
纯标准库。用法:
  python tools/optimize_png.py <in.png> <out.png> [--max-width 960] [--colors 256]
"""
from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")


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
        if f == 1:
            for x in range(ch, stride):
                line[x] = (line[x] + line[x - ch]) & 0xFF
        elif f == 2:
            for x in range(stride):
                line[x] = (line[x] + prev[x]) & 0xFF
        elif f == 3:
            for x in range(stride):
                a = line[x - ch] if x >= ch else 0
                line[x] = (line[x] + ((a + prev[x]) >> 1)) & 0xFF
        elif f == 4:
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


def resize(rgba, sw, sh, dw, dh):
    out = bytearray(dw * dh * 4)
    for dy in range(dh):
        y0 = dy * sh / dh
        y1 = (dy + 1) * sh / dh
        iy0 = int(y0)
        iy1 = min(sh, int(y1) + (1 if y1 > int(y1) else 0))
        for dx in range(dw):
            x0 = dx * sw / dw
            x1 = (dx + 1) * sw / dw
            ix0 = int(x0)
            ix1 = min(sw, int(x1) + (1 if x1 > int(x1) else 0))
            r = g = b = a = 0.0
            for sy in range(iy0, iy1):
                wy = min(y1, sy + 1) - max(y0, sy)
                if wy <= 0:
                    continue
                row = sy * sw * 4
                for sx in range(ix0, ix1):
                    wx = min(x1, sx + 1) - max(x0, sx)
                    if wx <= 0:
                        continue
                    wgt = wx * wy
                    o4 = row + sx * 4
                    al = rgba[o4 + 3]
                    a += al * wgt
                    r += rgba[o4] * al * wgt
                    g += rgba[o4 + 1] * al * wgt
                    b += rgba[o4 + 2] * al * wgt
            o = (dy * dw + dx) * 4
            if a > 0:
                out[o] = int(r / a)
                out[o + 1] = int(g / a)
                out[o + 2] = int(b / a)
                out[o + 3] = max(0, min(255, int(a / ((sw / dw) * (sh / dh)))))
    return bytes(out)


def quantize(rgba, w, h, colors, dither=True):
    """bit-reduce 到 5bit/通道取高频色做调色板，其余映射最近色。
    dither=True 时用 Floyd–Steinberg 误差扩散，消除渐变色带（平坦区域零误差）。"""
    counts: dict = {}
    n = len(rgba) // 4
    for i2 in range(n):
        o = i2 * 4
        key = (rgba[o] >> 3, rgba[o + 1] >> 3, rgba[o + 2] >> 3, rgba[o + 3] >> 3)
        counts[key] = counts.get(key, 0) + 1
    freq = sorted(counts.items(), key=lambda kv: -kv[1])[:colors]
    pal = []
    for key, _ in freq:
        pal.append((key[0] << 3, key[1] << 3, key[2] << 3, key[3] << 3))
    index = {k: i2 for i2, (k, _) in enumerate(freq)}
    nearest_cache: dict = {}

    def nearest(r0, g0, b0, a0):
        key = (r0 >> 2, g0 >> 2, b0 >> 2, a0 >> 2)
        hit = nearest_cache.get(key)
        if hit is not None:
            return hit
        best = 0
        best_d = 1 << 30
        for i2, (pr, pg, pb, pa) in enumerate(pal):
            d = (pr - r0) ** 2 + (pg - g0) ** 2 + (pb - b0) ** 2 + (pa - a0) ** 2
            if d < best_d:
                best_d = d
                best = i2
        nearest_cache[key] = best
        return best

    work = [0.0] * (n * 4)
    for i2 in range(n * 4):
        work[i2] = rgba[i2]
    indices = bytearray(n)
    for i2 in range(n):
        o = i2 * 4
        r0 = int(max(0.0, min(255.0, work[o])))
        g0 = int(max(0.0, min(255.0, work[o + 1])))
        b0 = int(max(0.0, min(255.0, work[o + 2])))
        a0 = int(max(0.0, min(255.0, work[o + 3])))
        idx = nearest(r0, g0, b0, a0)
        indices[i2] = idx
        pr, pg, pb, pa = pal[idx]
        er = r0 - pr
        eg = g0 - pg
        eb = b0 - pb
        ea = a0 - pa
        if not dither:
            continue
        x = i2 % w
        y = i2 // w
        for dx, dy, share in ((1, 0, 7 / 16), (-1, 1, 3 / 16), (0, 1, 5 / 16), (1, 1, 1 / 16)):
            nx = x + dx
            ny = y + dy
            if 0 <= nx < w and ny < h:
                no = (ny * w + nx) * 4
                work[no] += er * share
                work[no + 1] += eg * share
                work[no + 2] += eb * share
                work[no + 3] += ea * share
    return pal, bytes(indices)


def encode_palette_png(path: Path, w, h, pal, indices):
    def chunk(kind, payload):
        c = struct.pack(">I", len(payload)) + kind + payload
        return c + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)

    plte = b"".join(bytes((r, g, b)) for r, g, b, _a in pal)
    trns = bytes(a for _r, _g, _b, a in pal)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 3, 0, 0, 0)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw += indices[y * w:(y + 1) * w]
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", ihdr)
           + chunk(b"PLTE", plte)
           + chunk(b"tRNS", trns)
           + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
           + chunk(b"IEND", b""))
    path.write_bytes(png)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--max-width", type=int, default=960)
    ap.add_argument("--colors", type=int, default=256)
    args = ap.parse_args()

    w, h, rgba = decode_png(Path(args.src))
    dw = min(w, args.max_width)
    dh = round(h * dw / w)
    if dw != w:
        rgba = resize(rgba, w, h, dw, dh)
        w, h = dw, dh
    pal, indices = quantize(rgba, w, h, args.colors)
    encode_palette_png(Path(args.dst), w, h, pal, indices)
    src_kb = Path(args.src).stat().st_size / 1024
    dst_kb = Path(args.dst).stat().st_size / 1024
    print(f"[optimize] {args.src} {src_kb:.0f}KB -> {args.dst} {dst_kb:.0f}KB ({w}x{h}, {len(pal)} 色)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
