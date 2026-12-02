<p align="center"><img src="docs/assets/icon.png" width="128" alt="XFlow icon"></p>

<h1 align="center">XFlow for XStreaming</h1>

<p align="center">
A Windows tool that enhances XStreaming game streams in real time: frame interpolation to your monitor's refresh rate, sharpening, an on-screen control panel, recording, monitoring, and in-app updates.
</p>

<p align="center">
  <a href="https://github.com/liuyouwu1999/xflow/releases"><img src="https://img.shields.io/github/v/release/liuyouwu1999/xflow?sort=date" alt="GitHub Release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/Windows-10%202004%2B%20%7C%2011-0078D4" alt="Windows">
  <a href="https://github.com/liuyouwu1999/xflow/actions/workflows/build.yml"><img src="https://github.com/liuyouwu1999/xflow/actions/workflows/build.yml/badge.svg" alt="build"></a>
</p>

<p align="center">
  <a href="#download--install">Download &amp; Install</a> · <a href="#faq">FAQ</a> · <a href="#features">Features</a> · <a href="#ui-preview">UI Preview</a> · <a href="#build-from-source">Build from Source</a> · <a href="#contributing">Contributing</a> · <a href="#red-lines">Red lines</a> · <a href="#third-party-components">Third-party components</a> · <a href="#license">License</a>
</p>

English | <a href="README.md">简体中文</a>

Current release: **v1.0.0.2**. Configuration and behavior may still change.

> **Unofficial notice**: this is an independent community tool, not affiliated with Microsoft, Xbox, NVIDIA, or AMD, and not an official part of XStreaming (Geocld/XStreamingDesktop). The streaming service itself is unaffected. Use at your own risk.

## Download & Install

Grab the latest build from [Releases](https://github.com/liuyouwu1999/xflow/releases). Every release ships two packages:

| File | For |
|---|---|
| `xflow-<version>-win-x64.zip` | Standard package: you already have XStreaming installed; enhancement layer only, ~40MB |
| `xflow-<version>-win-x64-full.zip` | Full package: first-time users or one-download setup; bundles the official XStreaming 1.10.3 portable build, ~170MB |

System requirements:

- Windows 10 2004 (19041) or later / Windows 11, x64
- The standard package requires [XStreaming](https://github.com/Geocld/XStreamingDesktop/releases) installed first (the full package bundles 1.10.3)
- Frame interpolation requires an NVIDIA RTX GPU (NVOFA, the optical-flow engine built into the driver); without NVOFA it degrades to passthrough + sharpening automatically
- No NVIDIA / AMD binaries are bundled; optical-flow capability comes from your installed GPU driver

### Usage

1. Extract the zip as a whole into a user-writable directory (do not put it under `Program Files` — the updater needs to write to the install directory), and do not move or rename that folder afterwards.
2. Double-click `xflow.exe` — it is the only entry point. The full package uses its bundled XStreaming base directly, no selection needed; the standard package auto-locates XStreaming on first launch (common install locations, running processes). If it can't find it, a file picker appears — select your `XStreaming.exe` once and the path is remembered.
3. First launch creates an `XFlow` shortcut on your desktop (the blue gradient dual-screen icon — not the same thing as the base app's own `XStreaming` shortcut). From then on, just double-click the desktop icon.

You'll see the enhancement entry button at the top-right corner of the game stream — that means it's installed.

There are three executables in the package; you only ever double-click `xflow.exe`:

| File | Purpose |
|---|---|
| `xflow.exe` | User entry. Double-click it, or the desktop shortcut |
| `xstreaming-engine.exe` | The enhancement engine, spawned by the launcher; launching it directly just flashes a window |
| `xflow.cmd` | Command-line / troubleshooting entry; regular users don't need it |

### FAQ

- **Clicking right after closing the app says "Another launcher is already running"**: the previous launcher is still finishing up (usually a second or two). Wait a moment and double-click again.
- **"already running without the debug port"**: XStreaming was opened by you directly (without the debug port). Close it normally, then launch from the shortcut — the shortcut starts it with the debug port. This is double-instance protection; nothing gets force-killed.
- **Is the debug port safe?** The launcher never attaches blindly. It starts XStreaming on a dynamically picked localhost port, and before any UI injection it verifies that the port's owner is really XStreaming (process name + the debug switch on its command line) and that it only listens on the loopback interface. If another program (say, a different Chromium-based app) happens to hold the port, the launcher refuses to attach — it never injects into the wrong process. Honest limits: the DevTools port itself has no authentication, so a malicious program *already running under your user* could still find and talk to it — the dynamic port guards against accidental collisions and opportunistic scanning, not targeted malware, and the recorded port file (`%APPDATA%\xflow\cdp-port.json`) is readable by anything running as you. The complete fix is Chromium's `--remote-debugging-pipe` (no TCP port at all), planned as a later hardening step.
- **The file picker appeared again**: the remembered path broke (XStreaming was moved or uninstalled). Pick it once more; the full package never shows this dialog.
- **In-app updates**: "Check for updates" in the panel downloads the new version, verifies SHA-256, closes the app normally, and auto-restarts to install; the `XStreaming/` base, remembered paths, and desktop shortcuts are all preserved. When the upstream base updates, download the new full package.

The full package adds one `XStreaming/` folder (the bundled base) over the standard one. In-app updates always download only the standard package and replace only the enhancement layer — `XStreaming/` stays untouched.

Every release also provides `SHA256SUMS-<version>.txt` and `SHA256SUMS.txt`, one line per zip. Verify after downloading:

```powershell
Get-FileHash .\xflow-<version>-win-x64.zip -Algorithm SHA256
```

GitHub access from mainland China can be unstable. In-app updates try `gh-proxy.com → ghfast.top → official direct` in order, and every package is verified against the official SHA-256 — a failed hash never installs. Manual downloads can use the same mirror prefixes, but **always compare SHA-256**.

> **Asset naming contract (the updater depends on it, don't change)**: tags must be `v<version>`; the standard package must be `xflow-<version>-win-<arch>.zip`; the full package must be `...-win-<arch>-full.zip`; checksums must be `SHA256SUMS-<version>.txt` and `SHA256SUMS.txt`. Auto-update only consumes the standard package.

## Features

Video pipeline:

- Window capture (WGC / DDA auto-switching) → duplicate-frame gating → NVIDIA NVOFA optical flow → display-rate synthesis → RCAS sharpening → overlay presentation
- Interpolates 30/60fps streams up to your monitor's refresh rate; scene cuts, black frames, and low-confidence areas fall back to the original frame automatically
- RCAS sharpens luma only by default, so 4:2:0 streams don't turn into red/green fringes
- UI clarity protection: HUD elements, maps, and text are excluded from interpolation

Interface & controls:

- Injected control panel; no XStreaming client files are modified
- Interpolation toggle, three effect levels, sharpening strength, audio/video sync, original/enhanced toggle, recording, fullscreen, live monitoring
- Hotkeys: F7 monitor, F8 menu, F9 record, F11 fullscreen, Esc closes the menu
- Monitor: source/output frame rate, interpolated frames, bitrate, network latency, packet loss, jitter, latency breakdown
- In-app updates: download, SHA-256 verification, restart-to-install, automatic rollback on failure

Experimental features (off by default, results vary by game):

- AI frame interpolation, VSR spatial reconstruction (EASU), tone enhancement, HDR output

### AI frame interpolation (experimental)

- The package bundles the AI scripts (`ai/` directory) but not the model — a TensorRT plan is large and GPU-architecture-specific. The ONNX model is provided as a separate asset on the release page (`rife_v46.onnx`, Practical-RIFE v4.6, MIT).
- Three steps to opt in:

  1. Download `rife_v46.onnx` from the release page and put it into `ai/model/` under the install directory;
  2. Install the one-time dependencies (needed for both compiling and running):

     ```
     pip install tensorrt-cu12-bindings tensorrt_cu12_libs nvidia-cuda-runtime nvidia-cuda-nvrtc cupy --extra-index-url https://pypi.nvidia.com
     ```

  3. Build the plan into `ai/model/`: `python ai/rebuild_plan.py` (takes 1–10 minutes).

- Turn on AI interpolation in the panel; the first model load takes a few dozen seconds. A TensorRT plan is compiled per GPU architecture — after a GPU upgrade, just rerun step 3. Missing dependencies or inference timeouts fall back to the optical-flow shader interpolator automatically; the panel reports the status honestly and nothing else is affected.

Without an NVIDIA RTX / NVOFA GPU: interpolation is unavailable; passthrough + sharpening still work, and the panel explains why.

## UI Preview

The screenshots come from headless-browser synthetic test renders — no real accounts or game content.

| Control panel | Monitor |
|:---:|:---:|
| ![Control panel](docs/assets/ui-menu.png) | ![Monitor](docs/assets/ui-monitor.png) |

## Build from Source

The canonical build runs in CI (GitHub Actions, windows-latest): MSVC main build + clang-cl cross-validation + unit tests + redline scan + gitleaks + dual-package packaging.

Without local MSVC you can build with zig (same sources, same warning flags as CI):

```powershell
python tools/build_local.py --zig <path to zig.exe>
```

The local build produces `build/local/xstreaming-engine.exe`; the release entry `xflow.exe` is built by CMake/CI.

The app layer runs TypeScript directly on Node 24 with zero third-party dependencies:

```powershell
node app/m4_test.ts
node app/enhance_host_test.ts
node app/m4_session_test.ts
node app/ui_logic_test.ts
node app/ui_render_test.ts
```

## Contributing

Issues for bugs and feature requests are welcome. For PRs, please open an issue first to discuss the approach; commit message prefixes are `engine:` / `app:` / `ci:` / `tools:` / `docs:`.

Read [CONTRIBUTING.md](CONTRIBUTING.md) before starting, especially the security red lines and the "close apps normally only" procedure.

## Red lines

1. `config.json`, account tokens, user data, and logs never enter the repo and are never printed.
2. NVIDIA SDK headers/DLLs and any third-party binaries never enter the repo.
3. **Close running apps normally only** (`CloseMainWindow` → wait for exit), never force-kill — force-killing once corrupted configs and cost a user their login.

## Third-party components

The full list and license texts live in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Main components:

| Component | Role | License |
|---|---|---|
| [Geocld/XStreamingDesktop](https://github.com/Geocld/XStreamingDesktop) | Base app; the full package bundles the official 1.10.3 portable build | MIT |
| Electron / Chromium | Base runtime; distributed inside the upstream portable package in the full package | MIT / BSD etc. |
| Node.js 24 | Script runtime bundled in release packages | MIT |
| AMD FidelityFX FSR1 (RCAS / EASU) | Sharpening and spatial reconstruction | MIT |
| NVIDIA NVOFA | Loaded at runtime from the user's driver; not distributed | NVIDIA driver component |

## License

MIT — see [LICENSE](LICENSE). This project contains derivative parts of Geocld/XStreamingDesktop with their copyright notices preserved; the upstream portable build bundled in the full package ships with its own license file as well.

---

For Simplified Chinese, see [README.md](README.md).
