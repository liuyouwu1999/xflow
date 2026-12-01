## NVIDIA NVOFA（NVIDIA 光流加速器，运行时可选能力）

**本仓库不含、不修改、不重新分发任何 NVIDIA 软件。**引擎通过运行时
`LoadLibrary("nvofapi64.dll")` 加载**用户显卡驱动自带**的 NVOFA 运行时；
NVOFA C ABI 由本仓库自行声明（`engine/src/flow/nvof_abi.h`，自 NVIDIA
公开文档/头文件的函数签名，属接口信息而非实现代码）。

无 NVIDIA RTX 显卡或驱动未提供 NVOFA 时，引擎自动降级为直通 + 锐化，
其余功能不受影响。NVIDIA、GeForce、RTX 为 NVIDIA Corporation 的商标，
本项目与其无关联、未获其背书。
