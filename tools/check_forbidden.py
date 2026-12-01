#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""红线扫描：秘密、用户数据、二进制、NVIDIA SDK 文件不入仓库。

文件名黑名单 + 内容扫描（真实用户路径/邮箱/令牌 + .json 令牌键名）。
退出码：0 干净 / 1 有违禁 / 2 用法或内部错误。

用法:
  python tools/check_forbidden.py                  # 扫描仓库根（工作树）
  python tools/check_forbidden.py --path DIR       # 扫描指定目录
  python tools/check_forbidden.py --tracked-only   # 只扫 git tracked（CI 用）
  python tools/check_forbidden.py --history        # 扫提交消息与历史新增行
  python tools/check_forbidden.py --self-test
"""
from __future__ import annotations

import argparse
import fnmatch
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Iterable, List, Optional, Tuple

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")

# 文件名黑名单（fnmatch，大小写不敏感；匹配路径任意一层）
FILENAME_PATTERNS = [
    # 应用配置与令牌（config.json 存账户令牌，绝不入库）
    "config.json",
    "config.json.*",
    "app-path.txt",
    "*.token",
    "*.session",
    "*.key",
    "*.pfx",
    "*.p12",
    # 二进制与编译产物：仓库里只许有源码，发布走 CI artifact/Release
    "*.exe", "*.dll", "*.pdb", "*.obj", "*.lib", "*.ilk", "*.cso", "*.asar",
    # 模型/数据/录制/发布包
    "*.onnx", "*.engine", "*.trt", "*.plan", "*.pt", "*.pth",
    "*.zip", "*.7z", "*.rar", "*.mp4", "*.mkv", "*.bmp",
    # 日志/崩溃转储：体积大且可能含用户数据
    "*.log", "*.dmp", "*.mdmp", "*.etl", "*.trace",
    # NVIDIA SDK 头文件/二进制（NVOFA 接口在本仓库必须自声明）
    "nvopticalflow*", "nvofapi*", "nvapi*", "nvngx*",
]

# .json 里的令牌键名（抓"config.json 改名逃逸"）
CONTENT_TOKEN_RE = re.compile(
    r'"\s*(?:accessToken|refreshToken|userToken|gameToken|streamToken'
    r'|gameStreamToken|authorizationToken|srToken)"\s*:',
    re.IGNORECASE)

# 通用秘密值（gitleaks 是主扫描；这里做本地兜底）
PRIVATE_KEY_RE = re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----")
JWT_RE = re.compile(r"\beyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}\b")
GITHUB_TOKEN_RE = re.compile(r"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{36,}\b")
GITHUB_PAT_RE = re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b")
AWS_KEY_RE = re.compile(r"\bAKIA[0-9A-Z]{16}\b")

# 真实用户路径：允许 <user>/%USERNAME%/Public/Default 等占位
REAL_USER_PATH_RE = re.compile(
    r'(?i)\b[A-Z]:\\Users\\(?!<user>|%USERNAME%|Public\\|Default\\|Default User\\|All Users\\)'
    r'[^\\\s"<>|]+')
POSIX_HOME_RE = re.compile(r'(?i)(?<![\w.])/(?:home|Users)/(?!<user>|shared/)[^/\s"<>]+')

# 任意盘符的本机绝对路径（捕获 E:/...、D:\... 等；标准系统目录/占位符除外）
ABS_PATH_RE = re.compile(r'(?i)(?<![\w])[A-Z]:[\\/][^\s"<>|]+')
ABS_ALLOW_PREFIXES = (
    r'c:\program', r'c:\windows', r'c:\programdata',
    r'c:\users\<user>', r'c:\users\%username%', r'c:\users\public',
    r'c:\users\default', r'c:\users\all',
    r'c:\tmp', r'c:\path', r'd:\path',
)

def abs_path_allowed(path: str) -> bool:
    low = path.lower().replace('/', '\\')
    if '\\users\\' in low:
        return True  # 用户目录由 REAL_USER_PATH_RE 按占位符规则判断
    return any(low.startswith(p) for p in ABS_ALLOW_PREFIXES)

EMAIL_RE = re.compile(r"(?i)\b[A-Z0-9._%+-]+@[A-Z0-9.-]+\.[A-Z]{2,}\b")
EMAIL_ALLOW_DOMAINS = {
    "example.com", "example.org", "example.net", "invalid",
    "users.noreply.github.com",
}
# 第三方许可证里必须保留的版权邮箱（Geocld 的 MIT 声明）
EMAIL_ALLOW_EXACT = {"lijiahao5372@gmail.com"}

# .json 内容扫描的豁免（工程元文件，不含运行时令牌）
JSON_EXEMPT = {"package-lock.json", "yarn.lock", "components.json"}

SKIP_DIRS = {
    ".git", "build", "out", "dist", "release", "pkg", "zig-cache",
    "zig-local-cache", "zig-out", "node_modules", "__pycache__", ".vs",
    ".vscode", ".superpowers", ".cache", ".idea",
    "xstreaming-base", "runtime-tmp", "node-runtime",
}

CONTENT_EXEMPT = {"tools/check_forbidden.py"}  # 自测里种的假路径/假令牌

BINARY_SUFFIXES = {
    ".exe", ".dll", ".pdb", ".obj", ".lib", ".ilk", ".cso", ".asar",
    ".png", ".jpg", ".jpeg", ".gif", ".ico", ".zip", ".7z", ".rar",
    ".onnx", ".engine", ".trt", ".plan", ".pt", ".pth", ".mp4", ".mkv",
    ".bmp", ".dmp", ".etl", ".trace", ".woff", ".woff2", ".ttf",
}


def match_forbidden_name(name: str) -> Optional[str]:
    low = name.lower()
    for pat in FILENAME_PATTERNS:
        if fnmatch.fnmatchcase(low, pat.lower()):
            return pat
    return None


def email_allowed(addr: str) -> bool:
    low = addr.lower()
    if low in EMAIL_ALLOW_EXACT:
        return True
    domain = low.rsplit("@", 1)[-1]
    return any(domain == d or domain.endswith("." + d) for d in EMAIL_ALLOW_DOMAINS)


def text_hits(text: str) -> List[str]:
    hits: List[str] = []
    if PRIVATE_KEY_RE.search(text):
        hits.append("私钥块")
    if JWT_RE.search(text):
        hits.append("JWT")
    if GITHUB_TOKEN_RE.search(text) or GITHUB_PAT_RE.search(text):
        hits.append("GitHub token")
    if AWS_KEY_RE.search(text):
        hits.append("AWS access key")
    if REAL_USER_PATH_RE.search(text):
        hits.append('真实用户路径（已隐藏）')
    if POSIX_HOME_RE.search(text):
        hits.append('个人主目录路径（已隐藏）')
    for m in ABS_PATH_RE.finditer(text):
        if abs_path_allowed(m.group(0)):
            continue
        hits.append('本机绝对路径（已隐藏）')
        break
    for m in EMAIL_RE.finditer(text):
        if not email_allowed(m.group(0)):
            hits.append('非允许邮箱（已隐藏）')
            break
    return hits


def scan_text_file(path: Path, rel: str) -> List[str]:
    hits: List[str] = []
    try:
        raw = path.read_bytes()
    except OSError as e:
        return [f"{rel}  (无法读取: {e})"]
    if b"\0" in raw[:4096]:
        return hits
    text = raw.decode("utf-8", errors="ignore")
    for h in text_hits(text):
        hits.append(f"{rel}  (内容: {h})")
    if path.suffix.lower() == ".json" and path.name not in JSON_EXEMPT:
        if CONTENT_TOKEN_RE.search(text):
            hits.append(f"{rel}  (内容含令牌键名)")
    return hits


def iter_worktree(root: Path) -> Iterable[Path]:
    for path in sorted(root.rglob("*")):
        if any(part in SKIP_DIRS for part in path.relative_to(root).parts):
            continue
        if path.is_file():
            yield path


def iter_tracked(root: Path) -> Iterable[Path]:
    proc = subprocess.run(["git", "-C", str(root), "ls-files", "-z"],
                          capture_output=True)
    if proc.returncode != 0:
        print("git ls-files 失败（--tracked-only 需要 git 仓库）", file=sys.stderr)
        raise SystemExit(2)
    for raw in proc.stdout.split(b"\0"):
        if not raw:
            continue
        rel = raw.decode("utf-8", errors="surrogateescape")
        p = root / rel
        if p.is_file():
            yield p


def scan_paths(root: Path, paths: Iterable[Path]) -> List[str]:
    hits: List[str] = []
    for path in paths:
        rel = path.relative_to(root).as_posix()
        pat = match_forbidden_name(path.name)
        if pat:
            hits.append(f"{rel}  (命中文件名黑名单: {pat})")
            continue
        if path.suffix.lower() in BINARY_SUFFIXES:
            continue
        if rel in CONTENT_EXEMPT:
            continue
        hits.extend(scan_text_file(path, rel))
    return hits


def scan_history(root: Path) -> List[str]:
    """扫提交消息 + 历史新增行；删除文件曾经的新增行也会被看到。"""
    hits: List[str] = []
    proc = subprocess.run(["git", "-C", str(root), "log", "--all", "-p", "--no-color"],
                          capture_output=True)
    if proc.returncode != 0:
        print("git log 失败（--history 需要 git 仓库）", file=sys.stderr)
        raise SystemExit(2)
    text = proc.stdout.decode("utf-8", errors="ignore")
    commit = "?"
    for line in text.splitlines():
        if line.startswith("commit "):
            commit = line.split()[1][:12]
            continue
        if line.startswith("+") and not line.startswith("+++"):
            body = line[1:]
            for h in text_hits(body):
                hits.append(f"history:{commit}  (新增行: {h})")
    # 提交消息单独扫
    msg = subprocess.run(["git", "-C", str(root), "log", "--all", "--format=%H%x00%B"],
                         capture_output=True)
    if msg.returncode == 0:
        parts = msg.stdout.decode("utf-8", errors="ignore").split("\0")
        for i in range(0, len(parts) - 1, 2):
            commit = parts[i][:12]
            for h in text_hits(parts[i + 1]):
                hits.append(f"history:{commit}  (提交消息: {h})")
    return hits


# ---------------- 自测 ----------------

def self_test() -> int:
    failures: List[str] = []
    base = Path(tempfile.mkdtemp(prefix="xs-forbidden-test-"))
    try:
        clean = base / "clean"
        (clean / "src").mkdir(parents=True)
        (clean / "src" / "main.cpp").write_text("int main(){return 0;}\n")
        (clean / "package.json").write_text('{"name":"x"}\n')
        (clean / "placeholder.md").write_text("C:\\Users\\<user>\\AppData and user@example.com\n")

        dirty = base / "dirty"
        plants = {
            "config.json": "{}",
            "sub/nvofapi.h": "// NVIDIA SDK header",
            "libfoo.dll": "MZ",
            "run.log": "log",
            "app.asar": "blob",
            "key.token": "secret",
            "data.json": '{"accessToken": "abc"}',
            "paths.md": "real home: C:\\Users\\" + "alice\\Desktop\n",
            "mail.md": "contact " + "realperson" + "@" + "private-domain.test\n",
            "token.txt": "ghp_" + "A1b2C3d4E5f6G7h8I9j0K1l2M3n4O5p6Q7r8\n",
        }
        for rel, content in plants.items():
            p = dirty / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        (dirty / "package-lock.json").write_text('{"accessToken": "abc"}')

        clean_hits = scan_paths(clean, iter_worktree(clean))
        if clean_hits:
            failures.append(f"干净目录误报: {clean_hits}")
        dirty_hits = scan_paths(dirty, iter_worktree(dirty))
        hit_names = {h.split()[0] for h in dirty_hits}
        expect = set(plants) - {"package-lock.json"}
        missing = expect - hit_names
        if missing:
            failures.append(f"漏报: {sorted(missing)}")
        if "package-lock.json" in hit_names:
            failures.append("豁免失效: package-lock.json 不应命中")

        (dirty / ".git").mkdir(exist_ok=True)
        (dirty / ".git" / "leak.log").write_text("x")
        if any(".git" in h for h in scan_paths(dirty, iter_worktree(dirty))):
            failures.append("SKIP_DIRS 失效: .git 未被跳过")
    finally:
        shutil.rmtree(base, ignore_errors=True)

    if failures:
        for f in failures:
            print(f"SELF-TEST FAIL: {f}", file=sys.stderr)
        return 1
    print("check_forbidden self-test: 全部通过（5 组用例 + 路径/邮箱/令牌）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--path", help="扫描目录（默认仓库根）")
    ap.add_argument("--tracked-only", action="store_true", help="只扫 git tracked")
    ap.add_argument("--history", action="store_true", help="扫提交消息与历史新增行")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    root = Path(args.path).resolve() if args.path else Path(__file__).resolve().parent.parent
    if not root.is_dir():
        print(f"目录不存在: {root}", file=sys.stderr)
        return 2

    hits = scan_paths(root, iter_tracked(root) if args.tracked_only else iter_worktree(root))
    if args.history:
        hits.extend(scan_history(root))

    if hits:
        print(f"红线扫描：{len(hits)} 处违禁，禁止合并/发布：", file=sys.stderr)
        for h in hits:
            print(f"  {h}", file=sys.stderr)
        return 1
    print(f"红线扫描：干净（{root}）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
