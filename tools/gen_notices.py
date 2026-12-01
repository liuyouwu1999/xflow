#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""THIRD_PARTY_NOTICES.md 生成器。

输入 = tools/notices/*.md（按文件名排序拼接，标准库实现）。
CI 里用 --check 校验生成物与仓库内一致，防止改声明忘了重新生成。

用法:
  python tools/gen_notices.py           # 生成到仓库根 THIRD_PARTY_NOTICES.md
  python tools/gen_notices.py --check   # 只校验，不一致退出码 1
"""
import sys

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
NOTICES_DIR = TOOLS / "notices"
OUT = TOOLS.parent / "THIRD_PARTY_NOTICES.md"

HEADER = """<!-- 由 tools/gen_notices.py 生成；改 tools/notices/*.md 后重新生成，勿手改本文件 -->
# THIRD_PARTY_NOTICES

本仓库与发布物中包含或使用的第三方组件及其许可。NVIDIA 组件**不在本仓库、不随发布物分发**（运行时从用户已装的显卡驱动加载），仅在此如实声明。
"""


def build() -> str:
    parts = [HEADER]
    for f in sorted(NOTICES_DIR.glob("*.md")):
        parts.append("\n---\n\n" + f.read_text(encoding="utf-8").rstrip() + "\n")
    return "".join(parts)


def main() -> int:
    content = build()
    if "--check" in sys.argv:
        if not OUT.is_file() or OUT.read_text(encoding="utf-8") != content:
            print("THIRD_PARTY_NOTICES.md 与 tools/notices/ 不一致："
                  "本地跑 `python tools/gen_notices.py` 重新生成并提交", file=sys.stderr)
            return 1
        print("THIRD_PARTY_NOTICES.md 与声明源一致")
        return 0
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    print(f"已生成 {OUT}（{len(content)} 字节）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
