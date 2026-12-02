// xs-launcher（M5 真机集成入口）：独立进程，asar 退役形态的总装。
//
//   node app/launch.mjs [--engine <exe>] [--app <exe>] [--port 9222] [--url-hint xbox.com] [--stream-always]
//
// 流程（§6.0 总览的落地）：
//   1. 单实例守卫（本机端口锁）：已有启动器在跑就直接退出。应用无单例锁，启动器此前也没有——
//      用户关掉应用后旧启动器会一直空转重试，下次打开应用时新旧两个一起贴上去打架
//   2. 调试端口决策（安全审阅风险 1：固定 9222 + 盲选首个 page 会把别的调试服务当注入目标）：
//      显式 --port > cdp-port.json 交接 > 9222 attach 兜底 > spawn 动态分配——每个候选都过
//      cdp_guard 属主校验（进程名 + 命令行调试参数 + 只听回环）才允许附着
//   3. 应用未带调试端口运行且给了 --app → 以动态分配的本地端口 --remote-debugging-port=<port> 拉起
//      （已在运行则复用；红线：本进程只 spawn 应用，绝不杀——关闭走应用自身）
//   4. 等调试端口就绪 → 校验属主 → 找 page target（url-hint 过滤；应用冷启动慢，最多等 3 分钟）
//   5. 找应用主窗 HWND（给引擎 --hwnd）
//   6. EnhanceHost spawn 引擎 + EngineSession attach 注入界面
//   7. 应用关闭（调试端口持续连不上）或引擎反复没了 → 干净退出，应用不动
// 零第三方依赖（node:child_process / node:net / node:readline）。
import { spawn, execFile, execFileSync } from 'node:child_process';
import { connect, createServer } from 'node:net';
import { existsSync } from 'node:fs';
import { createInterface } from 'node:readline';
import { resolve, dirname, join } from 'node:path';

import { EnhanceHost } from './enhance_host.ts';
import { EngineSession } from './engine_session.ts';
import { fetchTargets, pickPageTarget } from './cdp_client.ts';
import { parsePortInput, pickFreePort, probeAppDebugPort, toVerdict, verifyCdpOwner } from './cdp_guard.ts';
import { UpdateService } from './update/service.ts';
import { beginApply } from './update/apply.ts';
import { backupDir, loadCdpPortState, loadUpdateState, logsDir, saveCdpPortState, SCHEMA_VERSION, statePath } from './update/state.ts';
import { readLocalVersion } from './version.ts';
import { powershellPath } from './powershell.ts';
import { appProcessName, appWorkingDir } from './app_path.ts';

// ---- CLI ----
const argValue = (name) => {
  const i = process.argv.indexOf(name);
  if (i >= 0 && i + 1 < process.argv.length) return process.argv[i + 1];
  const prefix = name + '=';
  const eq = process.argv.find((a) => a.startsWith(prefix));
  return eq ? eq.slice(prefix.length) : undefined;
};
const enginePath = resolve(argValue('--engine') ?? 'build/local/xstreaming-engine.exe');
const appPathArg = argValue('--app');
// 绝对化：spawn 带 cwd 选项时，相对 exe 路径按子进程 cwd 解析会错位（冒烟实测 ENOENT）
const appPath = appPathArg ? resolve(appPathArg) : appPathArg; // 可选：应用 exe（未运行时自动拉起）
// --port 显式指定：过整数闸后必须校验通过才能用（端口被别的程序占用 → fail loud，
// 绝不静默回落——用户指名要的端口被顶掉，静默换端口只会掩盖问题）
const portRaw = argValue('--port');
const portArgGiven = portRaw !== undefined;
let explicitPort = null;
if (portArgGiven) {
  explicitPort = parsePortInput(portRaw);
  if (explicitPort === null) {
    console.error(`[xs-launcher] invalid --port: ${portRaw} (must be an integer 1-65535)`);
    process.exit(2);
  }
}
const urlHint = argValue('--url-hint') ?? 'xbox.com';
const streamAlways = process.argv.includes('--stream-always'); // 调试：不在串流页也启用增强

if (!existsSync(enginePath)) {
  console.error(`[xs-launcher] engine not found: ${enginePath}`);
  process.exit(2);
}

const log = (line) => console.log(`[xs-launcher] ${line}`);
const urlHost = (u) => { try { return new URL(u).host || 'unknown'; } catch { return 'unknown'; } };
const procName = appPath ? appProcessName(appPath) : 'xstreaming';

// ---- 1：单实例守卫（端口锁）。锁端口被别的程序占着时不拦，只告警 ----
// 注意：来探测的第二个实例读完横幅立刻走，锁这边的连接套接字会收到连接重置——必须接住，
// 否则一个没人处理的 error 事件就把正在服务的启动器整个带崩（真机复现：双击两次快捷方式）。
const LOCK_PORT = 9321;
const LOCK_BANNER = (pid) => `xs-launcher ${pid}\n`;
const swallow = () => {};
const lockServer = createServer((socket) => {
  socket.on('error', swallow);
  socket.end(LOCK_BANNER(process.pid));
});
lockServer.on('error', swallow);
const locked = await new Promise((resolveLock) => {
  lockServer.once('error', () => resolveLock(false));
  lockServer.listen(LOCK_PORT, '127.0.0.1', () => resolveLock(true));
});
if (!locked) {
  const owner = await new Promise((resolveOwner) => {
    const s = connect(LOCK_PORT, '127.0.0.1');
    let buf = '';
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      s.destroy();
      resolveOwner(buf);
    };
    s.once('data', (d) => {
      buf += d.toString();
      finish();
    });
    s.once('end', finish);
    s.once('error', finish);
    setTimeout(finish, 1500);
  });
  const m = /^xs-launcher (\d+)/.exec(owner);
  if (m) {
    // 退出码 3：start.ps1 据此弹"已有启动器在运行"的提示（静默退出会让用户以为坏了）
    log(`another launcher is already running (pid ${m[1]}) — exit`);
    process.exit(3);
  }
  log(`warning: lock port ${LOCK_PORT} is used by another program; running without the single-instance guard`);
}

// ---- 2：调试端口决策（动态分配 + 属主校验，安全审阅风险 1 的核心修复）----
// 候选顺序，每个候选都必须过 verifyCdpOwner（进程名 + 命令行调试参数 + 只听回环）
// 才允许附着——9222 被别的 Chromium/Electron 占着时校验必然 mismatch，拒绝注入：
//   1. 显式 --port：被外部程序占用 → exit(2) fail loud，不静默回落
//   2. cdp-port.json：上个启动器留下的端口（更新器重启链 / 二次启动的 attach 交接）
//   3. 反查应用实际监听的调试端口（存储失效但应用带端口在跑的场景）
//   4. 9222 attach 兜底：应用没给路径而我们不知道端口（老版本/手动带参启动的过渡期）
//   5. spawn 路径：pickFreePort 动态分配（见下面 --app 分支）
let cdpPort = 0;
let spawnedPid = null; // 本进程 spawn 的应用主进程 PID（诊断用；应用重启换 PID 合法）
let attachMode = false; // 决策阶段已找到"属于应用"的调试端口 → 跳过 spawn 分支

// 探测一个候选端口：'ok'（校验通过）/ 'foreign'（可达但属主不符）/ 'dead'（没人听）
async function probePort(port) {
  try {
    const targets = await fetchTargets(port);
    if (!targets.length) return 'dead';
  } catch {
    return 'dead';
  }
  const v = await verifyCdpOwner(port, procName);
  if (v.kind === 'ok') return 'ok';
  log(`cdp port ${port} owner check: ${v.reason}`);
  // mismatch 才是"确证被别人持有"；no-listener/indeterminate 都按"此候选不可用"处理，
  // 落到下一候选——不能把查询基础设施抖动误报成"被别的程序占用"（终审 P2）
  return v.kind === 'mismatch' ? 'foreign' : 'dead';
}

// EngineSession attach 前的属主校验：30s TTL 缓存——页面导航触发的 WS 重连频繁，
// 不能每次都起一个 PowerShell 进程。缓存按端口记，onGone/stopEngine 时作废；
// 校验结果不带 PID 等值（应用重启换 PID 合法，靠进程名+命令行参数锁定身份）。
const VERIFY_TTL_MS = 30000;
const verifyCache = { port: 0, at: 0 };
function invalidateVerify() {
  verifyCache.port = 0;
}
async function verifyPort(port) {
  if (verifyCache.port === port && Date.now() - verifyCache.at < VERIFY_TTL_MS) {
    return { ok: true, fatal: false };
  }
  const v = await verifyCdpOwner(port, procName);
  if (v.kind === 'ok') {
    verifyCache.port = port;
    verifyCache.at = Date.now();
  } else {
    log(`cdp port ${port} owner check: ${v.reason}`);
  }
  return toVerdict(v);
}

if (portArgGiven) {
  const st = await probePort(explicitPort);
  if (st === 'foreign') {
    console.error(`[xs-launcher] --port ${explicitPort} is held by another program — refusing to use it`);
    process.exit(2);
  }
  cdpPort = explicitPort;
  if (st === 'ok') {
    attachMode = true;
    log(`attaching via --port ${explicitPort}`);
  }
} else {
  const saved = loadCdpPortState();
  if (saved) {
    const st = await probePort(saved.port);
    if (st === 'ok') {
      attachMode = true;
      cdpPort = saved.port;
      log(`attaching to app already running on port ${saved.port}`);
    }
    // 存储端口失效/易主 → 落到下面的统一反查 + 9222 兜底
  }
  if (!cdpPort) {
    // 反查应用实际监听的调试端口（存储失效/被删但应用带端口在跑；cmdline 校验兜底防误认）
    const found = await probeAppDebugPort(procName);
    if (found !== null) {
      attachMode = true;
      cdpPort = found;
      log(`adopting app's actual debug port ${found}`);
      saveCdpPortState({ schema: SCHEMA_VERSION, port: found, pid: null, at: Date.now() });
    } else {
      // 9222 兜底：只用于"应用在跑但没人知道端口"（老版本启动器/手动带参启动的过渡期）。
      // 同样过属主校验：不是应用的调试服务一样拒绝。
      const st = await probePort(9222);
      if (st === 'ok') {
        attachMode = true;
        cdpPort = 9222;
        log('attaching via default port 9222');
      } else if (st === 'foreign') {
        // 有程序占着 9222 但不是应用的调试服务：不能注入它，也不能确认应用状态——
        // 交给后续分支处理（有 --app 且应用没跑就 spawn 动态端口；否则明确报错退出）
        log('default port 9222 is held by another program — skipping it');
      }
    }
  }
}

// ---- 4：等调试端口就绪 + 校验属主 + page target（冷启动慢：最多等 3 分钟）----
// 属主校验只在首次拿到 targets 时做一次（不在 500ms 轮询里反复起 PowerShell）；
// /json 迟迟不通时限次探测属主，快速识别"端口被占但不应答"的死局——
// Chromium bind 失败是静默的：应用照常跑，调试端口永远不会就绪，不能空转到超时。
async function waitTargets(timeoutMs = 180000) {
  const t0 = Date.now();
  const probeAt = [10000, 30000]; // T+10s / T+30s 各探测一次
  let verified = false;
  let probeIdx = 0;
  for (;;) {
    let targets = null;
    try {
      targets = await fetchTargets(cdpPort);
    } catch {
      /* 端口未就绪 */
    }
    if (targets && targets.length) {
      if (!verified) {
        const v = await verifyCdpOwner(cdpPort, procName);
        if (v.kind !== 'ok') {
          console.error(`[xs-launcher] debug port ${cdpPort} failed owner check: ${v.reason}`);
          process.exit(2);
        }
        verified = true;
        if (spawnedPid !== null) {
          saveCdpPortState({ schema: SCHEMA_VERSION, port: cdpPort, pid: spawnedPid, at: Date.now() });
        }
      }
      try {
        return pickPageTarget(targets, urlHint);
      } catch {
        /* 目标还没出现（原生页尚未开/全是内部页），继续等 */
      }
    } else if (probeIdx < probeAt.length && Date.now() - t0 >= probeAt[probeIdx]) {
      probeIdx += 1;
      const v = await verifyCdpOwner(cdpPort, procName);
      if (v.kind === 'mismatch') {
        console.error(
          `[xs-launcher] port ${cdpPort} is held by another program and not answering /json — ` +
            'the app either is not running with a debug port or lost the port race; exiting',
        );
        process.exit(2);
      }
    }
    if (Date.now() - t0 > timeoutMs) {
      console.error(`[xs-launcher] cdp /json timeout on port ${cdpPort} — is the app running with --remote-debugging-port=${cdpPort}?`);
      process.exit(2);
    }
    await new Promise((r) => setTimeout(r, 500));
  }
}

// 应用是否已有进程（没有调试端口时不要盲目再 spawn 一个：基座没有单例锁）
function hasProcess(processName) {
  const name = String(processName || '').replace(/[^A-Za-z0-9_.-]/g, '');
  if (!name) return Promise.resolve(false);
  return new Promise((resolve) => {
    execFile(
      powershellPath(),
      ['-NoProfile', '-NonInteractive', '-Command',
        `@(Get-Process -Name '${name}' -ErrorAction SilentlyContinue).Count`],
      { windowsHide: true, timeout: 8000 },
      (err, stdout) => resolve(!err && Number(String(stdout).trim()) > 0),
    );
  });
}

// ---- 5：找应用主窗 HWND（Get-Process MainWindowHandle，最简可靠路径）----
// windowsHide 必加：隐藏链（wscript→cmd→node）里 powershell 分配控制台可能永久
// 阻塞（真机复现 = 整链卡死在首个 await，一行日志都没有）；execFile timeout +
// 2s 重试兜底——引擎 live 模式必须要 hwnd，这里不能放空枪。
function findMainWindowHWND(processName, timeoutMs = 20000) {
  const safeName = String(processName || '').replace(/[^A-Za-z0-9_.-]/g, '');
  if (!safeName) return Promise.resolve(null);
  return new Promise((resolvePromise) => {
    const t0 = Date.now();
    const attempt = () => {
      execFile(
        powershellPath(),
        [
          '-NoProfile',
          '-Command',
          `(Get-Process ${safeName} -ErrorAction SilentlyContinue | ` +
            'Where-Object { $_.MainWindowHandle -ne 0 } | ' +
            'Select-Object -First 1 -ExpandProperty MainWindowHandle)',
        ],
        { windowsHide: true, timeout: 8000 },
        (err, stdout) => {
          const h = err ? null : String(stdout).trim();
          if (h && h !== '0') return resolvePromise(h);
          if (Date.now() - t0 > timeoutMs) return resolvePromise(null);
          setTimeout(attempt, 2000);
        },
      );
    };
    attempt();
  });
}

// ---- 3：应用未运行且给了 --app → 以动态分配的调试端口拉起（红线：只 spawn，不杀——关闭走应用自身）----
// attachMode（决策阶段已附着）时整段跳过：应用在跑且带我们的调试端口，绝不能再 spawn 一个
if (appPath && !attachMode) {
  if (!existsSync(appPath)) {
    log('selected XStreaming.exe does not exist; delete app-path.txt and pick it again');
    process.exit(2);
  }
  if (await hasProcess(procName)) {
    // 应用在跑而决策阶段没找到任何属于它的调试端口 = 手动开的、没带调试参数。
    // 与旧行为一致立即退出（用户重启应用走 XFlow 快捷方式即可带上端口）。
    log('XStreaming is already running without the debug port; close it normally and run this again');
    process.exit(2);
  }
  if (!cdpPort) {
    // 没有显式端口且存储/兜底都不可用：动态分配（OS 挑空闲回环端口，
    // bind 前的竞态窗口由 waitTargets 的属主校验兜底）
    cdpPort = await pickFreePort();
    log(`using dynamic debug port ${cdpPort}`);
  }
  // stdio 全 ignore + detached（真机教训：应用主进程往 stdout 写日志，
  // 管道关闭 = EPIPE = 主进程未捕获异常弹窗死亡。绝不给它可关闭的管道）
  log(`spawning app with --remote-debugging-port=${cdpPort}`);
  const child = spawn(appPath, [`--remote-debugging-port=${cdpPort}`], {
    // cwd 必须是应用目录（真机实测：错误 cwd 下应用的密钥/认证加载失败 →
    // 进程早期退出 → 调试端口永不常驻——checkAuthentication 是 cwd 敏感路径）
    cwd: appWorkingDir(appPath),
    stdio: ['ignore', 'ignore', 'ignore'],
    detached: true,
  });
  spawnedPid = typeof child.pid === 'number' ? child.pid : null;
  child.on('error', (err) => {
    const code = err && err.code ? err.code : 'error';
    log(`failed to start XStreaming (${code}); check the path and pick it again`);
    process.exit(2);
  });
  child.unref();
}

if (!cdpPort) {
  // attach-only（没给 --app）且所有候选端口都失败：应用要么没跑，要么没带调试端口
  log('no debug port owned by XStreaming was found — start XStreaming via the XFlow shortcut (it adds the debug port), or pass --port');
  process.exit(2);
}

const target = await waitTargets();
log(`page target: ${urlHost(target.url)}`);

let hwndStr = await findMainWindowHWND(procName);
log(`app hwnd: ${hwndStr ?? 'not found'}`);

// ---- 6：引擎 + 会话（onMessage 构造期接线——EnhanceHost 只读 opts.onMessage，用 ref 解循环）----
let host = null;
let session = null;
let updateService = null;
let applyingUpdate = false;
let engineGone = 0;
let switchingEngine = false;
const MAX_ENGINE_RESTART_ROUNDS = 3;

function stopEngine() {
  if (session) session.stop();
  if (host) host.stop();
  session = null;
  host = null;
  invalidateVerify(); // 端口状态可能已变：别让 TTL 缓存放行下一次 attach
}

function handleUpdateAction(msg) {
  if (!updateService) return;
  const action = msg && msg.action;
  if (action === 'consent') {
    updateService.consent();
    void updateService.manualCheck();
  } else if (action === 'check') {
    void updateService.manualCheck();
  } else if (action === 'download') {
    void updateService.startDownload();
  } else if (action === 'cancel') {
    updateService.cancelDownload();
  } else if (action === 'ignore') {
    updateService.ignoreVersion(msg.tag);
  } else if (action === 'auto') {
    const enabled = msg.enabled === true;
    updateService.setAutoCheck(enabled);
    if (enabled) {
      updateService.consent();
      void updateService.maybeAutoCheck(true);
    }
  } else if (action === 'apply') {
    const pending = updateService.getPending();
    if (!pending) {
      log('update: apply requested but there is no verified package');
      return;
    }
    const installDir = dirname(enginePath);
    const bundled = join(installDir, 'XStreaming', 'XStreaming.exe');
    const appExe = appPath && existsSync(appPath) ? appPath : (existsSync(bundled) ? bundled : null);
    const enginePid = host ? host.pid : null;
    const paths = updateService.getPaths();
    log(`update: closing app and starting updater (${pending.tag})`);
    applyingUpdate = true;
    void beginApply({
      installDir,
      pending,
      oldVersion: readLocalVersion(),
      enginePid,
      launcherCmd: join(installDir, 'xflow.cmd'),
      appExe,
      statePath: paths.statePath,
      backupDir: backupDir(),
      logsDir: logsDir(),
      stopEngine: () => stopEngine(),
    }).then((result) => {
      if (!result.ok) {
        applyingUpdate = false;
        log('update: apply aborted (' + (result.error || 'unknown') + ')');
        if (session) {
          session.pushUpdate({
            ...updateService.getSnapshot(),
            phase: 'failed',
            error: result.error === 'verify' ? 'verify' : (result.error === 'install-dir' ? 'install' : 'apply'),
            message: result.message || '无法启动更新器',
          });
        }
        return;
      }
      log('update: updater started; launcher exiting so files can be replaced');
      setTimeout(() => process.exit(0), 300);
    }).catch((e) => {
      applyingUpdate = false;
      log('update: apply crashed');
    });
  }
}

function startEngine() {
  host = new EnhanceHost({
    exePath: enginePath,
    args: hwndStr ? ['--hwnd', hwndStr] : [],
    heartbeatTimeoutMs: 2000,
    onMessage: (m) => session && session.onEngineMessage(m),
    onLog: (l) => log('engine: ' + l),
    onGone: (reason) => {
      engineGone += 1;
      log(`engine gone (${engineGone}/${MAX_ENGINE_RESTART_ROUNDS}): ${reason}`);
      if (engineGone >= MAX_ENGINE_RESTART_ROUNDS) {
        log('engine keeps dying — exiting (app untouched)');
        stopEngine();
        process.exit(1);
      }
      stopEngine();
      setTimeout(startEngine, 3000); // 整体重来一轮（新 host + 新会话；会话重注入是幂等的）
    },
  });
  session = new EngineSession(host, {
    cdpPort,
    urlHint,
    verifyPort, // attach 前属主校验（mismatch → 立即 onGone，绝不注入外部调试服务）
    onSessionLost: invalidateVerify, // WS 断线重连前作废缓存：断线期间端口可能已易主
    streamAlways,
    onUpdateAction: handleUpdateAction,
    updateSnapshot: () => (updateService ? updateService.getSnapshot() : null),
    onLog: (l) => log(l),
    onReady: ({ interp, gpu }) => log(`engine ready: interp=${interp} gpu=${gpu}`),
    onGone: (reason) => {
      // 更新安装期间应用是我们主动关的：不要在这里 process.exit，否则会抢在更新器启动前退出。
      if (applyingUpdate) {
        log(`app gone during update apply (${reason}) — waiting for updater spawn`);
        return;
      }
      // 调试端口被别的程序确定性抢走：独立退出码 4（start.ps1 有专属文案），
      // 不与"应用正常关闭"（exit 0）混为一谈——红线：绝不注入外部调试服务
      if (reason === 'cdp port owner changed') {
        console.error('[xs-launcher] debug port ownership changed — another program took the port; exiting');
        stopEngine();
        process.exit(4);
      }
      // 应用关了（或一直连不上调试端口）：干净退出。应用不动，红线。
      log(`app gone (${reason}) — exiting (app untouched)`);
      stopEngine();
      process.exit(0);
    },
    onReattach: () => {
      // 应用关了又开、本启动器还活着：新窗口的句柄不一样，旧引擎盯着的是已销毁的窗口——
      // 必须换目标重来（否则界面贴上了、增强却采集不到画面）
      if (switchingEngine) return;
      switchingEngine = true;
      log('app re-attached — restarting the engine against the new window');
      stopEngine();
      findMainWindowHWND(procName)
        .then((h) => {
          hwndStr = h;
          log(`app hwnd (new): ${h ?? 'not found'}`);
        })
        .finally(() => {
          switchingEngine = false;
          startEngine();
        });
    },
  });
  session.startAttachLoop();
  try {
    host.start();
  } catch (e) {
    // 引擎 exe 损坏/无法创建进程（更新中断的典型残留）：spawn 同步 throw，
    // 不接住就是裸崩堆栈。stopEngine 一并停掉已起的 attach 循环，按配置级错误退出。
    log(`engine failed to start (${e && e.code ? e.code : 'error'}); check xstreaming-engine.exe and reinstall`);
    stopEngine();
    process.exit(2);
  }
}

function recoverInterruptedApply() {
  try {
    const st = loadUpdateState();
    if (!st.apply || st.apply.phase === 'done') return;
    const installDir = dirname(enginePath);
    const applyPs1 = join(installDir, 'updater', 'apply.ps1');
    if (!existsSync(applyPs1)) {
      log('update: interrupted apply detected but updater/apply.ps1 is missing');
      return;
    }
    log(`update: recovering interrupted apply (${st.apply.phase})`);
    execFileSync(
      powershellPath(),
      ['-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', applyPs1,
        '-Recover', '-InstallDir', installDir, '-StatePath', statePath(), '-LogPath', join(logsDir(), 'update.log')],
      { windowsHide: true, timeout: 120000 },
    );
    log('update: recovery finished');
  } catch (e) {
    log('update: recovery failed');
  }
}

recoverInterruptedApply();

updateService = new UpdateService({
  currentVersion: readLocalVersion(),
  onSnapshot: (s) => {
    if (session) session.pushUpdate(s);
  },
  log: (l) => log('update: ' + l),
});
void updateService
  .init()
  .then(async () => {
    if (!updateService) return;
    if (updateService.getSnapshot().phase === 'downloading') {
      await updateService.resumeDownload();
    } else {
      await updateService.maybeAutoCheck(true);
    }
  })
  .catch(() => log('update: init failed'));

startEngine();
log('running —— Ctrl+C 退出（引擎走正常关闭；应用不动）');

process.on('SIGINT', () => {
  log('SIGINT: 停止引擎与注入（应用不动）');
  stopEngine();
  process.exit(0);
});

// stdin 挂一个 readline（与旧行为一致）。注意不能拿「stdin 关闭」当退出信号：
// 桌面快捷方式那条隐藏链（wscript→cmd→node）下 stdin 可能是空设备，一启动就是关闭态。
// 进程存活由心跳监督的定时器、CDP 套接字和单实例端口锁撑着。
createInterface({ input: process.stdin });
