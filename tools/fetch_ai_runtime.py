#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AI 插帧（R1 TensorRT 路线）构建期/部署期资源准备。

产物全部落 build/local/ai/（已 gitignore；NVIDIA SDK/DLL 与模型文件一律不入仓库）：
  ai/trt/nvinfer_11.dll + cudart64_12.dll      —— 运行库（引擎动态加载）
  ai/trt/cuda_shim/cuda_runtime_api.h          —— TRT 头的最小 shim（只有两个不透明类型）
  ai/trt/include/NvInfer*.h                    —— 构建期头文件（版本必须与 DLL 匹配）
  ai/model/rife_v46.onnx                       —— 模型（MIT，Practical-RIFE v4.6，export_rife_onnx.py 产出）
  ai/model/rife_v46_fp16_ai.plan               —— 按本机 GPU 生成的推理引擎（一次性 35s~2min）

用法：python tools/fetch_ai_runtime.py [--onnx 路径] [--aiW 960] [--aiH 512]
  --plan-only 只重新生成 plan；--dll-only 只准备运行库与头文件。
依赖：pip 包 tensorrt-cu12-libs / tensorrt-cu12-bindings / nvidia-cuda-runtime /
  nvidia-cuda-nvrtc（pypi.nvidia.com 公开可下）；plan 生成还需要 cupy。
真实 CUDA 头不需要：TRT 头只引用两个不透明类型（cudaStream_t/cudaEvent_t，
见 cuda_shim），CUDA API 全部经 cuda_abi.h 手写声明动态解析（CI 无 CUDA 也能编译）。

模型（2026-12-02 起）：v4.25-lite → v4.6。官方只发 PyTorch 权重，ONNX 由
tools/export_rife_onnx.py 一次性导出（torch/onnx 仅模型准备期需要）。
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import urllib.request

sys.stdout.reconfigure(encoding="utf-8")
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
AI = REPO / "build" / "local" / "ai"
TRT_DIR = AI / "trt"
MODEL_DIR = AI / "model"
HEADERS = ["NvInfer.h", "NvInferRuntime.h", "NvInferRuntimeCommon.h",
           "NvInferImpl.h", "NvInferRuntimePlugin.h", "NvInferPluginUtils.h",
           "NvInferVersion.h", "NvInferLegacyDims.h", "NvInferRuntimeBase.h",
           "NvInferPluginBase.h"]
HEADER_BRANCH = "release/11.5"  # 与 wheel 版本同步改（引擎启动时做版本校验兜底）
RUNTIME_DLLS = ["nvinfer_11.dll"]

CUDA_SHIM = """// 最小 shim（fetch_ai_runtime.py 生成）：TRT 头 #include <cuda_runtime_api.h> 只
// 为拿这两个不透明类型；真实符号经 cudart64_12.dll 动态解析（见 engine/src/ai/cuda_abi.h）。
#pragma once
typedef void* cudaStream_t;
typedef void* cudaEvent_t;
"""


def find_site_dirs() -> list[str]:
    import site
    return [d for d in site.getsitepackages() + [site.getusersitepackages()] if d and os.path.isdir(d)]


def locate(pkg_rel: str) -> Path | None:
    for base in find_site_dirs():
        p = Path(base) / pkg_rel
        if p.is_dir():
            return p
    return None


def copy_runtime() -> bool:
    libs = locate("tensorrt_libs")
    crt = locate("nvidia/cuda_runtime/bin")
    if not libs or not crt:
        print("[error] 缺 pip 包：tensorrt-cu12-libs / nvidia-cuda-runtime\n"
              "  pip install tensorrt-cu12-bindings tensorrt_cu12_libs nvidia-cuda-runtime "
              "nvidia-cuda-nvrtc --extra-index-url https://pypi.nvidia.com")
        return False
    TRT_DIR.mkdir(parents=True, exist_ok=True)
    (TRT_DIR / "cuda_shim").mkdir(parents=True, exist_ok=True)
    (TRT_DIR / "cuda_shim" / "cuda_runtime_api.h").write_text(CUDA_SHIM, encoding="utf-8")
    for dll in RUNTIME_DLLS:
        src = libs / dll
        if not src.is_file():
            print(f"[error] {src} 不存在（wheel 布局变了？改本脚本 RUNTIME_DLLS）")
            return False
        dst = TRT_DIR / dll
        if not dst.is_file() or src.stat().st_size != dst.stat().st_size:
            shutil.copy2(src, dst)
            print(f"[dll] {dst.name} ({dst.stat().st_size // 1024 // 1024}MB)")
    src = Path(crt) / "cudart64_12.dll"
    if not src.is_file():
        print(f"[error] {src} 不存在")
        return False
    dst = TRT_DIR / src.name
    if not dst.is_file():
        shutil.copy2(src, dst)
        print(f"[dll] {dst.name}")
    print("[ok] 运行库就绪 ->", TRT_DIR)
    return True


def fetch_headers() -> bool:
    inc = TRT_DIR / "include"
    inc.mkdir(parents=True, exist_ok=True)
    ver_marker = inc / ".branch"
    if (inc / "NvInferRuntime.h").is_file() and ver_marker.is_file() and ver_marker.read_text(
            encoding="utf-8").strip() == HEADER_BRANCH:
        print("[ok] 头文件已就绪 ->", inc)
        return True
    base = f"https://raw.githubusercontent.com/NVIDIA/TensorRT/{HEADER_BRANCH}/include"
    proxy = os.environ.get("https_proxy") or os.environ.get("HTTPS_PROXY")
    opener = urllib.request.build_opener(
        urllib.request.ProxyHandler({"https": proxy, "http": proxy} if proxy else None))
    missing = []
    for _ in range(3):  # 迭代到传递闭包完整（头文件间互相 include）
        for h in list(dict.fromkeys(missing + HEADERS)):
            dst = inc / h
            if dst.is_file():
                continue
            try:
                with opener.open(f"{base}/{h}", timeout=30) as r:
                    dst.write_bytes(r.read())
                print(f"[hdr] {h} ({dst.stat().st_size}B)")
            except Exception as e:
                print(f"[error] 下载 {h} 失败：{e}（需要 GitHub；代理设 https_proxy）")
                return False
        src = inc / "NvInferRuntime.h"
        text = src.read_text(encoding="utf-8", errors="replace")
        import re
        incs = set()
        for f in inc.glob("*.h"):
            incs |= set(re.findall(r'#include "([^"]+)"', f.read_text(errors="replace")))
        missing = sorted(n for n in incs if n.endswith(".h") and not (inc / n).is_file())
        if not missing:
            break
    ver_marker.write_text(HEADER_BRANCH, encoding="utf-8")
    print("[ok] 头文件就绪（分支", HEADER_BRANCH, "）")
    return True


def build_plan(onnx: Path, w: int, h: int) -> bool:
    plan = MODEL_DIR / f"{onnx.stem}_fp16_ai.plan"
    if plan.is_file():
        print("[ok] plan 已存在 ->", plan, "（删掉它可强制重建）")
        return True
    MODEL_DIR.mkdir(parents=True, exist_ok=True)
    # DLL 搜索路径（TRT/CUDA 运行库都在 pip 包里）：同 M1 实测脚本
    for base in find_site_dirs():
        for sub in ("nvidia/cuda_nvrtc/bin", "nvidia/cuda_runtime/bin",
                    "tensorrt_libs", "tensorrt_cu12_libs/lib"):
            d = os.path.join(base, sub)
            if os.path.isdir(d):
                os.add_dll_directory(d)
                os.environ["PATH"] = d + ";" + os.environ["PATH"]
    import tensorrt as trt
    print("[plan] TensorRT", trt.__version__, "构建", f"{w}x{h} fp16 引擎（一次性，2~10 分钟）")
    code = f'''
import os, sys, time
for base in {find_site_dirs()!r}:
    for sub in ("nvidia/cuda_nvrtc/bin", "nvidia/cuda_runtime/bin", "tensorrt_libs", "tensorrt_cu12_libs/lib"):
        d = os.path.join(base, sub)
        if os.path.isdir(d):
            os.add_dll_directory(d); os.environ["PATH"] = d + ";" + os.environ["PATH"]
import tensorrt as trt
onnx = r"{onnx}"
logger = trt.Logger(trt.Logger.WARNING)
builder = trt.Builder(logger)
flags = 0
if hasattr(trt.NetworkDefinitionCreationFlag, "EXPLICIT_BATCH"):
    flags = 1 << int(trt.NetworkDefinitionCreationFlag.EXPLICIT_BATCH)
network = builder.create_network(flags)
parser = trt.OnnxParser(network, logger)
if not parser.parse_from_file(onnx):
    for i in range(parser.num_errors):
        print("parse error:", parser.get_error(i))
    sys.exit(1)
config = builder.create_builder_config()
if hasattr(trt.BuilderFlag, "FP16"):
    config.set_flag(trt.BuilderFlag.FP16)
profile = builder.create_optimization_profile()
for name in ("img0", "img1"):
    profile.set_shape(name, (1, 3, {h}, {w}), (1, 3, {h}, {w}), (1, 3, {h}, {w}))
config.add_optimization_profile(profile)
t0 = time.time()
ser = builder.build_serialized_network(network, config)
if ser is None:
    sys.exit(2)
print("build %.1f s" % (time.time() - t0))
open(r"{plan}", "wb").write(bytes(ser))
print("plan saved", sys.getsizeof(bytes(ser)), "bytes")
'''
    r = subprocess.run([sys.executable, "-c", code])
    return r.returncode == 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", default=str(MODEL_DIR / "rife_v46.onnx"))
    ap.add_argument("--aiW", type=int, default=960)
    ap.add_argument("--aiH", type=int, default=512)
    ap.add_argument("--plan-only", action="store_true")
    ap.add_argument("--dll-only", action="store_true")
    args = ap.parse_args()
    onnx = Path(args.onnx)
    if not args.plan_only:
        if not copy_runtime():
            return 1
        if not fetch_headers():
            return 1
    if not args.dll_only:
        if not onnx.is_file():
            print(f"[error] 模型不存在：{onnx}\n"
                  "  先用 tools/export_rife_onnx.py 导出（下载官方 v4.6 权重并转 ONNX，"
                  "torch/onnx 仅这一步需要）")
            return 1
        if not build_plan(onnx, args.aiW, args.aiH):
            return 1
    print("fetch_ai_runtime: 完成")
    return 0


if __name__ == "__main__":
    sys.exit(main())
