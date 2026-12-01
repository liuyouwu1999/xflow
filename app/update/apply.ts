// 两阶段安装的「阶段 2」编排：正常关闭应用 → 停自己的引擎 → 启动独立 PowerShell 更新器 → 启动器退出。
// 红线：绝不 taskkill/TerminateProcess 应用；CloseMainWindow 失败/超时就中止更新。
import { execFile, spawn } from 'node:child_process';
import { copyFileSync, existsSync, mkdirSync, unlinkSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { promisify } from 'node:util';
import { randomUUID } from 'node:crypto';
import { sha256File } from './files.ts';
import { powershellPath } from '../powershell.ts';

const execFileP = promisify(execFile);

export interface PendingPackage {
  tag: string;
  file: string;
  sha256: string;
}

export interface BeginApplyOptions {
  installDir: string;
  pending: PendingPackage;
  oldVersion: string;
  enginePid: number | null;
  launcherCmd: string;
  appExe: string | null;
  statePath: string;
  backupDir: string;
  logsDir: string;
  stopEngine?: () => void;
  closeApp?: boolean; // 测试可跳过
  dryRun?: boolean;
}

export interface BeginApplyResult {
  ok: boolean;
  error?: 'close-app' | 'close-timeout' | 'missing-updater' | 'spawn' | 'install-dir' | 'verify';
  message?: string;
  requestId?: string;
  requestFile?: string;
  updaterPid?: number;
}

function powershellCloseApp(): Promise<{ ok: boolean; error?: BeginApplyResult['error']; message?: string }> {
  const script = [
    "$ErrorActionPreference = 'Stop'",
    "try {",
    "  $procs = @(Get-Process -Name 'XStreaming' -ErrorAction SilentlyContinue)",
    '  if ($procs.Count -eq 0) { exit 0 }',
    '  $p = $procs | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1',
    '  if (-not $p) { exit 5 }',
    '  if (-not $p.CloseMainWindow()) { exit 3 }',
    '  if (-not $p.WaitForExit(30000)) { exit 4 }',
    '  exit 0',
    '} catch { exit 6 }',
  ].join('\n');
  return execFileP(powershellPath(), ['-NoProfile', '-NonInteractive', '-Command', script], {
    windowsHide: true,
    timeout: 40_000,
  }).then(
    () => ({ ok: true }),
    (e: unknown) => {
      const err = e as { code?: number | string; message?: string };
      const code = typeof err.code === 'number' ? err.code : 0;
      if (code === 5) return { ok: false, error: 'close-app' as const, message: '应用没有可关闭的主窗口' };
      if (code === 4) return { ok: false, error: 'close-timeout' as const, message: '应用 30 秒内没有退出，更新已中止（未强杀）' };
      if (code === 3) return { ok: false, error: 'close-app' as const, message: 'CloseMainWindow 被应用拒绝' };
      return { ok: false, error: 'close-app' as const, message: err.message ?? '关闭应用失败' };
    },
  );
}

function writeUtf8(path: string, text: string): void {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, text, { encoding: 'utf8' });
}

export async function beginApply(opts: BeginApplyOptions): Promise<BeginApplyResult> {
  if (!existsSync(opts.pending.file)) {
    return { ok: false, error: 'missing-updater', message: '待装包不存在' };
  }
  const applyPs1 = join(opts.installDir, 'updater', 'apply.ps1');
  if (!existsSync(applyPs1)) {
    return { ok: false, error: 'missing-updater', message: '安装目录缺少 updater/apply.ps1' };
  }
  if (!existsSync(opts.launcherCmd)) {
    return { ok: false, error: 'missing-updater', message: '入口脚本不存在' };
  }
  try {
    const probe = join(opts.installDir, `.xs-write-${process.pid}`);
    writeFileSync(probe, '');
    unlinkSync(probe);
  } catch {
    return { ok: false, error: 'install-dir', message: '安装目录不可写，无法更新' };
  }
  let digest = '';
  try {
    digest = await sha256File(opts.pending.file);
  } catch {
    return { ok: false, error: 'verify', message: '待装包读取失败' };
  }
  if (digest !== opts.pending.sha256) {
    return { ok: false, error: 'verify', message: '待装包 SHA-256 校验失败' };
  }
  if (opts.closeApp !== false) {
    const closed = await powershellCloseApp();
    if (!closed.ok) return { ok: false, error: closed.error, message: closed.message };
  }

  opts.stopEngine?.();

  const requestId = randomUUID();
  const tempDir = join(tmpdir(), `xs-update-${requestId}`);
  mkdirSync(tempDir, { recursive: true });
  const ps1 = join(tempDir, 'apply.ps1');
  copyFileSync(applyPs1, ps1);

  const request = {
    schema: 1,
    requestId,
    installDir: opts.installDir,
    zipPath: opts.pending.file,
    expectedSha256: opts.pending.sha256,
    version: opts.pending.tag.replace(/^[vV]/, ''),
    oldVersion: opts.oldVersion,
    launcherPid: process.pid,
    enginePid: opts.enginePid,
    launcherCmd: opts.launcherCmd,
    appExe: opts.appExe,
    statePath: opts.statePath,
    backupDir: opts.backupDir,
    logPath: join(opts.logsDir, 'update.log'),
    dryRun: opts.dryRun === true,
  };
  const requestFile = join(tempDir, 'request.json');
  writeUtf8(requestFile, JSON.stringify(request, null, 2) + '\n');

  try {
    const child = spawn(
      powershellPath(),
      ['-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-WindowStyle', 'Hidden',
        '-File', ps1, '-RequestFile', requestFile],
      { cwd: tempDir, detached: true, stdio: 'ignore', windowsHide: true },
    );
    child.unref();
    return { ok: true, requestId, requestFile, updaterPid: child.pid ?? undefined };
  } catch (e) {
    return { ok: false, error: 'spawn', message: e instanceof Error ? e.message : String(e) };
  }
}
