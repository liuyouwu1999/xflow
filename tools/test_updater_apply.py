#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""updater/apply.ps1 的隔离演练：在临时目录里 dry-run / 注入失败回滚 / 正常替换。
不碰真实安装目录，不启动应用；只验证脚本的文件操作与状态收口。

用法:
  python tools/test_updater_apply.py --zip dist/xflow-1.0.0.0-win-x64.zip
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent.parent
APPLY = ROOT / "updater" / "apply.ps1"
NEW_VERSION = "1.0.0.0"  # 运行时从 zip 的 VERSION.txt 读取
OLD_VERSION = "0.0.0.1"


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def write_json(path: Path, obj: object) -> None:
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def make_request(base: Path, install: Path, zp: Path, dry: bool) -> Path:
    req = {
        "schema": 1,
        "requestId": "test-request",
        "installDir": str(install),
        "zipPath": str(zp),
        "expectedSha256": sha256(zp),
        "version": NEW_VERSION,
        "oldVersion": OLD_VERSION,
        "launcherPid": 999999,
        "enginePid": None,
        "launcherCmd": str(install / "no-such-launcher.cmd"),
        "appExe": "",
        "statePath": str(base / "update-state.json"),
        "backupDir": str(base / "backup"),
        "logPath": str(base / "logs" / "update.log"),
        "dryRun": dry,
    }
    path = base / "request.json"
    write_json(path, req)
    return path


def run_apply(req: Path, *extra: str) -> subprocess.CompletedProcess:
    cmd = [
        "powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(APPLY), "-RequestFile", str(req), *extra,
    ]
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def dump(base: Path, install: Path, r: subprocess.CompletedProcess) -> None:
    print("stdout:", r.stdout, file=sys.stderr)
    print("stderr:", r.stderr, file=sys.stderr)
    log = base / "logs" / "update.log"
    if log.is_file():
        print("--- update.log ---", file=sys.stderr)
        print(log.read_text(encoding="utf-8-sig", errors="replace"), file=sys.stderr)
    print("install:", sorted(p.name for p in install.iterdir()), file=sys.stderr)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--zip", required=True)
    args = ap.parse_args()
    zp = Path(args.zip).resolve()
    if not zp.is_file():
        print(f"zip 不存在: {zp}", file=sys.stderr)
        return 2
    if not APPLY.is_file():
        print(f"apply.ps1 不存在: {APPLY}", file=sys.stderr)
        return 2
    # Windows PowerShell 5.1 把无 BOM 的脚本按系统 ANSI 代码页读（中文系统 = GBK）：脚本里出现中文时
    # 行尾的半个字会吞掉换行，把下一句并进注释（2026-12-05 实测）。这个文件必须保持纯 ASCII
    if any(b > 0x7F for b in APPLY.read_bytes()):
        print("apply.ps1 含非 ASCII 字符：PowerShell 5.1 按 ANSI 读无 BOM 脚本会解析错位，注释请用英文",
              file=sys.stderr)
        return 2

    global NEW_VERSION, OLD_VERSION
    with zipfile.ZipFile(zp) as zf:
        NEW_VERSION = zf.read("VERSION.txt").decode("utf-8").strip()
    if not NEW_VERSION:
        raise SystemExit("zip 里的 VERSION.txt 为空")
    OLD_VERSION = "0.0.0.1" if NEW_VERSION != "0.0.0.1" else "0.0.0.2"

    base = Path(tempfile.mkdtemp(prefix="xs-apply-test-"))
    install = base / "install"
    try:
        install.mkdir()
        with zipfile.ZipFile(zp) as zf:
            zf.extractall(install)
        (install / "VERSION.txt").write_text(OLD_VERSION + "\n", encoding="utf-8")
        (install / "XStreaming").mkdir()
        (install / "XStreaming" / "keep.txt").write_text("keep me\n", encoding="utf-8")
        # 老安装里的 AI 插帧目录（功能已下线）：回滚时必须原样保留，正常替换后必须清掉
        stale_ai = install / "ai" / "model"
        stale_ai.mkdir(parents=True)
        (stale_ai / "stale.plan").write_text("stale\n", encoding="utf-8")
        state = {
            "schema": 1,
            "lastAutoCheckAt": 0,
            "download": None,
            "pending": {
                "tag": "v" + NEW_VERSION,
                "assetName": zp.name,
                "file": str(zp),
                "sha256": sha256(zp),
                "verifiedAt": 1,
            },
            "apply": None,
        }
        write_json(base / "update-state.json", state)

        # 1) dry-run：只验证，不改文件
        r = run_apply(make_request(base, install, zp, True), "-DryRun")
        if r.returncode != 0:
            dump(base, install, r)
            raise SystemExit(f"dry-run 失败: {r.returncode}")
        if (install / "VERSION.txt").read_text(encoding="utf-8").strip() != OLD_VERSION:
            raise SystemExit("dry-run 改了 VERSION.txt")
        if any(install.glob(".staging-*")):
            raise SystemExit("dry-run 留下了 staging")

        # 2) swap 前注入失败 → 必须回滚
        r = run_apply(make_request(base, install, zp, False), "-TestFailAtSwap")
        if r.returncode == 0:
            dump(base, install, r)
            raise SystemExit("TestFailAtSwap 没有失败")
        if (install / "VERSION.txt").read_text(encoding="utf-8").strip() != OLD_VERSION:
            raise SystemExit("回滚后 VERSION.txt 不是旧版本")
        if not (install / "XStreaming" / "keep.txt").is_file():
            raise SystemExit("回滚丢了 XStreaming/")
        if not (install / "ai" / "model" / "stale.plan").is_file():
            raise SystemExit("回滚丢了老安装的 ai/")
        st = json.loads((base / "update-state.json").read_text(encoding="utf-8-sig"))
        if st.get("pending") is None:
            raise SystemExit("回滚不应清掉待装 pending")
        if st.get("apply") is not None:
            raise SystemExit("回滚后 apply 应为 null")

        # 3) 正常替换
        r = run_apply(make_request(base, install, zp, False))
        if r.returncode != 0:
            dump(base, install, r)
            raise SystemExit(f"正常替换失败: {r.returncode}")
        if (install / "VERSION.txt").read_text(encoding="utf-8").strip() != NEW_VERSION:
            raise SystemExit("替换后 VERSION.txt 不是新版本")
        if not (install / "xflow.exe").is_file():
            raise SystemExit("替换后缺少用户入口 xflow.exe")
        if not (install / "xstreaming-engine.exe").is_file():
            raise SystemExit("替换后缺少引擎 xstreaming-engine.exe")
        if not (install / "XStreaming" / "keep.txt").is_file():
            raise SystemExit("替换丢了 XStreaming/")
        # AI 插帧已下线：新包不带 ai/ → 老安装的 ai/ 被清掉。
        # 旧式包（带 ai/）→ 整目录换新，陈旧文件不残留
        if (install / "ai" / "model" / "stale.plan").exists():
            raise SystemExit("替换后老安装的 ai/ 残留")
        with zipfile.ZipFile(zp) as zf:
            has_ai = any(n.startswith("ai/") for n in zf.namelist())
        if has_ai:
            if not (install / "ai" / "worker" / "trt_worker.py").is_file():
                raise SystemExit("替换丢了 ai/（旧式包随带）")
        elif (install / "ai").exists():
            raise SystemExit("新包不带 ai/，但老安装的 ai/ 没被清掉")
        st = json.loads((base / "update-state.json").read_text(encoding="utf-8-sig"))
        if st.get("pending") is not None or st.get("download") is not None:
            raise SystemExit("成功后 pending/download 未清")
        if (st.get("apply") or {}).get("phase") != "done":
            raise SystemExit("成功后 apply.phase 不是 done")
        if any(install.glob(".staging-*")):
            raise SystemExit("成功后 staging 未清理")

        # 4) 中断恢复：apply.phase=backed_up + 备份存在 → -Recover 还原
        rec = base / "recover-install"
        rec_bak = base / "recover-backup"
        shutil.copytree(install, rec)
        shutil.copytree(install, rec_bak)
        manifest_files = []
        for p in rec_bak.rglob("*"):
            if p.is_file() and p.name != "manifest.json":
                manifest_files.append({
                    "path": str(p.relative_to(rec_bak)).replace("\\", "/"),
                    "sha256": sha256(p),
                })
        write_json(rec_bak / "manifest.json", {"files": manifest_files})
        (rec / "VERSION.txt").write_text("broken\n", encoding="utf-8")
        (rec / "app" / "launch.mjs").unlink()
        rec_state = {
            "schema": 1, "lastAutoCheckAt": 0, "download": None,
            "pending": None,
            "apply": {"phase": "backed_up", "requestId": "recover-test", "backupDir": str(rec_bak)},
        }
        rec_state_path = base / "recover-state.json"
        write_json(rec_state_path, rec_state)
        r = subprocess.run([
            "powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(APPLY), "-Recover", "-InstallDir", str(rec),
            "-StatePath", str(rec_state_path), "-LogPath", str(base / "logs" / "recover.log"),
        ], capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode != 0:
            print("stdout:", r.stdout, file=sys.stderr)
            print("stderr:", r.stderr, file=sys.stderr)
            raise SystemExit(f"recover 失败: {r.returncode}")
        if (rec / "VERSION.txt").read_text(encoding="utf-8").strip() != NEW_VERSION:
            raise SystemExit("recover 后 VERSION.txt 不对")
        if not (rec / "app" / "launch.mjs").is_file():
            raise SystemExit("recover 后 app/launch.mjs 没回来")
        rst = json.loads(rec_state_path.read_text(encoding="utf-8-sig"))
        if rst.get("apply") is not None:
            raise SystemExit("recover 后 apply 应为 null")

        print("test_updater_apply: dry-run / 回滚 / 正常替换 / 中断恢复 全部通过")
        return 0
    finally:
        shutil.rmtree(base, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
