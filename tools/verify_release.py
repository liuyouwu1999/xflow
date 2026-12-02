#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""发版后核验：附件集合、两份 sums、body 末尾 ```sha256 围栏必须逐字一致。

用法:
  python tools/verify_release.py --tag v1.0.0.0 --dist dist
  python tools/verify_release.py --tag v1.0.0.0           # 只核验远端（下载 sums）
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, Sequence

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
FENCE_RE = re.compile(r"```sha256\s*\n(.*?)```", re.DOTALL)


def fail(msg: str) -> "None":
    print(f"verify_release: {msg}", file=sys.stderr)
    raise SystemExit(1)


def gh(args: Sequence[str]) -> str:
    proc = subprocess.run(["gh"] + list(args), capture_output=True, text=True, encoding="utf-8")
    if proc.returncode != 0:
        fail(f"gh {' '.join(args)} 失败: {proc.stderr.strip()}")
    return proc.stdout


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_sums(text: str) -> Dict[str, str]:
    out: Dict[str, str] = {}
    for line in text.replace("\r\n", "\n").splitlines():
        if not line.strip():
            continue
        m = re.match(r"^([0-9a-f]{64}) \*(.+)$", line)
        if not m:
            fail(f"sums 行格式错误: {line!r}")
        if m.group(2) in out:
            fail(f"sums 重复文件名: {m.group(2)}")
        out[m.group(2)] = m.group(1)
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--dist")
    ap.add_argument("--repo", default="liuyouwu1999/xflow")
    args = ap.parse_args()

    version = args.tag[1:] if args.tag.startswith("v") else args.tag
    expected_assets = {
        f"xflow-{version}-win-x64.zip",
        f"xflow-{version}-win-x64-full.zip",
        # AI 插帧模型（ONNX）：不随包，作为 release 单独附件提供（自 v1.0.0.1 起）
        "rife_v46.onnx",
        f"SHA256SUMS-{version}.txt",
        "SHA256SUMS.txt",
    }

    raw = gh(["release", "view", args.tag, "--repo", args.repo, "--json", "assets,body"])
    data = json.loads(raw)
    assets = {a["name"] for a in data.get("assets", [])}
    if assets != expected_assets:
        fail(f"附件不一致: 期望 {sorted(expected_assets)}，实际 {sorted(assets)}")

    with tempfile.TemporaryDirectory(prefix="xs-verify-") as td:
        tmp = Path(td)
        gh(["release", "download", args.tag, "--repo", args.repo,
            "--pattern", "SHA256SUMS*", "--dir", str(tmp)])
        remote_sums_path = tmp / f"SHA256SUMS-{version}.txt"
        remote_fixed = tmp / "SHA256SUMS.txt"
        for p in (remote_sums_path, remote_fixed):
            if not p.is_file():
                fail(f"未下载到 {p.name}")
        remote_text = remote_sums_path.read_text(encoding="utf-8")
        if remote_text != remote_fixed.read_text(encoding="utf-8"):
            fail("远端 SHA256SUMS.txt 与带版本号文件不一致")

    remote_sums = parse_sums(remote_text)
    if set(remote_sums) != {f"xflow-{version}-win-x64.zip",
                            f"xflow-{version}-win-x64-full.zip"}:
        fail(f"sums 文件名不对: {sorted(remote_sums)}")

    body = data.get("body") or ""
    fences = FENCE_RE.findall(body)
    if not fences:
        fail("Release body 缺少 ```sha256 围栏")
    fence_lines = [ln.strip() for ln in fences[-1].strip().splitlines() if ln.strip()]
    if fence_lines != remote_text.strip().splitlines():
        fail("Release body 围栏与远端 SHA256SUMS 不一致")

    if args.dist:
        dist = Path(args.dist)
        local_text = (dist / f"SHA256SUMS-{version}.txt").read_text(encoding="utf-8")
        if local_text.replace("\r\n", "\n") != remote_text.replace("\r\n", "\n"):
            fail("本地 sums 与远端 sums 不一致")
        for name, expected in remote_sums.items():
            p = dist / name
            if not p.is_file():
                fail(f"本地缺少 {name}")
            got = sha256_file(p)
            if got != expected:
                fail(f"{name} 哈希不一致: {got} != {expected}")

    print(f"verify_release: OK（{args.tag}，{len(assets)} 个附件，围栏 {len(fence_lines)} 行）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
