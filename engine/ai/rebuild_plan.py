#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""换显卡后重建 AI 插帧 plan（发布包 ai/ 目录自带；也可本机跑）。

TensorRT plan 是按 GPU 架构编译的：随包 plan 在编译它的那代 GPU 上直接可用，
换显卡后引擎反序列化会失败（AI 插帧显示"不可用，已回退"）。此时用随包的
ONNX 在本机重新编译一份，放到 ai/model/ 下（覆盖同名 plan）即可：

    python ai/rebuild_plan.py
    （默认吃同目录 ai/model/rife_v46.onnx，输出 ai/model/rife_v46_fp16_ai.plan）

一次性依赖（编译需要 GPU + pip 包，推理 worker 运行时同样需要）：
    pip install tensorrt-cu12-bindings tensorrt_cu12_libs nvidia-cuda-runtime
        nvidia-cuda-nvrtc cupy --extra-index-url https://pypi.nvidia.com
  （不钉版本；随包 plan 的验证组合 = TensorRT 11.5.0 + RTX 4070 Ti，2026-12-02）

编完建议自检（可选，验证质量与耗时预算 ≤14ms/帧）：
    python ai/worker/trt_worker.py --selftest ai/model/rife_v46_fp16_ai.plan 512 960

只使用标准库 + tensorrt 绑定；输入签名 img0/img1/timestep @960x512 与引擎协议逐字对齐
（engine/src/ai/ai_worker.h / ai_worker/trt_worker.py）。
"""
from __future__ import annotations

import argparse
import os
import site
import subprocess
import sys
import time
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

AI_DIR = Path(__file__).resolve().parent
MODEL_DIR = AI_DIR / "model"
DEFAULT_ONNX = MODEL_DIR / "rife_v46.onnx"
DEFAULT_PLAN = MODEL_DIR / "rife_v46_fp16_ai.plan"
AI_W, AI_H = 960, 512  # 引擎喂给 worker 的固定工作分辨率（engine_app.h 启动参数）


def add_pip_dll_dirs() -> None:
    """TRT/CUDA 运行库都在 pip 包里，Windows 需显式加 DLL 搜索路径。"""
    for base in site.getsitepackages() + [site.getusersitepackages()]:
        if not base or not os.path.isdir(base):
            continue
        for sub in ("nvidia/cuda_nvrtc/bin", "nvidia/cuda_runtime/bin",
                    "tensorrt_libs", "tensorrt_cu12_libs/lib"):
            d = os.path.join(base, sub)
            if os.path.isdir(d):
                os.add_dll_directory(d)
                os.environ["PATH"] = d + ";" + os.environ.get("PATH", "")


def ensure_tensorrt() -> None:
    try:
        import tensorrt  # noqa: F401
        return
    except ImportError:
        pass
    print("[pip] 未装 tensorrt 绑定，尝试安装（首次约 1~2GB，需 pypi.nvidia.com 可达）")
    r = subprocess.run([sys.executable, "-m", "pip", "install",
                        "tensorrt-cu12-bindings", "tensorrt_cu12_libs",
                        "nvidia-cuda-runtime", "nvidia-cuda-nvrtc",
                        "--extra-index-url", "https://pypi.nvidia.com"])
    if r.returncode != 0:
        print("[error] 安装失败：请手动执行上方 pip 命令后重试", file=sys.stderr)
        raise SystemExit(1)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", default=str(DEFAULT_ONNX))
    ap.add_argument("--out", default=str(DEFAULT_PLAN))
    args = ap.parse_args()
    onnx_path, plan_path = Path(args.onnx), Path(args.out)
    if not onnx_path.is_file():
        print(f"[error] ONNX 不存在：{onnx_path}", file=sys.stderr)
        return 1

    ensure_tensorrt()
    add_pip_dll_dirs()
    import tensorrt as trt

    logger = trt.Logger(trt.Logger.WARNING)
    builder = trt.Builder(logger)
    flags = 0
    if hasattr(trt.NetworkDefinitionCreationFlag, "EXPLICIT_BATCH"):
        flags = 1 << int(trt.NetworkDefinitionCreationFlag.EXPLICIT_BATCH)
    network = builder.create_network(flags)
    parser = trt.OnnxParser(network, logger)
    if not parser.parse_from_file(str(onnx_path)):
        for i in range(parser.num_errors):
            print("parse error:", parser.get_error(i), file=sys.stderr)
        return 1
    config = builder.create_builder_config()
    if hasattr(trt.BuilderFlag, "FP16"):
        config.set_flag(trt.BuilderFlag.FP16)
    profile = builder.create_optimization_profile()
    for name in ("img0", "img1"):
        # 固定尺寸（与随包 plan/引擎参数一致）：960x512
        profile.set_shape(name, (1, 3, AI_H, AI_W), (1, 3, AI_H, AI_W), (1, 3, AI_H, AI_W))
    config.add_optimization_profile(profile)

    print(f"[plan] 本机 GPU 编译 fp16 引擎（一次性，1~10 分钟）：{AI_W}x{AI_H}")
    t0 = time.time()
    ser = builder.build_serialized_network(network, config)
    if ser is None:
        print("[error] 编译失败（TensorRT/GPU 环境问题见上方日志）", file=sys.stderr)
        return 1
    plan_path.parent.mkdir(parents=True, exist_ok=True)
    plan_path.write_bytes(bytes(ser))
    print(f"[ok] {plan_path}（{plan_path.stat().st_size // 1024 // 1024}MB，编译 {time.time() - t0:.0f}s）")
    print("[hint] 重启应用即可生效；可选自检：python ai/worker/trt_worker.py "
          f"--selftest \"{plan_path}\" 512 960")
    return 0


if __name__ == "__main__":
    sys.exit(main())
