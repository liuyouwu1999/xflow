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
