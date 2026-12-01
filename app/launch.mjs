// xs-launcher（M5 真机集成入口）：独立进程，asar 退役形态的总装。
//
//   node app/launch.mjs [--engine <exe>] [--app <exe>] [--port 9222] [--url-hint xbox.com] [--stream-always]
//
// 流程（§6.0 总览的落地）：
//   1. 单实例守卫（本机端口锁）：已有启动器在跑就直接退出。应用无单例锁，启动器此前也没有——
//      用户关掉应用后旧启动器会一直空转重试，下次打开应用时新旧两个一起贴上去打架
//   2. 应用未带调试端口运行且给了 --app → 以 --remote-debugging-port=<port> 拉起
//      （已在运行则复用；红线：本进程只 spawn 应用，绝不杀——关闭走应用自身）
//   3. 等调试端口就绪 → 找 page target（url-hint 过滤；应用冷启动慢，最多等 3 分钟）
//   4. 找应用主窗 HWND（给引擎 --hwnd）
//   5. EnhanceHost spawn 引擎 + EngineSession attach 注入界面
//   6. 应用关闭（调试端口持续连不上）或引擎反复没了 → 干净退出，应用不动
// 零第三方依赖（node:child_process / node:net / node:readline）。
import { spawn, execFile, execFileSync } from 'node:child_process';
import { connect, createServer } from 'node:net';
import { existsSync } from 'node:fs';
import { createInterface } from 'node:readline';
import { resolve, dirname, join } from 'node:path';

import { EnhanceHost } from './enhance_host.ts';
import { EngineSession } from './engine_session.ts';
import { fetchTargets } from './cdp_client.ts';
import { UpdateService } from './update/service.ts';
import { beginApply } from './update/apply.ts';
import { backupDir, logsDir, loadUpdateState, statePath } from './update/state.ts';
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
const appPath = argValue('--app'); // 可选：应用 exe（未运行时自动拉起）
const cdpPort = Number(argValue('--port') ?? 9222);
const urlHint = argValue('--url-hint') ?? 'xbox.com';
const streamAlways = process.argv.includes('--stream-always'); // 调试：不在串流页也启用增强

if (!existsSync(enginePath)) {
  console.error(`[xs-launcher] engine not found: ${enginePath}`);
  process.exit(2);
}

const log = (line) => console.log(`[xs-launcher] ${line}`);
const urlHost = (u) => { try { return new URL(u).host || 'unknown'; } catch { return 'unknown'; } };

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

// ---- 3：应用调试端口就绪 + page target（冷启动慢：最多等 3 分钟）----
async function waitTargets(timeoutMs = 180000) {
  const t0 = Date.now();
  for (;;) {
    try {
      const targets = await fetchTargets(cdpPort);
      const hit = targets.find((t) => t.type === 'page' && t.url.includes(urlHint));
      if (hit) return hit;
      // hint 不中（原生应用页面 = app:// scheme，不含 xbox.com）→ 首个 page 兜底
      const page = targets.find((t) => t.type === 'page' && t.webSocketDebuggerUrl);
      if (page) return page;
    } catch {
      /* 端口未就绪 */
    }
    if (Date.now() - t0 > timeoutMs) throw new Error('cdp /json timeout');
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

// ---- 4：找应用主窗 HWND（Get-Process MainWindowHandle，最简可靠路径）----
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

// ---- 2：应用未运行且给了 --app → 以调试端口拉起（红线：只 spawn，不杀——关闭走应用自身）----
if (appPath) {
  const running = await (async () => {
    try {
      await fetchTargets(cdpPort);
      return true;
    } catch {
      return false;
    }
  })();
  if (!running) {
    if (!existsSync(appPath)) {
      log('selected XStreaming.exe does not exist; delete app-path.txt and pick it again');
      process.exit(2);
    }
    const appName = appProcessName(appPath);
    if (await hasProcess(appName)) {
      log('XStreaming is already running without the debug port; close it normally and run this again');
      process.exit(2);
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
    child.on('error', (err) => {
      const code = err && err.code ? err.code : 'error';
      log(`failed to start XStreaming (${code}); check the path and pick it again`);
      process.exit(2);
    });
    child.unref();
  }
}

const target = await waitTargets();
log(`page target: ${urlHost(target.url)}`);

const procName = appPath ? appProcessName(appPath) : 'xstreaming';
let hwndStr = await findMainWindowHWND(procName);
log(`app hwnd: ${hwndStr ?? 'not found'}`);

// ---- 5：引擎 + 会话（onMessage 构造期接线——EnhanceHost 只读 opts.onMessage，用 ref 解循环）----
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
  host.start();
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
