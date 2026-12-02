// 更新器持久化：settings.json（开关/同意/忽略/app 路径）、update-state.json（下载/待装/恢复标记）
// 与 cdp-port.json（启动器上次使用的应用调试端口，attach 交接用）。
// 都在 %AppData%\xflow，绝不碰 %AppData%\xstreaming。
import { existsSync, mkdirSync, readFileSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, join } from 'node:path';

export const SCHEMA_VERSION = 1;
export const CONSENT_VERSION = 1;

export interface Settings {
  autoCheck: boolean;
  consentVersion: number;
  skippedTag: string | null;
  appPath: string | null;
}

export interface DownloadState {
  gen: number;
  tag: string;
  assetName: string;
  sourceIndex: number;
  bytes: number;
  total: number;
  etag: string | null;
  attemptFile: string;
  startedAt: number;
}

export interface PendingState {
  tag: string;
  assetName: string;
  file: string;
  sha256: string;
  verifiedAt: number;
}

export interface ApplyState {
  phase: 'staged' | 'backed_up' | 'swapped' | 'done';
  requestId: string;
  backupDir: string | null;
}

export interface UpdateState {
  schema: number;
  lastAutoCheckAt: number;
  download: DownloadState | null;
  pending: PendingState | null;
  apply: ApplyState | null;
}

export function defaultSettings(): Settings {
  return { autoCheck: false, consentVersion: 0, skippedTag: null, appPath: null };
}

export function defaultUpdateState(): UpdateState {
  return { schema: SCHEMA_VERSION, lastAutoCheckAt: 0, download: null, pending: null, apply: null };
}

function baseAppData(): string {
  const env = process.env.APPDATA;
  return env && env.trim() ? env : join(homedir(), 'AppData', 'Roaming');
}

function baseLocalAppData(): string {
  const env = process.env.LOCALAPPDATA;
  return env && env.trim() ? env : join(homedir(), 'AppData', 'Local');
}

export function appDataDir(): string {
  return join(baseAppData(), 'xflow');
}

export function localDataDir(): string {
  return join(baseLocalAppData(), 'xflow');
}

export function settingsPath(): string {
  return join(appDataDir(), 'settings.json');
}

export function statePath(): string {
  return join(appDataDir(), 'update-state.json');
}

export function updateDir(): string {
  return join(localDataDir(), 'update');
}

export function backupDir(): string {
  return join(localDataDir(), 'backup');
}

export function logsDir(): string {
  return join(localDataDir(), 'logs');
}

function readJson<T>(path: string, fallback: T): T {
  try {
    if (!existsSync(path)) return fallback;
    const text = readFileSync(path, 'utf8');
    const obj = JSON.parse(text);
    return obj && typeof obj === 'object' ? (obj as T) : fallback;
  } catch {
    return fallback;
  }
}

function writeJson(path: string, obj: unknown): void {
  mkdirSync(dirname(path), { recursive: true });
  const tmp = `${path}.tmp-${process.pid}`;
  const text = JSON.stringify(obj, null, 2) + '\n';
  writeFileSync(tmp, text, { encoding: 'utf8' });
  rmSync(path, { force: true });
  renameSync(tmp, path);
}

export function loadSettings(path: string = settingsPath()): Settings {
  const raw = readJson<Partial<Settings>>(path, {});
  const d = defaultSettings();
  return {
    autoCheck: typeof raw.autoCheck === 'boolean' ? raw.autoCheck : d.autoCheck,
    consentVersion: typeof raw.consentVersion === 'number' ? raw.consentVersion : d.consentVersion,
    skippedTag: typeof raw.skippedTag === 'string' && raw.skippedTag ? raw.skippedTag : null,
    appPath: typeof raw.appPath === 'string' && raw.appPath ? raw.appPath : null,
  };
}

export function saveSettings(settings: Settings, path: string = settingsPath()): void {
  writeJson(path, settings);
}

function validDownload(v: unknown): v is DownloadState {
  if (!v || typeof v !== 'object') return false;
  const o = v as Record<string, unknown>;
  return typeof o.gen === 'number' && typeof o.tag === 'string' && typeof o.assetName === 'string'
    && typeof o.sourceIndex === 'number' && typeof o.bytes === 'number' && typeof o.total === 'number'
    && (o.etag === null || typeof o.etag === 'string') && typeof o.attemptFile === 'string'
    && typeof o.startedAt === 'number';
}

function validPending(v: unknown): v is PendingState {
  if (!v || typeof v !== 'object') return false;
  const o = v as Record<string, unknown>;
  return typeof o.tag === 'string' && typeof o.assetName === 'string' && typeof o.file === 'string'
    && typeof o.sha256 === 'string' && typeof o.verifiedAt === 'number';
}

function validApply(v: unknown): v is ApplyState {
  if (!v || typeof v !== 'object') return false;
  const o = v as Record<string, unknown>;
  return typeof o.phase === 'string' && typeof o.requestId === 'string'
    && (o.backupDir === null || typeof o.backupDir === 'string');
}

export function loadUpdateState(path: string = statePath()): UpdateState {
  const raw = readJson<Partial<UpdateState>>(path, {});
  const d = defaultUpdateState();
  return {
    schema: typeof raw.schema === 'number' ? raw.schema : d.schema,
    lastAutoCheckAt: typeof raw.lastAutoCheckAt === 'number' ? raw.lastAutoCheckAt : d.lastAutoCheckAt,
    download: validDownload(raw.download) ? raw.download : null,
    pending: validPending(raw.pending) ? raw.pending : null,
    apply: validApply(raw.apply) ? raw.apply : null,
  };
}

export function saveUpdateState(state: UpdateState, path: string = statePath()): void {
  writeJson(path, state);
}

// ---- cdp-port.json：上次启动器给应用选的调试端口（动态端口方案下新实例靠它交接 attach）----
export interface CdpPortState {
  schema: number;
  port: number;
  pid: number | null; // spawn 时的应用主进程 PID（应用重启换 PID 合法，仅作诊断参考）
  at: number;
}

export function cdpPortStatePath(): string {
  return join(appDataDir(), 'cdp-port.json');
}

export function loadCdpPortState(path: string = cdpPortStatePath()): CdpPortState | null {
  const raw = readJson<Partial<CdpPortState>>(path, {} as Partial<CdpPortState>);
  const port = typeof raw.port === 'number' ? Math.trunc(raw.port) : NaN;
  if (!(port >= 1 && port <= 65535)) return null; // 严格字段校验：脏文件当不存在
  return {
    schema: typeof raw.schema === 'number' ? raw.schema : SCHEMA_VERSION,
    port,
    pid: typeof raw.pid === 'number' && Number.isInteger(raw.pid) && raw.pid > 0 ? raw.pid : null,
    at: typeof raw.at === 'number' ? raw.at : 0,
  };
}

export function saveCdpPortState(state: CdpPortState, path: string = cdpPortStatePath()): void {
  writeJson(path, state);
}
