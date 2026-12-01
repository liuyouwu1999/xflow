#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""本机无 MSVC 时的本地构建：zig c++ 工具链。

规范构建 = CI 的 CMake（MSVC 主 + clang-cl 交叉验证）。本脚本只在本地跑，
用与 CMake 完全一致的源码发现规则（engine/src/**/*.cpp 递归 glob）和
同一组警告开关（-Wall -Wextra -Werror），保证本地绿 = CI 绿。

用法: python tools/build_local.py --zig <zig.exe 路径> [--debug] [--no-run] [--synth-test]
"""
from __future__ import annotations

import argparse
import subprocess
import sys

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
ENGINE = REPO / "engine"
OUT = REPO / "build" / "local"

# 与 engine/CMakeLists.txt 的 target_link_libraries 保持一致
LIBS = ["user32", "gdi32", "dxgi", "d3d11", "d3d12", "advapi32",
        "dwmapi", "winmm", "avrt", "ole32", "oleaut32"]
DEFINES = ["UNICODE", "_UNICODE"]


def engine_sources() -> list[Path]:
    return sorted(p for p in (ENGINE / "src").rglob("*.cpp"))


def zig_compile(zig: Path, out_exe: Path, sources: list[Path], optimize: str) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    cmd = [str(zig), "c++", "-target", "x86_64-windows-gnu",
           f"-std=c++20", *optimize.split(), "-static",
           "-Wall", "-Wextra", "-Werror"]
    cmd += [f"-D{d}" for d in DEFINES]
    cmd += [f"-include{REPO / 'engine' / 'src' / 'common' / 'platform.h'}"]
    cmd += [f"-I{ENGINE / 'src'}", f"-I{OUT}"]
    cmd += [str(s) for s in sources]
    cmd += [f"-l{l}" for l in LIBS]
    cmd += ["-o", str(out_exe)]
    print("[build]", " ".join(cmd))
    subprocess.run(cmd, check=True)


def find_fxc() -> str | None:
    """与 CMake 同规则的 fxc 发现：Windows SDK bins（版本号最高）。"""
    import glob
    import os
    sdk = os.environ.get("WindowsSdkDir", "C:/Program Files (x86)/Windows Kits/10")
    bins = sorted(glob.glob(str(Path(sdk) / "bin" / "*" / "x64" / "fxc.exe")), reverse=True)
    if not bins:
        return None
    return bins[0]


def find_dxc() -> str | None:
    """与 CMake 同规则的 dxc 发现：env DXC_DIR → Windows SDK bins。"""
    import glob
    import os
    env_dir = os.environ.get("DXC_DIR")
    if env_dir:
        cand = Path(env_dir) / "dxc.exe"
        if cand.is_file():
            return str(cand)
    sdk = os.environ.get("WindowsSdkDir", "C:/Program Files (x86)/Windows Kits/10/")
    versions = sorted(glob.glob(str(Path(sdk) / "bin" / "*")), reverse=True)
    for v in versions:
        cand = Path(v) / "x64" / "dxc.exe"
        if cand.is_file():
            return str(cand)
    return None


def build_shaders(out_dir: Path) -> None:
    """engine/shaders/*.hlsl → build/<cfg>/shaders/<name>.h（bin2h，与 CI 同链）。"""
    hlsls = sorted((ENGINE / "shaders").glob("*.hlsl"))
    if not hlsls:
        return
    fxc = find_fxc()
    if not fxc:
        print("[error] 有 .hlsl 但找不到 fxc.exe（Windows SDK 自带）", file=sys.stderr)
        sys.exit(2)
    shader_dir = out_dir / "shaders"
    shader_dir.mkdir(parents=True, exist_ok=True)
    for hlsl in hlsls:
        name = hlsl.stem
        cso = shader_dir / f"{name}.cso"
        hdr = shader_dir / f"{name}.h"
        # fxc cs_5_0（DXBC）：架构偏差 #3——合成转 D3D11 compute；SM5 动态资源数组索引
        subprocess.run([fxc, "-nologo", "-T", "cs_5_0", "-E", "main",
                        "-Fo", str(cso), str(hlsl)], check=True)
        subprocess.run([sys.executable, str(REPO / "tools" / "bin2h.py"),
                        str(cso), str(hdr), name], check=True)
        print(f"[shader] {name} -> {hdr}")


def copy_ai_worker(out_dir: Path) -> None:
    """AI 插帧 worker（R2）：脚本拷进 build/local/ai/worker/（引擎 exe 同级 ai/ 布局）。
    plan/运行库由 tools/fetch_ai_runtime.py 落位；二进制一律不入仓库。"""
    src = ENGINE / "ai_worker" / "trt_worker.py"
    if not src.is_file():
        return
    dst = out_dir / "ai" / "worker" / "trt_worker.py"
    dst.parent.mkdir(parents=True, exist_ok=True)
    import shutil
    shutil.copy2(src, dst)
    print(f"[ai-worker] {dst}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--zig", required=True, help="zig.exe 完整路径")
    ap.add_argument("--debug", action="store_true",
                    help="-Og -g 而非 -O3（带 PDB：崩溃现场落盘能给出函数+行号）")
    ap.add_argument("--no-run", action="store_true", help="只编译不跑自检")
    ap.add_argument("--synth-test", action="store_true",
                    help="编译并运行 GPU 回归测试（合成着色器 + 锐化只锐化亮度；需要显卡；不进 CI）")
    args = ap.parse_args()

    zig = Path(args.zig)
    if not zig.is_file():
        print(f"zig 不存在: {zig}", file=sys.stderr)
        return 2

    src = engine_sources()
    if not src:
        print("engine/src 下没有 .cpp", file=sys.stderr)
        return 2
    build_shaders(OUT)
    copy_ai_worker(OUT)

    opt = "-Og -g" if args.debug else "-O3"
    exe = OUT / "xstreaming-engine.exe"
    tests = OUT / "engine-tests.exe"
    zig_compile(zig, exe, src, opt)
    zig_compile(zig, tests, [ENGINE / "tests" / "test_main.cpp"], "-Og")

    if args.synth_test:
        # 合成着色器回归测试：真实 GPU + 刚构建的 shaders/synth.h（静止内容必须逐像素原样输出）
        synth = OUT / "synth-identity-test.exe"
        zig_compile(zig, synth, [ENGINE / "tests" / "synth_identity_test.cpp"], "-Og")
        print("[gpu-test] synth_identity_test")
        subprocess.run([str(synth)], check=True)
        # 锐化回归测试：只锐化亮度时色度必须逐像素不变；原版 RCAS 在彩色台阶上会改色度（对照）
        rcas = OUT / "rcas-luma-test.exe"
        zig_compile(zig, rcas, [ENGINE / "tests" / "rcas_luma_test.cpp"], "-Og")
        print("[gpu-test] rcas_luma_test")
        subprocess.run([str(rcas)], check=True)
        # 影调增强回归：关档逐像素、饱和亮度守恒、S 曲线单调、高光只动亮区
        tone = OUT / "tone-test.exe"
        zig_compile(zig, tone, [ENGINE / "tests" / "tone_test.cpp"], "-Og")
        print("[gpu-test] tone_test")
        subprocess.run([str(tone)], check=True)
        # HDR 反色调映射回归：PQ 锚点/单调/膝点连续/色相保持
        hdr = OUT / "hdr-test.exe"
        zig_compile(zig, hdr, [ENGINE / "tests" / "hdr_test.cpp"], "-Og")
        print("[gpu-test] hdr_test")
        subprocess.run([str(hdr)], check=True)

    if args.no_run:
        return 0

    print("[test] engine-tests")
    subprocess.run([str(tests)], check=True)
    print("[self-test] xstreaming-engine --self-test")
    subprocess.run([str(exe), "--self-test"], check=True)
    print("[probe] 遥测契约字符串逐键验证")
    probe = REPO / "tools" / "check_telemetry_keys.py"
    subprocess.run([sys.executable, str(probe), str(exe)], check=True)
    print("build_local: 全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
