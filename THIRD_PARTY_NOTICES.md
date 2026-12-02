<!-- 由 tools/gen_notices.py 生成；改 tools/notices/*.md 后重新生成，勿手改本文件 -->
# THIRD_PARTY_NOTICES

本仓库与发布物中包含或使用的第三方组件及其许可。NVIDIA 组件**不在本仓库、不随发布物分发**（运行时从用户已装的显卡驱动加载），仅在此如实声明。

---

## Geocld / XStreamingDesktop（app/ 目录与完整包）

XStreaming 便携包的基座应用。本仓库的 `app/` 目录（M4 起）基于
[Geocld/XStreamingDesktop](https://github.com/Geocld/XStreamingDesktop) 源码；
Release 的**完整包**另外原样内含该项目的官方便携构建（当前 1.10.3），按 MIT 许可保留其版权声明与 LICENSE 文件：

```
MIT License

Copyright (c) 2024 Geocld (lijiahao5372@gmail.com)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## Electron（完整包随上游基座带上）

MIT 许可，版权行 `Copyright (c) Electron contributors`。
本仓库源码树不包含 Electron 二进制；Release 的完整包原样内含 Geocld/XStreamingDesktop 官方便携包，其中带有 Electron 运行时。Electron 自身的完整 LICENSE 文本随该运行时分发（见完整包 `XStreaming/` 目录）。

---

## Chromium / Node.js（经 Electron 间接使用）

Electron 捆绑 Chromium 与 Node.js，各自许可证（BSD 风格 / MIT 等）的完整清单由
Electron 运行时自带的 `LICENSES.chromium.html` 提供。完整包随上游 XStreaming 便携包一并带上该文件；本仓库不修改、不再分发这些组件的源码或二进制。

---

## NVIDIA NVOFA（NVIDIA 光流加速器，运行时可选能力）

**本仓库不含、不修改、不重新分发任何 NVIDIA 软件。**引擎通过运行时
`LoadLibrary("nvofapi64.dll")` 加载**用户显卡驱动自带**的 NVOFA 运行时；
NVOFA C ABI 由本仓库自行声明（`engine/src/flow/nvof_abi.h`，自 NVIDIA
公开文档/头文件的函数签名，属接口信息而非实现代码）。

无 NVIDIA RTX 显卡或驱动未提供 NVOFA 时，引擎自动降级为直通 + 锐化，
其余功能不受影响。NVIDIA、GeForce、RTX 为 NVIDIA Corporation 的商标，
本项目与其无关联、未获其背书。

---

## AMD FidelityFX Super Resolution — RCAS 锐化（engine/shaders/rcas.hlsl，M2b 起）

RCAS（Robust Contrast-Adaptive Sharpening）取自 AMD FidelityFX Super Resolution 1.x，
按 MIT 许可移植为独立 compute pass。不引入 AMD SDK、不含任何 AMD 二进制。

```
Copyright (c) 2019-2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

AMD、FidelityFX 为 Advanced Micro Devices, Inc. 的商标，本项目与其无关联。

---

## Node.js（发布包内置运行时）

MIT 许可，版权归 Node.js contributors 所有。发布包内置 `runtime/node.exe`（当前 24.14.0），完整许可文本随包内 `runtime/LICENSE.node.txt` 分发。

本仓库源码树不包含 Node 二进制；CI 从 nodejs.org 官方发布包下载并按 SHA-256 校验后打入 Release 产物。

---

## Practical-RIFE（AI 插帧模型，发布物 ai/ 目录）

发布包 `ai/model/` 内的 TensorRT plan 由 [Practical-RIFE](https://github.com/hzwer/Practical-RIFE)
官方权重（rife-v4.6，MIT 许可）转换生成：`tools/export_rife_onnx.py` 导出 ONNX，
`tools/fetch_ai_runtime.py` 按 GPU 编译为 TensorRT plan。发布包随带 ONNX 与
`ai/rebuild_plan.py`（换 GPU 后本机重编）。plan 按目标 GPU 架构编译，
在其他 GPU 上反序列化会失败——引擎如实回退到光流着色器插帧（界面显示"不可用，已回退"）。

```
MIT License

Copyright (c) 2021 hzwer and contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## NVIDIA TensorRT / CUDA 运行库（AI 插帧推理运行时，随 ai/ 说明如实声明）

TensorRT 推理库（nvinfer_11.dll）与 CUDA 运行库（cudart64_12.dll）**不随发布物分发**，
由用户机器上已安装的 pip 包（tensorrt-cu12-libs / nvidia-cuda-runtime，NVIDIA PyPI）提供；
引擎仅在启用 AI 插帧时按 NVIDIA 各自许可动态加载。本仓库不含、不修改、不重新分发任何 NVIDIA 二进制。
