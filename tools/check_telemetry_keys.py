#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""遥测契约探针：对编译产物逐键验字符串。

键名的唯一权威是 engine/src/telemetry/telemetry_keys.h（本脚本从那里解析，
不复制清单）。用途：防止键名漂移悄悄破坏应用侧解析——改键名必须过本探针。

用法: python tools/check_telemetry_keys.py <xstreaming-engine.exe 路径>
退出码：0 全部命中 / 1 有缺失或解析失败。
"""
import re
import sys

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")
from pathlib import Path

HEADER = Path(__file__).resolve().parent.parent / "engine" / "src" / "telemetry" / "telemetry_keys.h"

ARRAYS = ["kTelemetryKeys", "kModeNames", "kMessageTypes",
          "kEventNames", "kReadyFields", "kConfigKeys"]


def parse_header(text: str) -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    for name in ARRAYS:
        m = re.search(re.escape(name) + r"\[\]\s*=\s*\{(.*?)\};", text, re.S)
        if not m:
            raise SystemExit(f"telemetry_keys.h 解析失败: 找不到 {name}")
        out[name] = re.findall(r'"([^"]+)"', m.group(1))
    return out


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    exe = Path(sys.argv[1])
    if not exe.is_file():
        print(f"找不到编译产物: {exe}", file=sys.stderr)
        return 2

    tables = parse_header(HEADER.read_text(encoding="utf-8"))
    blob = exe.read_bytes()

    missing: list[str] = []
    for name, keys in tables.items():
        for key in keys:
            if key.encode("ascii") not in blob:
                missing.append(f"{name}.{key}")

    total = sum(len(v) for v in tables.values())
    if missing:
        print(f"探针失败：{len(missing)}/{total} 个契约字符串不在编译产物中：", file=sys.stderr)
        for m in missing:
            print(f"  {m}", file=sys.stderr)
        print("（若确属改键名：同步改 telemetry_keys.h 与设计文档附录 A 后重跑）", file=sys.stderr)
        return 1
    print(f"遥测探针：{total} 个契约字符串全部命中")
    return 0


if __name__ == "__main__":
    sys.exit(main())
