#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""发布包组装：标准包（只含增强层）+ 完整包（内含 XStreaming 官方便携包）。

只使用 Python 标准库。CI 与本地发版共用，避免两套打包逻辑。

用法:
  python tools/package_release.py --version 1.0.0.0 \
      --engine build/ci/Release/xstreaming-engine.exe \
      --launcher build/ci/Release/xflow.exe \
      --node-exe runtime/node.exe --node-license runtime/LICENSE.node.txt \
      --xstreaming-zip XStreaming-1.10.3-win.zip \
      --out dist --require-notes
  python tools/package_release.py --verify dist --version 1.0.0.0

产物（out/）:
  xflow-<version>-win-x64.zip
  xflow-<version>-win-x64-full.zip   （给了 --xstreaming-zip 才有）
  SHA256SUMS-<version>.txt
  SHA256SUMS.txt
  release-body.md
"""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import os
import re
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
APP_DIR = ROOT / "app"
APP_EXCLUDES = {"status_probe.mjs", "update_cli.mjs"}
AI_WORKER_SRC = ROOT / "engine" / "ai_worker" / "trt_worker.py"
AI_REBUILD_SRC = ROOT / "engine" / "ai" / "rebuild_plan.py"

STANDARD_REQUIRED = {
    "xflow.exe",
    "xstreaming-engine.exe",
    "xflow.cmd",
    "VERSION.txt",
    "README.md",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
    "app/launch.mjs",
    "app/app_path.ts",
    "app/powershell.ts",
    "app/pick_app.ps1",
    "app/create_shortcut.ps1",
    "app/start.ps1",
    "runtime/node.exe",
    "runtime/LICENSE.node.txt",
    "updater/apply.ps1",
    "docs/assets/ui-menu.png",
    "docs/assets/ui-monitor.png",
}

FORBIDDEN_BASENAMES = {
    "config.json", "config.json.bak", "config.json.old", "config.json.tmp", "app-path.txt",
}
FORBIDDEN_GLOBS = [
    "*.log", "*.part", "*.token", "*.session", "*.dmp", "*.mdmp", "*.etl",
    "*.trace", "*.onnx", "*.engine", "*.trt", "*.plan", "*.pt", "*.pth",
    "*.mp4", "*.mkv", "*.bmp", "*.zip", "*.7z", "*.rar",
]
FORBIDDEN_PREFIXES = (
    ".git/", "build/", "out/", "dist/", "_scratch/", ".superpowers/",
    "node_modules/", "__pycache__/",
)

FENCE_RE = re.compile(r"```sha256\s*\n(.*?)```", re.DOTALL)


def fail(msg: str) -> "None":
    print(f"package_release: {msg}", file=sys.stderr)
    raise SystemExit(1)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def safe_rel(path: Path, base: Path) -> str:
    return path.relative_to(base).as_posix()


def copy_file(src: Path, dst: Path) -> None:
    if not src.is_file():
        fail(f"缺少文件: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def write_text_lf(path: Path, text: str) -> None:
    """显式 LF：Windows 上 Path.write_text 默认会把 \\n 翻成 \\r\\n。"""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def app_runtime_files() -> List[Path]:
    out: List[Path] = []
    for p in sorted(APP_DIR.rglob("*")):
        if not p.is_file():
            continue
        if p.suffix not in (".ts", ".mjs"):
            continue
        rel = p.relative_to(APP_DIR)
        if "test" in rel.parts:
            continue
        if p.name.endswith("_test.ts"):
            continue
        if p.name in APP_EXCLUDES:
            continue
        out.append(p)
    return out


def stage_standard(version: str, engine: Path, launcher: Path, node_exe: Path,
                   node_license: Path, stage: Path,
                   ai_plan: Optional[Path] = None,
                   ai_onnx: Optional[Path] = None) -> None:
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    # 用户双击的是 launcher；engine 由 .cmd/更新器按名字拉起。
    copy_file(launcher, stage / "xflow.exe")
    copy_file(engine, stage / "xstreaming-engine.exe")
    copy_file(ROOT / "xflow.cmd", stage / "xflow.cmd")
    copy_file(ROOT / "README.md", stage / "README.md")
    copy_file(ROOT / "LICENSE", stage / "LICENSE")
    copy_file(ROOT / "THIRD_PARTY_NOTICES.md", stage / "THIRD_PARTY_NOTICES.md")
    write_text_lf(stage / "VERSION.txt", version + "\n")

    # AI 插帧随包发布（自 v1.0.0.1 起）：worker + 按目标 GPU 编译的 plan + ONNX（换卡
    # 用户用 ai/rebuild_plan.py 重编）。plan 只在编译它的同代 GPU 上可用；其他 GPU
    # 反序列化失败 → 引擎自动回退着色器插帧。
    if ai_plan is not None or ai_onnx is not None:
        if ai_plan is None or ai_onnx is None:
            fail("--ai-plan 与 --ai-onnx 必须成对给（四件套完整性校验要求两者都在）")
        # 引擎硬编码 plan 文件名、rebuild_plan.py 默认吃 onnx 文件名——名字必须与
        # engine_app.h / rebuild_plan.py 同步改，打包期就拦住改名只改一边的情况。
        if ai_plan.name != "rife_v46_fp16_ai.plan":
            fail(f"plan 文件名必须是 rife_v46_fp16_ai.plan（引擎硬编码），得到: {ai_plan.name}")
        if ai_onnx.name != "rife_v46.onnx":
            fail(f"onnx 文件名必须是 rife_v46.onnx（rebuild_plan.py 默认输入），得到: {ai_onnx.name}")
        if not ai_plan.is_file():
            fail(f"AI 模型 plan 不存在: {ai_plan}")
        copy_file(AI_WORKER_SRC, stage / "ai" / "worker" / "trt_worker.py")
        copy_file(ai_plan, stage / "ai" / "model" / ai_plan.name)
        if not ai_onnx.is_file():
            fail(f"AI 模型 onnx 不存在: {ai_onnx}")
        copy_file(ai_onnx, stage / "ai" / "model" / ai_onnx.name)
        copy_file(AI_REBUILD_SRC, stage / "ai" / "rebuild_plan.py")

    # README 里的界面截图是本地相对路径；随包带上，离线也能看。
    assets_dir = ROOT / "docs" / "assets"
    if assets_dir.is_dir():
        for p in sorted(assets_dir.glob("*.png")):
            copy_file(p, stage / "docs" / "assets" / p.name)

    for src in app_runtime_files():
        copy_file(src, stage / "app" / safe_rel(src, APP_DIR))
    copy_file(APP_DIR / "pick_app.ps1", stage / "app" / "pick_app.ps1")
    copy_file(APP_DIR / "create_shortcut.ps1", stage / "app" / "create_shortcut.ps1")
    copy_file(APP_DIR / "start.ps1", stage / "app" / "start.ps1")

    copy_file(node_exe, stage / "runtime" / "node.exe")
    copy_file(node_license, stage / "runtime" / "LICENSE.node.txt")

    # 更新器脚本在 C1 阶段加入；存在才打，不存在不阻塞首次打包。
    apply_ps1 = ROOT / "updater" / "apply.ps1"
    if apply_ps1.is_file():
        copy_file(apply_ps1, stage / "updater" / "apply.ps1")


def _find_xstreaming_root(extracted: Path) -> Tuple[Path, Path]:
    """在解压目录里找 XStreaming.exe；返回 (exe 所在目录, 许可文件)。"""
    exes = [p for p in extracted.rglob("XStreaming.exe") if p.is_file()]
    if not exes:
        fail("上游包解压后找不到 XStreaming.exe")
    exes.sort(key=lambda p: (len(p.parts), str(p).lower()))
    exe = exes[0]
    root = exe.parent
    licenses = sorted(
        (p for p in root.rglob("*") if p.is_file() and p.name.lower().startswith("license")),
        key=lambda p: (len(p.parts), str(p).lower()),
    )
    if not licenses:
        fail("上游包找不到 LICENSE 文件；完整包必须随包附上游许可")
    return root, licenses[0]


def _safe_extract(zf: zipfile.ZipFile, dest: Path) -> None:
    dest = dest.resolve()
    for name in zf.namelist():
        target = (dest / name).resolve()
        if target != dest and not str(target).startswith(str(dest) + os.sep):
            fail(f"上游 zip 包含路径穿越条目: {name}")
    zf.extractall(dest)


def stage_full(standard_stage: Path, xstreaming_zip: Path, full_stage: Path) -> None:
    if full_stage.exists():
        shutil.rmtree(full_stage)
    shutil.copytree(standard_stage, full_stage)

    with tempfile.TemporaryDirectory(prefix="xs-base-") as td:
        extracted = Path(td) / "base"
        extracted.mkdir()
        try:
            with zipfile.ZipFile(xstreaming_zip) as zf:
                _safe_extract(zf, extracted)
        except zipfile.BadZipFile as e:
            fail(f"上游包不是有效 zip: {e}")
        src_root, _license = _find_xstreaming_root(extracted)
        dst = full_stage / "XStreaming"
        shutil.copytree(src_root, dst)
        if not (dst / "XStreaming.exe").is_file():
            fail("完整包布局错误：XStreaming/XStreaming.exe 不存在")
        # 上游官方 win zip 只带 Electron/Chromium 许可，没带项目自己的 MIT 文本；
        # 代发二进制必须补上 Geocld 的版权声明。
        copy_file(ROOT / "tools" / "xstreaming_base_license.txt",
                  dst / "LICENSE.xstreaming.txt")


def write_zip(stage: Path, out_path: Path) -> None:
    if out_path.exists():
        out_path.unlink()
    files = sorted(p for p in stage.rglob("*") if p.is_file())
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED,
                         compresslevel=9) as zf:
        for p in files:
            arc = safe_rel(p, stage)
            info = zipfile.ZipInfo(arc, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = (0o100644 & 0xFFFF) << 16
            with p.open("rb") as src, zf.open(info, "w") as dst:
                shutil.copyfileobj(src, dst, 1 << 20)


def write_sums(zips: Sequence[Path], out_dir: Path, version: str) -> List[str]:
    lines = [f"{sha256_file(p)} *{p.name}" for p in zips]
    text = "\n".join(lines) + "\n"
    write_text_lf(out_dir / f"SHA256SUMS-{version}.txt", text)
    write_text_lf(out_dir / "SHA256SUMS.txt", text)
    return lines


def build_body(version: str, notes: Path, sums_lines: Sequence[str],
               out_dir: Path, require_notes: bool) -> None:
    if notes.is_file():
        body = notes.read_text(encoding="utf-8").rstrip()
    elif require_notes:
        fail(f"缺少发布说明: {notes}（CI 用 --require-notes，必须先提交 docs/releases/{version}.md）")
    else:
        body = f"v{version}\n\n(no release notes)"
    fence = "\n\n```sha256\n" + "\n".join(sums_lines) + "\n```\n"
    write_text_lf(out_dir / "release-body.md", body + fence)


def _bad_name(name: str) -> Optional[str]:
    low = name.lower().replace("\\", "/")
    if low.startswith("/") or re.match(r"^[a-z]:", low):
        return "绝对路径"
    if ".." in low.split("/"):
        return "路径穿越"
    if any(low.startswith(p) for p in FORBIDDEN_PREFIXES):
        return "禁止目录"
    base = low.rsplit("/", 1)[-1]
    if base in FORBIDDEN_BASENAMES or base.startswith("config.json."):
        return "config.json"
    # AI 模型是唯一获准入包的模型文件（自 v1.0.0.1 起随包发布）；其余目录仍禁 *.plan/*.onnx
    if low.startswith("ai/model/") and (base.endswith(".plan") or base.endswith(".onnx")):
        return None
    for pat in FORBIDDEN_GLOBS:
        if fnmatch.fnmatch(base, pat):
            return pat
    return None


def verify_zip(path: Path, version: str, full: bool) -> None:
    if not path.is_file():
        fail(f"缺少发布包: {path}")
    with zipfile.ZipFile(path) as zf:
        names = [n for n in zf.namelist() if not n.endswith("/")]
        seen: Set[str] = set()
        for n in names:
            if n in seen:
                fail(f"{path.name}: 重复条目 {n}")
            seen.add(n)
            bad = _bad_name(n)
            if bad:
                fail(f"{path.name}: 禁止条目 {n}（{bad}）")

        missing = sorted(STANDARD_REQUIRED - seen)
        if missing:
            fail(f"{path.name}: 缺少 {missing}")
        # AI 随包（自 v1.0.0.1 起）：允许不带（本机构建时没给 --ai-plan），
        # 但带了就必须完整——worker + plan + onnx + 重编脚本缺一不可（半套 AI 不如没有）。
        ai_entries = [n for n in seen if n.startswith("ai/")]
        if ai_entries:
            required_ai = ["ai/worker/trt_worker.py", "ai/rebuild_plan.py"]
            for req in required_ai:
                if req not in seen:
                    fail(f"{path.name}: ai/ 存在但缺少 {req}")
            if not any(n.startswith("ai/model/") and n.endswith(".plan") for n in ai_entries):
                fail(f"{path.name}: ai/ 存在但缺少 ai/model/*.plan")
            if not any(n.startswith("ai/model/") and n.endswith(".onnx") for n in ai_entries):
                fail(f"{path.name}: ai/ 存在但缺少 ai/model/*.onnx（换卡用户重编用）")
        if full:
            if "XStreaming/XStreaming.exe" not in seen:
                fail(f"{path.name}: 完整包缺少 XStreaming/XStreaming.exe")
            if "XStreaming/LICENSE.xstreaming.txt" not in seen:
                fail(f"{path.name}: 完整包缺少 XStreaming/LICENSE.xstreaming.txt")
            if not any(n.startswith("XStreaming/") and "license" in n.lower()
                       for n in seen if n != "XStreaming/LICENSE.xstreaming.txt"):
                fail(f"{path.name}: 完整包缺少上游 Electron/Chromium LICENSE")
        else:
            if any(n.startswith("XStreaming/") for n in seen):
                fail(f"{path.name}: 标准包不应包含 XStreaming/")

        if "VERSION.txt" in seen:
            got = zf.read("VERSION.txt").decode("utf-8").strip()
            if got != version:
                fail(f"{path.name}: VERSION.txt={got!r}，期望 {version!r}")


def verify_dist(out_dir: Path, version: str) -> None:
    standard = out_dir / f"xflow-{version}-win-x64.zip"
    full = out_dir / f"xflow-{version}-win-x64-full.zip"
    verify_zip(standard, version, full=False)
    if full.is_file():
        verify_zip(full, version, full=True)

    sums_path = out_dir / f"SHA256SUMS-{version}.txt"
    fixed_sums = out_dir / "SHA256SUMS.txt"
    for p in (sums_path, fixed_sums):
        if not p.is_file():
            fail(f"缺少校验和文件: {p}")
    sums_text = sums_path.read_text(encoding="utf-8")
    if sums_text != fixed_sums.read_text(encoding="utf-8"):
        fail("SHA256SUMS.txt 与带版本号文件内容不一致")

    expected = {standard.name: sha256_file(standard)}
    if full.is_file():
        expected[full.name] = sha256_file(full)
    parsed: Dict[str, str] = {}
    for line in sums_text.splitlines():
        m = re.match(r"^([0-9a-f]{64}) \*(.+)$", line)
        if not m:
            fail(f"校验和行格式错误: {line!r}")
        parsed[m.group(2)] = m.group(1)
    if parsed != expected:
        fail("校验和与 zip 实际哈希不一致")

    body = (out_dir / "release-body.md").read_text(encoding="utf-8")
    fences = FENCE_RE.findall(body)
    if not fences:
        fail("release-body.md 缺少 ```sha256 围栏")
    fence_lines = [ln.strip() for ln in fences[-1].strip().splitlines() if ln.strip()]
    if fence_lines != sums_text.strip().splitlines():
        fail("release-body.md 围栏与 SHA256SUMS 不一致")

    print(f"package_release: 验证通过（{version}）")


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True)
    ap.add_argument("--engine")
    ap.add_argument("--launcher")
    ap.add_argument("--node-exe")
    ap.add_argument("--node-license")
    ap.add_argument("--ai-plan", help="AI 插帧模型 plan（随包打进 ai/model/；不给则包内无 AI）")
    ap.add_argument("--ai-onnx", help="AI 插帧 ONNX（随包带上，换卡用户用 ai/rebuild_plan.py 重编）")
    ap.add_argument("--xstreaming-zip")
    ap.add_argument("--out", default="dist")
    ap.add_argument("--notes")
    ap.add_argument("--require-notes", action="store_true")
    ap.add_argument("--verify", metavar="DIR")
    ap.add_argument("--skip-full", action="store_true")
    return ap.parse_args()


def main() -> int:
    args = parse_args()
    out_dir = Path(args.verify) if args.verify else Path(args.out)
    if args.verify:
        verify_dist(out_dir.resolve(), args.version)
        return 0

    if not args.engine or not args.launcher or not args.node_exe or not args.node_license:
        fail("打包需要 --engine / --launcher / --node-exe / --node-license")
    out_dir.mkdir(parents=True, exist_ok=True)
    notes = Path(args.notes) if args.notes else ROOT / "docs" / "releases" / f"{args.version}.md"
    standard_zip = out_dir / f"xflow-{args.version}-win-x64.zip"
    full_zip = out_dir / f"xflow-{args.version}-win-x64-full.zip"
    # 清掉上一次的同类产物，避免 --skip-full 时旧完整包混进本次校验。
    for stale in (standard_zip, full_zip,
                  out_dir / f"SHA256SUMS-{args.version}.txt",
                  out_dir / "SHA256SUMS.txt",
                  out_dir / "release-body.md"):
        if stale.exists():
            stale.unlink()

    with tempfile.TemporaryDirectory(prefix="xs-pkg-") as td:
        tmp = Path(td)
        standard_stage = tmp / "standard"
        stage_standard(args.version, Path(args.engine), Path(args.launcher),
                       Path(args.node_exe), Path(args.node_license), standard_stage,
                       ai_plan=Path(args.ai_plan) if args.ai_plan else None,
                       ai_onnx=Path(args.ai_onnx) if args.ai_onnx else None)
        write_zip(standard_stage, standard_zip)
        zips = [standard_zip]

        if args.xstreaming_zip and not args.skip_full:
            full_stage = tmp / "full"
            stage_full(standard_stage, Path(args.xstreaming_zip), full_stage)
            write_zip(full_stage, full_zip)
            zips.append(full_zip)

    sums = write_sums(zips, out_dir, args.version)
    build_body(args.version, notes, sums, out_dir, args.require_notes)
    verify_dist(out_dir.resolve(), args.version)
    for z in zips:
        print(f"  {z.name}  {z.stat().st_size} bytes  {sha256_file(z)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
