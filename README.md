<p align="center"><img src="docs/assets/icon.png" width="128" alt="XFlow 图标"></p>

<h1 align="center">XFlow for XStreaming</h1>

<p align="center">
简体中文 | <a href="README.en.md">English</a>
</p>

<p align="center">
给 XStreaming 串流画面做实时增强的 Windows 工具。30/60 帧的串流画面实时补到显示器刷新率、自动锐化，游戏画面上叠加控制面板，支持录制、监控和应用内更新。
</p>

<p align="center">
  <a href="https://github.com/liuyouwu1999/xflow/releases"><img src="https://img.shields.io/github/v/release/liuyouwu1999/xflow?sort=date" alt="GitHub Release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/Windows-10%202004%2B%20%7C%2011-0078D4" alt="Windows">
  <a href="https://github.com/liuyouwu1999/xflow/actions/workflows/build.yml"><img src="https://github.com/liuyouwu1999/xflow/actions/workflows/build.yml/badge.svg" alt="build"></a>
</p>

<p align="center">
  <a href="#下载安装">下载安装</a> · <a href="#常见问题">常见问题</a> · <a href="#功能">功能</a> · <a href="#界面预览">界面预览</a> · <a href="#从源码构建">从源码构建</a> · <a href="#参与贡献">参与贡献</a> · <a href="#红线">红线</a> · <a href="#第三方组件">第三方组件</a> · <a href="#许可证">许可证</a>
</p>

当前版本 **v1.0.0.2**。配置与行为仍可能变动。

> **非官方声明**：本项目为独立社区工具，与 Microsoft、Xbox、NVIDIA、AMD 均无关联，亦非 XStreaming（Geocld/XStreamingDesktop）官方组成部分。串流服务本身不受本项目影响。使用即自担风险。

## 下载安装

前往 [Releases](https://github.com/liuyouwu1999/xflow/releases) 下载最新版本。每次发版提供两个包：

| 文件 | 适用 |
|---|---|
| `xflow-<版本>-win-x64.zip` | 标准包：已经装好 XStreaming 的用户；只含增强层，约 40MB |
| `xflow-<版本>-win-x64-full.zip` | 完整包：没装过 XStreaming 或想一次下载搞定；内置 XStreaming 1.10.3 官方便携包，约 170MB |

系统要求：

- Windows 10 2004（19041）及以上 / Windows 11，x64
- 标准包需要先安装 [XStreaming](https://github.com/Geocld/XStreamingDesktop/releases)（完整包已内置 1.10.3）
- 插帧需要 NVIDIA RTX 显卡（NVOFA，驱动自带的光流引擎）；没有 NVOFA 时自动降级为直通 + 锐化
- 不打包任何 NVIDIA / AMD 二进制；光流能力来自用户已装的显卡驱动

### 使用方法

1. 把 zip 整体解压到一个用户可写目录（不要放 `Program Files`，更新器需要写安装目录），之后不要移动或重命名这个文件夹。
2. 双击 `xflow.exe`，这是唯一入口。完整包直接使用内置的 XStreaming 基座，什么都不用选；标准包第一次运行会自动查找 XStreaming（常见安装位置、正在运行的进程），找不到时弹出文件选择窗口，选中你的 `XStreaming.exe`，路径会记住，以后不再询问。
3. 第一次运行会自动在桌面创建 `XFlow` 快捷方式（蓝色渐变的双屏流光图标，和基座自己的 `XStreaming` 快捷方式是两回事），以后双击桌面图标即可，不用再进文件夹。

游戏画面右上角出现增强入口按钮，就说明装好了。

包里的可执行文件有三个，你只需要双击 `xflow.exe`：

| 文件 | 作用 |
|---|---|
| `xflow.exe` | 用户入口。双击它，或双击桌面快捷方式 |
| `xstreaming-engine.exe` | 增强引擎，由启动器自动拉起；直接双击只会闪退 |
| `xflow.cmd` | 命令行 / 排障入口，普通用户不用碰 |

### 常见问题

- **关掉应用后马上再点，提示 "Another launcher is already running"**：上一个启动器正在收尾（一般一两秒，最多几秒），稍等一下再双击即可。
- **提示 "already running without the debug port"**：说明 XStreaming 是你自己直接打开的（没带调试端口）。先正常关闭 XStreaming，再从快捷方式启动——快捷方式会以调试端口拉起它。这是防双开保护，不会强杀应用。
- **调试端口安全吗？** 启动器从不盲目附着：拉起 XStreaming 用的是动态分配的本地回环端口，注入界面之前会校验端口属主确实是 XStreaming（进程名 + 命令行里的调试参数），且只监听回环接口。别的程序（比如其他 Chromium 系应用）恰好占了端口时，启动器会拒绝附着——绝不往错误的进程里注入。如实说明残余风险：DevTools 端口本身没有鉴权，**已经在同一用户下运行**的恶意程序仍可能找到并连上它——动态端口防的是误碰撞和机会主义扫描，不防定向恶意软件；记录端口的文件（`%APPDATA%\xflow\cdp-port.json`）同用户进程可读。根治方案是 Chromium 的 `--remote-debugging-pipe`（完全不开 TCP 端口），已列为后续加固项。
- **又弹出文件选择窗口**：记住的路径失效了（XStreaming 被移动或卸载）。重新选一次即可；完整包永远不会弹这个窗口。
- **应用内更新**：抽屉里的"检查更新"会下载新版本、校验 SHA-256，然后正常关闭应用并自动重启安装；`XStreaming/` 基座、记住的路径和桌面快捷方式都原样保留。上游基座升级时重新下载新的完整包。

完整包比标准包多一个 `XStreaming/` 文件夹（内置基座）。应用内更新永远只下载标准包、只替换增强层，`XStreaming/` 原样保留。


每个 Release 同时提供 `SHA256SUMS-<版本>.txt` 与 `SHA256SUMS.txt`，两个 zip 各一行。下载后可自行比对：

```powershell
Get-FileHash .\xflow-<版本>-win-x64.zip -Algorithm SHA256
```

中国大陆网络访问 GitHub 可能不稳定。应用内更新会按 `gh-proxy.com → ghfast.top → 官方直连` 的顺序尝试，每个包都用官方 SHA-256 校验，校验不过不会安装。手动下载也可以用镜像前缀，但**必须比对 SHA-256**。

> **资产命名契约（更新器依赖，勿改）**：tag 必须是 `v<版本>`；标准包必须是 `xflow-<版本>-win-<arch>.zip`；完整包必须是 `...-win-<arch>-full.zip`；校验和必须是 `SHA256SUMS-<版本>.txt` 与 `SHA256SUMS.txt`。自动更新只认标准包。

## 功能

画面处理：

- 窗口采集（WGC / DDA 自动切换）→ 重复帧门控 → NVIDIA NVOFA 光流 → 显示速率合成 → RCAS 锐化 → 覆盖层呈现
- 30/60fps 的串流画面补到显示器刷新率；切镜、黑场、低置信画面自动退回原画
- RCAS 默认只锐化亮度，避免 4:2:0 串流被放大成红/绿彩边
- 界面清晰保护：血条、地图、文字不参与补帧

界面与操作：

- 注入式控制面板，不修改 XStreaming 客户端文件
- 插帧开关、画面效果三档、锐化强度、音画同步、原画/增强切换、录制、全屏、实时监控
- 热键：F7 监控、F8 菜单、F9 录制、F11 全屏、Esc 关菜单
- 监控：源帧率/输出帧率、补帧数、码率、网络延迟、丢包、抖动、延迟构成
- 应用内检查更新：下载、SHA-256 校验、重启更新、失败自动回滚

实验功能（默认关闭，可能因游戏而异）：

- AI 插帧、VSR 空间重建（EASU）、影调增强、HDR 输出

### AI 插帧（实验）

- 包内自带 AI 插帧脚本（`ai/` 目录）；模型不随包，按 GPU 编译的 TensorRT plan 体积大且机型相关——ONNX 模型在本 release 页单独下载（`rife_v46.onnx`，Practical-RIFE v4.6，MIT）。
- 自助开启三步：

  1. 从本 release 页下载 `rife_v46.onnx`，放到安装目录 `ai/model/` 下；
  2. 装一次性依赖（编译与推理都需要）：

     ```
     pip install tensorrt-cu12-bindings tensorrt_cu12_libs nvidia-cuda-runtime nvidia-cuda-nvrtc cupy --extra-index-url https://pypi.nvidia.com
     ```

  3. 编译 plan 并放到 `ai/model/`：`python ai/rebuild_plan.py`（约 1~10 分钟）。

- 面板打开 AI 插帧，首次加载模型需要几十秒。TensorRT plan 按 GPU 架构编译，换显卡后重跑一遍第 3 步即可；依赖缺失或推理超时自动回退到光流着色器插帧，面板如实显示状态，不影响其他功能。

没有 NVIDIA RTX / NVOFA 的机器：插帧不可用，其余直通 + 锐化照常工作，面板会显示原因。

## 界面预览

以下截图来自无头浏览器的合成测试画面，不含真实账号或游戏内容。

| 控制面板 | 监控 |
|:---:|:---:|
| ![控制面板](docs/assets/ui-menu.png) | ![监控](docs/assets/ui-monitor.png) |

## 从源码构建

规范构建在 CI（GitHub Actions，windows-latest）：MSVC 主构建 + clang-cl 交叉验证 + 单测 + 红线扫描 + gitleaks + 双包打包。

本机没有 MSVC 时可以用 zig 构建（与 CI 同一份源码、同一组警告开关）：

```powershell
python tools/build_local.py --zig <zig.exe 路径>
```

本机构建产物是 `build/local/xstreaming-engine.exe`；发布包里的用户入口 `xflow.exe` 由 CMake/CI 一并构建。

应用层用 Node 24 直接运行 TypeScript，零第三方依赖：

```powershell
node app/m4_test.ts
node app/enhance_host_test.ts
node app/m4_session_test.ts
node app/ui_logic_test.ts
node app/ui_render_test.ts
```

## 参与贡献

欢迎提 Issue 反馈 bug 和功能建议。PR 请先开 Issue 讨论方案；提交信息前缀用 `engine:` / `app:` / `ci:` / `tools:` / `docs:`。

动手前请读 [CONTRIBUTING.md](CONTRIBUTING.md)，尤其是安全红线与“只正常关闭应用”的规程。

## 红线

1. `config.json` 与一切账户令牌、用户数据、日志不入库、不打印。
2. NVIDIA SDK 头文件/DLL、任何第三方二进制不入库。
3. **只正常关闭运行中的应用**（`CloseMainWindow` → 等待退出），绝不强杀——强杀曾损坏配置导致用户登录丢失。

## 第三方组件

完整清单与许可证原文见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。主要组件：

| 组件 | 用途 | 许可证 |
|---|---|---|
| [Geocld/XStreamingDesktop](https://github.com/Geocld/XStreamingDesktop) | 基座应用；完整包原样内置 1.10.3 官方便携包 | MIT |
| Electron / Chromium | 基座运行时；随完整包内的上游便携包分发 | MIT / BSD 等 |
| Node.js 24 | 发布包内置的脚本运行时 | MIT |
| AMD FidelityFX FSR1（RCAS / EASU） | 锐化与空间重建 | MIT |
| NVIDIA NVOFA | 运行时从用户驱动加载，不随包分发 | NVIDIA 驱动组件 |

## 许可证

MIT，见 [LICENSE](LICENSE)。本项目包含 Geocld/XStreamingDesktop 的衍生部分，已保留其版权声明；完整包内置的上游便携包同样附有其许可证文件。
