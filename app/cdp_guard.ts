// CDP 调试端口安全护栏（安全审阅风险 1）：动态端口分配 + 属主校验。
//
// 背景：应用以 --remote-debugging-port=<port> 暴露 CDP，该端口对本机进程无鉴权。
// 固定 9222 会被其他 Chromium/Electron 程序误占，启动器可能把别的调试服务当成
// 目标并往里注入 JavaScript——所以注入前必须确认：
//   1. 端口的 LISTEN 属主确实是目标应用（进程名精确匹配 + 命令行带调试参数）
//   2. 只监听回环地址（127.0.0.1 / ::1）
// 职责划分：
//   - pickFreePort       spawn 前挑 OS 分配的空闲回环端口（bind 前的窗口由属主校验兜底）
//   - parsePortInput     一切外部来源（CLI / cdp-port.json）的端口先过整数闸再进
//                        PowerShell 命令行——json 同用户可写，是真实的命令注入入口
//   - verifyCdpOwner     校验端口属主；SO_REUSEADDR 共绑时多行监听全部要过关
//   - probeAppDebugPort  存储端口失效但应用在跑时，反查应用实际的调试端口
// 零第三方依赖（node:net / node:child_process）。
import { connect, createServer } from 'node:net';
import { execFile } from 'node:child_process';

import { powershellPath } from './powershell.ts';

// ---- 端口整数闸：非法输入一律拒绝，绝不拼接进命令行 ----
export function parsePortInput(v: unknown): number | null {
  const s = typeof v === 'number' ? String(v) : typeof v === 'string' ? v.trim() : '';
  if (!/^\d+$/.test(s)) return null;
  const n = Number(s);
  return Number.isInteger(n) && n >= 1 && n <= 65535 ? n : null;
}

// 进程名清洗：只留文件名字符。expectedName 永远不进 PowerShell 命令行（只在 JS 侧比对），
// 清洗是为了诊断输出与比对的口径一致。
function sanitizeName(name: string): string {
  return String(name || '').replace(/[^A-Za-z0-9_.-]/g, '');
}

const isLoopback = (addr: string) => addr === '127.0.0.1' || addr === '::1';

// ---- 动态端口：OS 分配 + 关闭后确认确实空出来（竞态窗口压到最小）----
function listenOnce(): Promise<number> {
  return new Promise((resolvePromise, rejectPromise) => {
    const server = createServer();
    server.once('error', rejectPromise);
    server.listen(0, '127.0.0.1', () => {
      const port = (server.address() as { port: number }).port;
      server.close(() => resolvePromise(port));
    });
  });
}

// 关闭后端口应立即拒绝连接；若被别的进程瞬间抢走（罕见）就换一个
function confirmClosed(port: number): Promise<boolean> {
  return new Promise((resolve) => {
    const s = connect(port, '127.0.0.1');
    s.once('connect', () => {
      s.destroy();
      resolve(false);
    });
    s.once('error', () => resolve(true));
    // 超时也算空（连接挂起说明没人立即接受——应用 bind 时会失败重试，属主校验兜底）
    setTimeout(() => {
      s.destroy();
      resolve(true);
    }, 500);
  });
}

export async function pickFreePort(): Promise<number> {
  for (let i = 0; i < 5; ++i) {
    const port = await listenOnce();
    if (await confirmClosed(port)) return port;
  }
  throw new Error('pickFreePort: picked ports keep getting taken');
}

// ---- 属主校验 ----
export type OwnerVerifyKind = 'ok' | 'mismatch' | 'no-listener' | 'indeterminate';

export interface OwnerVerifyResult {
  kind: OwnerVerifyKind;
  reason: string;
  owner?: string; // 实际属主进程名（诊断用）
  pid?: number;
  localAddress?: string;
}

/**
 * EngineSession.verifyPort 的判定契约：
 *   ok            → 放行
 *   mismatch      → 端口被别的进程持有（确定性失败，立即放弃，不重试）
 *   no-listener   → 暂时没人听（应用可能在重启，按"连不上"重试）
 *   indeterminate → 查询基础设施失败（超时/进程查询为空），按"连不上"重试
 */
export interface PortVerifyVerdict {
  ok: boolean;
  fatal: boolean;
}

export function toVerdict(r: OwnerVerifyResult): PortVerifyVerdict {
  if (r.kind === 'ok') return { ok: true, fatal: false };
  return { ok: false, fatal: r.kind === 'mismatch' };
}

// 探针输出行：LocalAddress|pid|ProcessName|CommandLine（CommandLine 可能自带 |，归入末段）
function buildOwnerScript(port: number): string {
  return [
    "$ErrorActionPreference='SilentlyContinue'",
    '$c = @(Get-NetTCPConnection -LocalPort ' + port + ' -State Listen)',
    "if ($c.Count -eq 0) { 'NOLISTENER' } else {",
    '  foreach ($row in $c) {',
    "    $p = Get-CimInstance Win32_Process -Filter ('ProcessId=' + $row.OwningProcess)",
    "    $name = ''; $cmd = ''",
    "    if ($p) { $name = [string]$p.Name; if ($p.CommandLine) { $cmd = [string]$p.CommandLine } }",
    "    ('{0}|{1}|{2}|{3}' -f $row.LocalAddress, $row.OwningProcess, $name, $cmd)",
    '  }',
    '}',
  ].join('; ');
}

function runProbe(script: string): Promise<string> {
  const attempt = () =>
    new Promise<string>((resolve, reject) => {
      execFile(
        powershellPath(),
        ['-NoProfile', '-NonInteractive', '-Command', script],
        { windowsHide: true, timeout: 8000, maxBuffer: 1024 * 1024 },
        (err, stdout) => (err ? reject(err) : resolve(String(stdout))),
      );
    });
  // 一次重试兜底 PowerShell 冷启动/AV 扫描抖动；仍失败按 indeterminate 上抛
  return attempt().catch(
    () =>
      new Promise<string>((resolve, reject) => {
        setTimeout(() => attempt().then(resolve, reject), 1500);
      }),
  );
}

const stripExe = (name: string) => name.replace(/\.exe$/i, '');

/** 校验 <port> 上的调试服务属于 <expectedName> 且只听回环。输入必须先过 parsePortInput。 */
export async function verifyCdpOwner(port: number, expectedName: string): Promise<OwnerVerifyResult> {
  const safeName = sanitizeName(expectedName);
  if (!Number.isInteger(port) || port < 1 || port > 65535 || !safeName) {
    return { kind: 'indeterminate', reason: 'bad verify input' };
  }
  let out: string;
  try {
    out = await runProbe(buildOwnerScript(port));
  } catch (e) {
    return { kind: 'indeterminate', reason: 'probe failed: ' + String(e).slice(0, 120) };
  }
  const lines = out.split(/\r?\n/).map((l) => l.trim()).filter(Boolean);
  if (lines.length === 1 && lines[0] === 'NOLISTENER') {
    return { kind: 'no-listener', reason: 'no listener on port ' + port };
  }
  const rows: { addr: string; pid: number; name: string; cmd: string }[] = [];
  for (const line of lines) {
    const m = /^([^|]+)\|(\d+)\|([^|]*)\|(.*)$/.exec(line);
    if (m) rows.push({ addr: m[1].trim(), pid: Number(m[2]), name: m[3].trim(), cmd: m[4] });
  }
  if (!rows.length) {
    return { kind: 'indeterminate', reason: 'unparseable probe output' };
  }
  // 回环：任何一行绑在非回环地址上都拒绝（应用可能被带了 --remote-debugging-address）
  const nonLoop = rows.find((r) => !isLoopback(r.addr));
  if (nonLoop) {
    return {
      kind: 'mismatch',
      reason: 'port ' + port + ' listens on non-loopback ' + nonLoop.addr,
      pid: nonLoop.pid,
      localAddress: nonLoop.addr,
    };
  }
  // 属主：共绑（Windows SO_REUSEADDR）时多行多 PID，一行不匹配即整体拒绝
  const expected = stripExe(safeName).toLowerCase();
  for (const r of rows) {
    const actual = stripExe(r.name).toLowerCase();
    if (!actual) {
      // 进程查询为空（瞬退/高完整性读不到）→ 不可判定，不与"确实不是目标"混为一谈
      return { kind: 'indeterminate', reason: 'process query failed for pid ' + r.pid };
    }
    if (actual !== expected) {
      return {
        kind: 'mismatch',
        reason: 'port ' + port + ' owned by ' + r.name + ' (pid ' + r.pid + '), expected ' + safeName,
        owner: r.name,
        pid: r.pid,
        localAddress: r.addr,
      };
    }
    if (!r.cmd) {
      return { kind: 'indeterminate', reason: 'command line unreadable for pid ' + r.pid };
    }
    if (!r.cmd.includes('--remote-debugging-port=' + port)) {
      return {
        kind: 'mismatch',
        reason: 'pid ' + r.pid + ' command line has no --remote-debugging-port=' + port,
        owner: r.name,
        pid: r.pid,
        localAddress: r.addr,
      };
    }
  }
  const hit = rows[0];
  return {
    kind: 'ok',
    reason: 'pid ' + hit.pid + ' (' + hit.name + ') on ' + hit.addr,
    owner: hit.name,
    pid: hit.pid,
    localAddress: hit.addr,
  };
}

// ---- 反查：应用在跑但存储端口失效 → 找它实际监听的调试端口 ----

// 输出行：port|pid（只回"进程命令行带调试参数 且 在回环监听"的行——
// 用户开着的普通浏览器没有调试参数，在这里就被滤掉，不浪费 JS 侧探针）
function buildProbePortsScript(exeName: string): string {
  // exeName 已过 sanitizeName（无引号字符），WQL 单引号字面量安全
  return [
    "$ErrorActionPreference='SilentlyContinue'",
    "$exe = '" + exeName + "'",
    "$procs = @(Get-CimInstance Win32_Process -Filter ('Name = ''' + $exe + ''''))",
    'foreach ($p in $procs) {',
    "  if (-not $p.CommandLine) { continue }",
    "  if ($p.CommandLine.ToString().IndexOf('--remote-debugging-port=') -lt 0) { continue }",
    '  $conns = @(Get-NetTCPConnection -OwningProcess $p.ProcessId -State Listen)',
    '  foreach ($c in $conns) {',
    "    if ($c.LocalAddress -ne '127.0.0.1' -and $c.LocalAddress -ne '::1') { continue }",
    "    ('{0}|{1}' -f $c.LocalPort, $p.ProcessId)",
    '  }',
    '}',
  ].join('; ');
}

/**
 * 找 <processName> 进程真实在听的调试端口（回环 + cmdline 带对应调试参数才算）。
 * 存储端口 mismatch 但应用确实在跑时用：换过端口重启的应用从这里找回来。
 */
export async function probeAppDebugPort(processName: string): Promise<number | null> {
  const safeName = sanitizeName(processName);
  if (!safeName) return null;
  const exeName = /\.[a-z]+$/i.test(safeName) ? safeName : safeName + '.exe';
  let out: string;
  try {
    out = await runProbe(buildProbePortsScript(exeName));
  } catch {
    return null;
  }
  const candidates: number[] = [];
  for (const line of out.split(/\r?\n/)) {
    const m = /^(\d+)\|(\d+)$/.exec(line.trim());
    if (!m) continue;
    const port = Number(m[1]);
    if (candidates.indexOf(port) < 0) candidates.push(port);
    if (candidates.length >= 20) break; // 应用本地套接字可能不少，够用即可
  }
  for (const port of candidates) {
    const v = await verifyCdpOwner(port, safeName);
    if (v.kind === 'ok') return port;
  }
  return null;
}
