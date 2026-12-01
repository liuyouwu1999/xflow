## Node.js（发布包内置运行时）

MIT 许可，版权归 Node.js contributors 所有。发布包内置 `runtime/node.exe`（当前 24.14.0），完整许可文本随包内 `runtime/LICENSE.node.txt` 分发。

本仓库源码树不包含 Node 二进制；CI 从 nodejs.org 官方发布包下载并按 SHA-256 校验后打入 Release 产物。
