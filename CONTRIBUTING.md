# 贡献规程

## 安全红线（先读这个）

1. **只正常关闭运行中的应用。** XStreaming 应用持有账户配置文件，强杀会损坏配置、导致用户登录丢失（已发生过）。一切脚本/自动化必须走正常关闭：`CloseMainWindow()` → 轮询等待 `HasExited`（超时上限 30 秒），超时即停手报错，**不得** `taskkill /F`、`TerminateProcess` 或任何强杀。看门狗允许"杀 + 重启"的只有**引擎子进程本身**（EnhanceHost spawn 的 `xstreaming-engine.exe`），永远不包括应用。
2. **`C:\Users\<user>\AppData\Roaming\xstreaming\config.json` 存账户令牌**：绝不打印其内容（含到日志、issue、聊天）、绝不复制入库。红线扫描会拦截任何名为 `config.json` 的文件。
3. **NVIDIA SDK 头文件与 DLL、一切第三方二进制不入库。** NVOFA 接口在本仓库里是自声明 ABI（`src/flow/nvof_abi.h`），运行时加载用户驱动自带的 `nvofapi64.dll`。
4. 日志（`*.log`）不入库：体积大且可能含窗口标题等用户数据。

## 代码原则

- **源码即真相**：不 patch 编译产物，一切行为可从源码读出。
- **活循环一条路径**：热路径只写一条，特例用谓词分支而不是平行实现。
- **判定无权触碰呈现**：判据只能置 flags，呈现决策与 flags 消费分离。
- **呈现线程零阻塞**：呈现线程只允许等三个句柄（waitable timer / vblank / 控制事件），不许等 GPU 完成、锁或文件。
- **每条降级路径有测试与遥测**：写一条降级分支必须同时给它单测和计数器。
- 明确不做：AMD/其他光流后端的接口或桩代码；任何时域累积画质处理；asar 运行时补丁。

## 工程约定

- Windows 10 2004+，C++20，零第三方运行时依赖。发布包包含两个单文件 exe：用户入口 `xflow.exe`（原生启动器）与增强引擎 `xstreaming-engine.exe`。
- 警告即错误：MSVC `/W4 /WX`，clang-cl `-Wall -Wextra -Werror`。新代码必须两边都过。
- 提交消息前缀：`engine:` / `app:` / `ci:` / `tools:` / `docs:`。
- 不新增第三方运行时依赖；工具脚本只用 Python 标准库。发布包内置的 Node 24 是固定的发布运行时（CI 下载、不入库），不改变开发依赖。

## 构建

- **CI（规范）**：GitHub Actions `build.yml`——红线扫描 → README 规范检查 → gitleaks → MSVC 构建 → 单测 → 遥测探针 → notices 一致性 → Node 应用测试 → 标准包 + 完整包 + 两份 sums；clang-cl 交叉验证 job 并行；tag `v*` 的 Release job `needs: [msvc, clangcl]`，上传 4 个附件。
- **本地（无 MSVC 时）**：`python tools/build_local.py --zig <path-to-zig.exe>`，构建主程序与单测并跑自检。zig 需 0.13+。
- 着色器：`engine/shaders/*.hlsl` 由 dxc（Windows SDK 自带）编译成字节码头文件再链入，构建系统自动发现，无着色器时该步骤为空操作。

## 发布工程

- 版本单一来源：tag `v<版本>`（当前 `v1.0.0.0`）；CI 注入 `-DXS_VERSION`，本地默认值不变。
- 两个包：`xflow-<版本>-win-x64.zip`（只含增强层）与 `...-win-x64-full.zip`（内置 XStreaming 官方便携包）。完整包只用于首次安装；自动更新只下载标准包。
- 上游基座钉在 `tools/xstreaming_base.json`（版本/URL/SHA-256），Node 运行时钉在 `tools/node_runtime.json`；两者都只进 Release 产物，不入库。
- 本地打包：`python tools/package_release.py --version <版本> --engine <exe> --node-exe <node.exe> --node-license <LICENSE> --xstreaming-zip <官方 zip> --out dist --require-notes`。
- README 改动必须过 `python tools/check_readme.py`；发版后必须过 `python tools/verify_release.py --tag <tag> --dist dist`。
- 发版纪律：**禁止 `git push --tags`**，只推 main + 单个 tag；tag 一旦推送不可移动/强推。


## 遥测契约

`engine/src/telemetry/telemetry_keys.h` 是引擎↔应用的消息/键名契约。改键名必须同步改该文件并让 CI 的遥测探针（`tools/check_telemetry_keys.py` 对编译产物逐键验字符串）通过——探针存在就是为了防止键名漂移悄悄破坏应用侧解析。
