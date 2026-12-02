#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Practical-RIFE 官方权重 → ONNX 导出（一次性，模型准备期）。

为什么有这一步（2026-12-02）：AI 插帧从 v4.25-lite 升级 v4.6。官方只发布
PyTorch 权重（zip），没有 ONNX；第三方预转 ONNX 来源不可控，故自己导。
torch/onnx 只在模型准备期需要；导出产物 rife_v46.onnx 交给
tools/fetch_ai_runtime.py 生成 TensorRT plan。

产物：build/local/ai/model/rife_v46.onnx（固定 960x512，输入 img0/img1/timestep，
与 engine/ai_worker/trt_worker.py 的喂入协议逐字对齐）。

用法：python tools/export_rife_onnx.py [--aiW 960] [--aiH 512]
  [--weights zip 路径]（跳过下载）[--repo 目录]（跳过源码下载）
依赖：pip install torch onnx（CPU 版即可，导出不需要 GPU）。
下载源（两镜像，任一可用即可）：
  权重  huggingface.co / hf-mirror.com  anon0077/RIFE-Models  RIFE_v4.6.zip
  源码  github.com/hzwer/Practical-RIFE（main 分支 zip）
"""
from __future__ import annotations

import argparse
import io
import os
import shutil
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

REPO = Path(__file__).resolve().parent.parent
WORK = REPO / "build" / "local" / "ai" / "export"
MODEL_DIR = REPO / "build" / "local" / "ai" / "model"
ONNX_PATH = MODEL_DIR / "rife_v46.onnx"

WEIGHT_URLS = [
    "https://hf-mirror.com/anon0077/RIFE-Models/resolve/main/RIFE_v4.6.zip",
    "https://huggingface.co/anon0077/RIFE-Models/resolve/main/RIFE_v4.6.zip",
]
SOURCE_URL = "https://codeload.github.com/hzwer/Practical-RIFE/zip/refs/heads/main"


def fetch(url: str) -> bytes:
    print("[下载]", url)
    proxy = os.environ.get("https_proxy") or os.environ.get("HTTPS_PROXY")
    opener = urllib.request.build_opener(
        urllib.request.ProxyHandler({"https": proxy, "http": proxy} if proxy else None))
    with opener.open(url, timeout=120) as r:
        return r.read()


def fetch_mirror(urls: list[str]) -> bytes:
    last = None
    for u in urls:
        try:
            return fetch(u)
        except Exception as e:  # noqa: PERF203 —— 逐镜像尝试
            print("[warn] 失败：", e)
            last = e
    raise RuntimeError(f"所有镜像都不可用：{last}")


def need_pip(*pkgs: str) -> None:
    try:
        __import__(pkgs[0].split("[")[0])
        return
    except ImportError:
        pass
    print("[pip] 安装", " ".join(pkgs))
    subprocess.run([sys.executable, "-m", "pip", "install", *pkgs], check=True)


def load_ifnet(repo_dir: Path, h: int, w: int):
    """定位 IFNet 类并返回实例。优先 inference_model-*（官方为导出准备的干净入口）。"""
    import importlib.util

    candidates = sorted(repo_dir.rglob("IFNet*.py"))
    candidates.sort(key=lambda p: ("inference" not in str(p.parent).lower(), str(p)))
    if not candidates:
        raise RuntimeError("源码里找不到 IFNet*.py")
    errors = []
    for py in candidates:
        try:
            spec = importlib.util.spec_from_file_location("xs_ifnet", py)
            mod = importlib.util.module_from_spec(spec)
            # warplayer/refine 等同目录依赖：把其所在目录加进 sys.path
            sys.path.insert(0, str(py.parent))
            spec.loader.exec_module(mod)
            cls = getattr(mod, "IFNet", None)
            if cls is None:
                raise ImportError("模块里没有 IFNet 类")
            net = cls()
            return net, py
        except Exception as e:  # noqa: PERF203 —— 逐候选尝试
            errors.append(f"{py.name}: {e}")
    raise RuntimeError("IFNet 加载失败：\n" + "\n".join(errors))


def make_wrapper(net, torch):
    """官方 IFNet 的入口适配：forward(img0, img1, timestep) → 补出的 RGB 帧。

    不同版本签名有差异（inference 版直接 (img0,img1,timestep)；训练版吃 concat 后
    6 通道），包装层按 inspect 自动选择，不改它的源码文件。输出从返回结构里挑
    4 维、3 通道、与输入同分辨率的张量（RGB 帧；流是 2 通道、掩码是 1 通道）。
    """
    import inspect

    sig = list(inspect.signature(net.forward).parameters)
    takes_split = len(sig) >= 3 and sig[1] == "img0"  # (img0, img1, timestep) 风格
    print("[wrap] IFNet.forward 参数：", sig, "→", "直入" if takes_split else "concat")

    class RifeExport(torch.nn.Module):
        def __init__(self, net):
            super().__init__()
            self.net = net
            self.takes_split = takes_split

        def pick_frame(self, out, hw):
            flats = []

            def walk(o):
                if isinstance(o, (list, tuple)):
                    for i in o:
                        walk(i)
                else:
                    flats.append(o)

            walk(out)
            cand = [t for t in flats
                    if isinstance(t, torch.Tensor) and t.dim() == 4
                    and t.shape[1] == 3 and tuple(t.shape[-2:]) == hw]
            if cand:
                return cand[-1]  # 多尺度取最细
            raise RuntimeError("返回结构里找不到 RGB 帧：%s" % [type(t).__name__ for t in flats])

        def forward(self, img0, img1, timestep):
            hw = tuple(img0.shape[-2:])
            if self.takes_split:
                out = self.net(img0, img1, timestep)
            else:
                x = torch.cat([img0, img1], 1)
                try:
                    out = self.net(x, timestep)  # (x, timestep) 主线
                except TypeError:
                    out = self.net(x, timestep, [1.0, 1.0, 1.0])  # 带 scale_list 的版本
            return self.pick_frame(out, hw)

    return RifeExport(net).eval()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--aiW", type=int, default=960)
    ap.add_argument("--aiH", type=int, default=512)
    ap.add_argument("--weights", type=str, default="")
    ap.add_argument("--repo", type=str, default="")
    args = ap.parse_args()

    WORK.mkdir(parents=True, exist_ok=True)
    MODEL_DIR.mkdir(parents=True, exist_ok=True)
    if ONNX_PATH.is_file():
        print("[ok] 已存在 ->", ONNX_PATH, "（删掉可强制重导）")
        return 0

    need_pip("torch")
    need_pip("onnx")
    import torch

    # ---- 权重 ----
    if args.weights:
        weights_zip = Path(args.weights)
    else:
        weights_zip = WORK / "RIFE_v4.6.zip"
        if not weights_zip.is_file():
            weights_zip.write_bytes(fetch_mirror(WEIGHT_URLS))
            print("[ok] 权重下载完成 ->", weights_zip)
    weights_dir = WORK / "weights"
    if not (weights_dir / "unzipped").is_file():
        if weights_dir.exists():
            shutil.rmtree(weights_dir)
        with zipfile.ZipFile(weights_zip) as z:
            z.extractall(weights_dir)
        (weights_dir / "unzipped").write_text("")
    pth_files = sorted(weights_dir.rglob("*.pth")) + sorted(weights_dir.rglob("*.pkl"))
    if not pth_files:
        raise RuntimeError("权重 zip 里没有 .pth/.pkl：" + str(weights_dir))
    ifnet_pth = next((p for p in pth_files if "ifnet" in p.name.lower()), pth_files[0])
    print("[ok] IFNet 权重 ->", ifnet_pth)

    # ---- 官方源码 ----
    if args.repo:
        repo_dir = Path(args.repo)
    else:
        repo_dir = WORK / "Practical-RIFE-main"
        if not repo_dir.is_dir():
            src_zip = WORK / "practical-rife.zip"
            if not src_zip.is_file():
                src_zip.write_bytes(fetch(SOURCE_URL))
            with zipfile.ZipFile(src_zip) as z:
                z.extractall(WORK)
    print("[ok] 源码 ->", repo_dir)

    # ---- 导出 ----
    net, py = load_ifnet(repo_dir, args.aiH, args.aiW)
    try:
        state = torch.load(str(ifnet_pth), map_location="cpu", weights_only=False)
    except TypeError:  # torch < 2.0 没有 weights_only 参数
        state = torch.load(str(ifnet_pth), map_location="cpu")
    if isinstance(state, dict) and "state_dict" in state:
        state = state["state_dict"]
    state = { (k[7:] if k.startswith("module.") else k): v for k, v in state.items() }
    missing, unexpected = net.load_state_dict(state, strict=False)
    real_missing = [k for k in missing if not any(s in k for s in ("num_features", "running_", ".bias", ".mean", ".var"))]
    print("[load] missing=%d unexpected=%d" % (len(missing), len(unexpected)))
    if real_missing:
        print("[warn] 这些键没对上（可能版本不同）：", real_missing[:8])
    net.eval()
    wrapper = make_wrapper(net, torch)

    h, w = args.aiH, args.aiW
    img0 = torch.zeros(1, 3, h, w)
    img1 = torch.zeros(1, 3, h, w)
    timestep = torch.zeros(1)
    with torch.no_grad():
        torch.onnx.export(
            wrapper, (img0, img1, timestep), str(ONNX_PATH),
            input_names=["img0", "img1", "timestep"],
            output_names=["frame"],
            opset_version=17,  # GridSample 需要 ≥16；TRT 11.x 解析器支持
            do_constant_folding=True,
            dynamo=False,
        )
    print("[ok] ONNX ->", ONNX_PATH, f"({ONNX_PATH.stat().st_size // 1024 // 1024}MB)")

    # ---- 结构校验（不依赖 onnxruntime）----
    import onnx
    m = onnx.load(str(ONNX_PATH))
    onnx.checker.check_model(m)
    names = [i.name for i in m.graph.input]
    assert names == ["img0", "img1", "timestep"], f"输入名不对：{names}"
    shapes = {i.name: [d.dim_value or d.dim_param for d in i.type.tensor_type.shape.dim]
              for i in m.graph.input}
    assert shapes["img0"] == [1, 3, h, w] and shapes["img1"] == [1, 3, h, w], shapes
    print("[ok] 输入签名 img0/img1/timestep @ %dx%d —— 与 trt_worker.py 协议一致" % (w, h))
    print("export_rife_onnx: 完成。下一步：python tools/fetch_ai_runtime.py --plan-only")
    return 0


if __name__ == "__main__":
    sys.exit(main())
