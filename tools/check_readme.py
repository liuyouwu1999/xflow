#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""README 规范检查：板块顺序、徽章、下载/校验/命名契约、禁用字样、本地链接存在。

用法:
  python tools/check_readme.py
  python tools/check_readme.py --self-test
"""
from __future__ import annotations

import argparse
import re
import sys
import tempfile
from pathlib import Path
from typing import List, Tuple

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
README = ROOT / "README.md"
README_ZH = ROOT / "README.zh-CN.md"

# README.md = 英文（默认门面）；README.zh-CN.md = 中文。两份都要存在、板块都要齐。
REQUIRED_SECTIONS = [
    "Download & Install",
    "Features",
    "UI Preview",
    "Build from Source",
    "Contributing",
    "Red lines",
    "Third-party components",
    "License",
]

REQUIRED_SECTIONS_ZH = [
    "下载安装",
    "功能",
    "界面预览",
    "从源码构建",
    "参与贡献",
    "红线",
    "第三方组件",
    "许可证",
]

REQUIRED_BADGES = [
    "github/v/release",
    "MIT",
    "Windows",
    "build.yml/badge.svg",
]

REQUIRED_TEXT = [
    "xflow-",
    "SHA256SUMS",
    "Windows 10 2004",
    "THIRD_PARTY_NOTICES",
]

FORBIDDEN_TEXT = ["NovaX", "GPL", "Kotlin", "Android"]

IMAGE_RE = re.compile(r"!\[[^\]]*]\(([^)]+)\)")
LINK_RE = re.compile(r"(?<!!)\[[^\]]*]\(([^)]+)\)")


def read_headings(text: str) -> List[str]:
    out: List[str] = []
    fence = False
    for line in text.splitlines():
        if line.lstrip().startswith("```") or line.lstrip().startswith("~~~"):
            fence = not fence
            continue
        if fence:
            continue
        m = re.match(r"^##\s+(.+?)\s*$", line)
        if m:
            out.append(m.group(1).strip())
    return out


def local_targets(text: str) -> List[Tuple[str, str]]:
    out: List[Tuple[str, str]] = []
    for regex, kind in ((IMAGE_RE, "image"), (LINK_RE, "link")):
        for m in regex.finditer(text):
            target = m.group(1).strip()
            if target.startswith("http://") or target.startswith("https://") or target.startswith("#"):
                continue
            target = target.split("#", 1)[0]
            if target:
                out.append((kind, target))
    return out


def check(readme: Path) -> List[str]:
    errs: List[str] = []
    if not readme.is_file():
        return [f"缺少 {readme}"]
    text = readme.read_text(encoding="utf-8")

    headings = read_headings(text)
    if headings != REQUIRED_SECTIONS:
        errs.append(f"板块顺序不对：实际 {headings}，期望 {REQUIRED_SECTIONS}")

    for badge in REQUIRED_BADGES:
        if badge not in text:
            errs.append(f"缺少徽章/链接片段: {badge}")

    for needle in REQUIRED_TEXT:
        if needle not in text:
            errs.append(f"缺少必需内容: {needle}")

    for bad in FORBIDDEN_TEXT:
        if bad.lower() in text.lower():
            errs.append(f"出现禁用字样: {bad}")

    for kind, target in local_targets(text):
        if kind == "image" and not (ROOT / target).is_file():
            errs.append(f"图片不存在: {target}")
        elif kind == "link" and not (ROOT / target).exists():
            errs.append(f"本地链接不存在: {target}")
    return errs


def self_test() -> int:
    good = (
        "# t\n\n"
        "[![Release](https://img.shields.io/github/v/release/x/y)](https://x)\n"
        "[![MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)\n"
        "![Windows](https://img.shields.io/badge/Windows-10%202004%2B-blue)\n"
        "![build](https://github.com/x/y/actions/workflows/build.yml/badge.svg)\n\n"
        "## Download & Install\n\n`xflow-<v>-win-x64.zip` `SHA256SUMS` Windows 10 2004\n\n"
        "## Features\n\n## UI Preview\n\n## Build from Source\n\n## Contributing\n\n## Red lines\n\n"
        "## Third-party components\n\n[THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES.md)\n\n## License\n"
    )
    with tempfile.TemporaryDirectory(prefix="xs-readme-") as td:
        p = Path(td) / "README.md"
        p.write_text(good, encoding="utf-8")
        errs = check(p)
        if errs:
            for e in errs:
                print(f"SELF-TEST FAIL: {e}", file=sys.stderr)
            return 1
        bad = good.replace("## 功能", "## 特性").replace("Windows 10 2004", "Windows 7")
        p.write_text(bad, encoding="utf-8")
        errs = check(p)
        if not errs:
            print("SELF-TEST FAIL: 坏 README 未报错", file=sys.stderr)
            return 1
    print("check_readme self-test: 通过")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--path", default=str(README))
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    errs = check(Path(args.path))
    failed = False
    if errs:
        print("README 检查失败：", file=sys.stderr)
        for e in errs:
            print(f"  {e}", file=sys.stderr)
        failed = True
    else:
        print("README.md 检查通过")
    zh = check(README_ZH)
    if zh:
        # 中文版的板块期望按中文口径再校一遍
        text = README_ZH.read_text(encoding="utf-8") if README_ZH.is_file() else ""
        zh_errs = ["README.zh-CN.md 缺失"] if not README_ZH.is_file() else []
        headings = read_headings(text)
        if headings != REQUIRED_SECTIONS_ZH:
            zh_errs.append(f"zh 板块顺序不对：实际 {headings}，期望 {REQUIRED_SECTIONS_ZH}")
        for kind, target in local_targets(text):
            if kind == "image" and not (ROOT / target).is_file():
                zh_errs.append(f"zh 图片不存在: {target}")
            elif kind == "link" and target != "README.md" and not (ROOT / target).exists():
                zh_errs.append(f"zh 本地链接不存在: {target}")
        if zh_errs:
            failed = True
            print("README.zh-CN.md 检查失败：", file=sys.stderr)
            for e in zh_errs:
                print(f"  {e}", file=sys.stderr)
        else:
            print("README.zh-CN.md 检查通过")
    if failed:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
