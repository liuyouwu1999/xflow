// 更新编排：检查 → 可用 → 下载 → 校验 → 待装；自动检查四门；取消/恢复/清理。
// 纯展示状态通过 onSnapshot 推给 UI；网络/下载可测试注入。
import { existsSync } from 'node:fs';
import { basename, join } from 'node:path';
import { getText, HttpError } from './http.ts';
import {
  downloadAsset,
  DownloadFailure,
  type DownloadOutcome,
  type DownloadOptions,
  type ResumeState,
} from './download.ts';
import {
  parseRelease,
  pickStandardAsset,
  pickSumsAsset,
  type Release,
  type ReleaseAsset,
} from './assets.ts';
import { isUpdateAvailable } from './version.ts';
import { expectedHash, parseSums, sumsFromBody, type Sums } from './sums.ts';
import { extractChangelog } from './changelog.ts';
import { isIgnoredTag, shouldAutoCheck } from './gate.ts';
import { attemptFileName } from './sources.ts';
import { cleanupDir, safeUnlink, sha256File } from './files.ts';
import {
  CONSENT_VERSION,
  defaultSettings,
  defaultUpdateState,
  loadSettings,
  loadUpdateState,
  saveSettings,
  saveUpdateState,
  settingsPath as defaultSettingsPath,
  statePath as defaultStatePath,
  updateDir as defaultUpdateDir,
  type Settings,
  type UpdateState,
} from './state.ts';

export type UpdatePhase =
  | 'idle'
  | 'checking'
  | 'needConsent'
  | 'upToDate'
  | 'available'
  | 'downloading'
  | 'verifying'
  | 'ready'
  | 'failed';

export type UpdateError =
  | 'network'
  | 'rateLimited'
  | 'badResponse'
  | 'noAsset'
  | 'noSums'
  | 'verify'
  | 'download'
  | 'apply'
  | 'install'
  | 'cancelled';

export interface AvailableInfo {
  tag: string;
  htmlUrl: string;
  changelog: string[];
  assetName: string;
  canInstall: boolean;
  ignored: boolean;
}

export interface Snapshot {
  phase: UpdatePhase;
  autoCheck?: boolean;
  currentVersion: string;
  manual?: boolean;
  available?: AvailableInfo;
  pendingTag?: string;
  bytes?: number;
  total?: number;
  percent?: number;
  error?: UpdateError;
  message?: string;
}

export interface UpdateServiceOptions {
  currentVersion: string;
  arch?: 'x64' | 'arm64';
  apiUrl?: string;
  userAgent?: string;
  now?: () => number;
  sources?: string[];
  allowInsecure?: boolean;
  settingsPath?: string;
  statePath?: string;
  updateDir?: string;
  onSnapshot?: (s: Snapshot) => void;
  log?: (line: string) => void;
  httpGetText?: typeof getText;
  httpDownload?: (asset: ReleaseAsset, sums: Sums, opts: DownloadOptions) => Promise<DownloadOutcome>;
}

interface ActiveCheck {
  release: Release;
  asset: ReleaseAsset | null;
  sums: Sums | null;
  changelog: string[];
  canInstall: boolean;
}

const DEFAULT_API = 'https://api.github.com/repos/liuyouwu1999/xflow/releases/latest';

function archOf(): 'x64' | 'arm64' {
  return process.arch === 'arm64' ? 'arm64' : 'x64';
}

function tagVersion(tag: string): string {
  return tag.replace(/^[vV]/, '').trim();
}

function messageOf(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

export class UpdateService {
  private readonly currentVersion: string;
  private readonly arch: 'x64' | 'arm64';
  private readonly apiUrl: string;
  private readonly userAgent: string;
  private readonly now: () => number;
  private readonly sources?: string[];
  private readonly allowInsecure: boolean;
  private readonly settingsFile: string;
  private readonly stateFile: string;
  private readonly dir: string;
  private readonly onSnapshot?: (s: Snapshot) => void;
  private readonly log?: (line: string) => void;
  private readonly httpGetText: typeof getText;
  private readonly httpDownload: (asset: ReleaseAsset, sums: Sums, opts: DownloadOptions) => Promise<DownloadOutcome>;

  private settings: Settings = defaultSettings();
  private state: UpdateState = defaultUpdateState();
  private snapshot: Snapshot;
  private active: ActiveCheck | null = null;
  private checkGen = 0;
  private downloadGen = 0;
  private abort: AbortController | null = null;
  private lastPersistAt = 0;

  constructor(opts: UpdateServiceOptions) {
    this.currentVersion = opts.currentVersion;
    this.arch = opts.arch ?? archOf();
    this.apiUrl = opts.apiUrl ?? DEFAULT_API;
    this.userAgent = opts.userAgent ?? `xflow-updater/${opts.currentVersion}`;
    this.now = opts.now ?? (() => Date.now());
    this.sources = opts.sources;
    this.allowInsecure = opts.allowInsecure === true;
    this.settingsFile = opts.settingsPath ?? defaultSettingsPath();
    this.stateFile = opts.statePath ?? defaultStatePath();
    this.dir = opts.updateDir ?? defaultUpdateDir();
    this.onSnapshot = opts.onSnapshot;
    this.log = opts.log;
    this.httpGetText = opts.httpGetText ?? getText;
    this.httpDownload = opts.httpDownload ?? downloadAsset;
    this.snapshot = { phase: 'idle', currentVersion: this.currentVersion };
  }

  async init(): Promise<void> {
    this.settings = loadSettings(this.settingsFile);
    this.state = loadUpdateState(this.stateFile);
    await this.recover();
    this.cleanup();
    this.emit();
  }

  getSnapshot(): Snapshot {
    const s = JSON.parse(JSON.stringify(this.snapshot)) as Snapshot;
    s.autoCheck = this.settings.autoCheck;
    return s;
  }

  getSettings(): Settings {
    return { ...this.settings };
  }

  getPending(): { tag: string; file: string; sha256: string } | null {
    const p = this.state.pending;
    return p ? { tag: p.tag, file: p.file, sha256: p.sha256 } : null;
  }

  getPaths(): { settingsPath: string; statePath: string; updateDir: string } {
    return { settingsPath: this.settingsFile, statePath: this.stateFile, updateDir: this.dir };
  }

  setAutoCheck(enabled: boolean): void {
    this.settings.autoCheck = enabled;
    saveSettings(this.settings, this.settingsFile);
    this.emit();
  }

  consent(): void {
    this.settings.consentVersion = CONSENT_VERSION;
    saveSettings(this.settings, this.settingsFile);
    this.emit();
  }

  setAppPath(appPath: string | null): void {
    this.settings.appPath = appPath && appPath.trim() ? appPath.trim() : null;
    saveSettings(this.settings, this.settingsFile);
  }

  ignoreVersion(tag: string | null | undefined): void {
    const t = (tag ?? '').trim();
    if (!t) return;
    this.settings.skippedTag = t;
    saveSettings(this.settings, this.settingsFile);
    this.active = null;
    if (this.snapshot.phase === 'available' && this.snapshot.available?.tag === t) {
      this.setSnapshot({ phase: 'upToDate', currentVersion: this.currentVersion });
    } else {
      this.emit();
    }
  }

  async manualCheck(): Promise<void> {
    if (this.snapshot.phase === 'ready' || this.snapshot.phase === 'downloading') return;
    if (this.settings.consentVersion < CONSENT_VERSION) {
      this.setSnapshot({ phase: 'needConsent', currentVersion: this.currentVersion });
      return;
    }
    await this.check(true, false, false);
  }

  /** 自动检查四门；过门才发请求。无论成功/失败都写 lastAutoCheckAt。 */
  async maybeAutoCheck(online = true): Promise<boolean> {
    if (this.snapshot.phase === 'ready' || this.snapshot.phase === 'downloading') return false;
    const allowed = shouldAutoCheck({
      now: this.now(),
      lastAutoCheckAt: this.state.lastAutoCheckAt,
      autoEnabled: this.settings.autoCheck,
      consent: this.settings.consentVersion >= CONSENT_VERSION,
      online,
    });
    if (!allowed) return false;
    await this.check(true, true, false);
    this.state.lastAutoCheckAt = this.now();
    this.saveState();
    return true;
  }

  async check(manual: boolean, auto: boolean, force: boolean): Promise<boolean> {
    if (!force && (this.snapshot.phase === 'checking' || this.snapshot.phase === 'downloading')) return false;
    const gen = ++this.checkGen;
    this.setSnapshot({ phase: 'checking', currentVersion: this.currentVersion, manual });
    try {
      const res = await this.httpGetText(this.apiUrl, {
        userAgent: this.userAgent,
        accept: 'application/vnd.github+json',
        allowInsecure: this.allowInsecure,
        timeoutMs: 20_000,
      });
      if (gen !== this.checkGen) return false;
      if (res.status === 404) {
        this.setSnapshot({ phase: 'upToDate', currentVersion: this.currentVersion, manual });
        return true;
      }
      if (res.status === 403 || res.status === 429) {
        this.fail(manual, 'rateLimited', 'GitHub 限流');
        return false;
      }
      if (res.status < 200 || res.status >= 300) {
        this.fail(manual, 'network', `HTTP ${res.status}`);
        return false;
      }
      const release = parseRelease(res.body);
      if (!release) {
        this.fail(manual, 'badResponse', 'Release JSON 解析失败');
        return false;
      }
      if (!isUpdateAvailable(this.currentVersion, release.tagName)) {
        this.active = null;
        this.setSnapshot({ phase: 'upToDate', currentVersion: this.currentVersion, manual });
        return true;
      }
      if (auto && isIgnoredTag(release.tagName, this.settings.skippedTag)) {
        this.active = null;
        this.setSnapshot({ phase: 'upToDate', currentVersion: this.currentVersion, manual, available: undefined });
        return true;
      }

      const version = tagVersion(release.tagName);
      const asset = pickStandardAsset(release, version, this.arch);
      const sums = asset ? await this.fetchSums(release, version) : null;
      if (gen !== this.checkGen) return false;
      const canInstall = !!asset && !!expectedHash(sums, asset.name);
      const changelog = extractChangelog(release.body);
      this.active = { release, asset, sums, changelog, canInstall };
      this.setSnapshot({
        phase: 'available',
        currentVersion: this.currentVersion,
        manual,
        available: {
          tag: release.tagName,
          htmlUrl: release.htmlUrl,
          changelog,
          assetName: asset?.name ?? '',
          canInstall,
          ignored: isIgnoredTag(release.tagName, this.settings.skippedTag),
        },
      });
      return true;
    } catch (e) {
      if (gen !== this.checkGen) return false;
      if (e instanceof HttpError && (e.status === 403 || e.status === 429)) {
        this.fail(manual, 'rateLimited', 'GitHub 限流');
      } else if (e instanceof HttpError && e.status === 404) {
        this.setSnapshot({ phase: 'upToDate', currentVersion: this.currentVersion, manual });
      } else {
        this.fail(manual, 'network', messageOf(e));
      }
      return false;
    }
  }

  async startDownload(resume: ResumeState | null = null): Promise<void> {
    if (this.snapshot.phase === 'ready') return;
    const active = this.active;
    if (!active || !active.asset || !active.sums || !active.canInstall) {
      this.fail(false, active?.asset ? 'noSums' : 'noAsset', '没有可安装的包或校验和');
      return;
    }
    const gen = ++this.downloadGen;
    this.abort?.abort();
    this.abort = new AbortController();
    const tag = active.release.tagName;
    const asset = active.asset;
    const startIndex = resume?.sourceIndex ?? 0;
    const startBytes = resume?.bytes ?? 0;
    this.state.download = {
      gen,
      tag,
      assetName: asset.name,
      sourceIndex: startIndex,
      bytes: startBytes,
      total: 0,
      etag: resume?.etag ?? null,
      attemptFile: join(this.dir, attemptFileName(asset.name, startIndex)),
      startedAt: this.now(),
    };
    this.saveState();
    this.setSnapshot({
      phase: 'downloading',
      currentVersion: this.currentVersion,
      available: this.snapshot.available,
      bytes: startBytes,
      total: 0,
      percent: 0,
    });

    try {
      const outcome = await this.httpDownload(asset, active.sums, {
        destDir: this.dir,
        userAgent: this.userAgent,
        sources: this.sources,
        resume,
        signal: this.abort.signal,
        allowInsecure: this.allowInsecure,
        onProgress: (sourceIndex, bytes, total) => {
          if (gen !== this.downloadGen) return;
          if (this.state.download) {
            this.state.download.sourceIndex = sourceIndex;
            this.state.download.bytes = bytes;
            this.state.download.total = total;
            this.state.download.attemptFile = join(this.dir, attemptFileName(asset.name, sourceIndex));
          }
          this.persistDownload(false);
          this.setSnapshot({
            phase: 'downloading',
            currentVersion: this.currentVersion,
            available: this.snapshot.available,
            bytes,
            total,
            percent: total > 0 ? Math.min(100, Math.floor((bytes / total) * 100)) : 0,
          });
        },
      });
      if (gen !== this.downloadGen) return;
      const expected = expectedHash(active.sums, asset.name);
      const digest = outcome.sha256 || (await sha256File(outcome.file));
      if (!expected || digest !== expected) {
        safeUnlink(outcome.file);
        throw new DownloadFailure('verify', 0, 0, '下载后 SHA-256 不符');
      }
      this.state.pending = {
        tag,
        assetName: asset.name,
        file: outcome.file,
        sha256: digest,
        verifiedAt: this.now(),
      };
      this.state.download = null;
      this.saveState();
      this.cleanup();
      this.setSnapshot({ phase: 'ready', currentVersion: this.currentVersion, pendingTag: tag });
    } catch (e) {
      if (gen !== this.downloadGen) return;
      const failure = e instanceof DownloadFailure ? e : null;
      if (failure && failure.kind === 'cancelled') {
        this.setSnapshot({ phase: 'available', currentVersion: this.currentVersion, available: this.snapshot.available });
        return;
      }
      if (this.state.download) {
        this.state.download.bytes = failure?.bytes ?? this.state.download.bytes;
        if (failure) this.state.download.sourceIndex = failure.sourceIndex;
      }
      this.saveState();
      const kind: UpdateError = failure?.kind === 'verify' ? 'verify'
        : failure?.kind === 'no-sums' ? 'noSums'
          : 'download';
      this.fail(false, kind, messageOf(e));
    }
  }

  cancelDownload(): void {
    ++this.downloadGen;
    this.abort?.abort();
    this.abort = null;
    this.state.download = null;
    this.saveState();
    this.cleanup();
    if (this.active) {
      this.setSnapshot({ phase: 'available', currentVersion: this.currentVersion, available: this.snapshot.available });
    } else {
      this.setSnapshot({ phase: 'idle', currentVersion: this.currentVersion });
    }
  }

  /** 重启后恢复下载：重新检查同一个 tag，取回资产/sums，再从持久化字节续传。 */
  async resumeDownload(): Promise<void> {
    const saved = this.state.download;
    if (!saved) return;
    await this.check(false, false, true);
    if (!this.active || this.active.release.tagName !== saved.tag || !this.active.canInstall) return;
    await this.startDownload({
      sourceIndex: saved.sourceIndex,
      bytes: saved.bytes,
      etag: saved.etag,
    });
  }

  dispose(): void {
    ++this.downloadGen;
    ++this.checkGen;
    this.abort?.abort();
    this.abort = null;
  }

  private async fetchSums(release: Release, version: string): Promise<Sums | null> {
    const sumsAsset = pickSumsAsset(release, version);
    if (sumsAsset) {
      try {
        const res = await this.httpGetText(sumsAsset.url, {
          userAgent: this.userAgent,
          accept: 'text/plain',
          allowInsecure: this.allowInsecure,
          timeoutMs: 20_000,
        });
        if (res.status >= 200 && res.status < 300) {
          const parsed = parseSums(res.body);
          if (parsed) return parsed;
        }
      } catch {
        /* 回退 body 围栏 */
      }
    }
    return sumsFromBody(release.body);
  }

  private async recover(): Promise<void> {
    const pending = this.state.pending;
    if (pending) {
      const okFile = existsSync(pending.file);
      if (!okFile) {
        this.state.pending = null;
        this.saveState();
      } else {
        const digest = await sha256File(pending.file);
        if (digest !== pending.sha256) {
          safeUnlink(pending.file);
          this.state.pending = null;
          this.saveState();
        } else if (!isUpdateAvailable(this.currentVersion, pending.tag)) {
          safeUnlink(pending.file);
          this.state.pending = null;
          this.saveState();
        } else {
          this.setSnapshot({
            phase: 'ready',
            currentVersion: this.currentVersion,
            pendingTag: pending.tag,
          });
          return;
        }
      }
    }
    const dl = this.state.download;
    if (dl) {
      if (!existsSync(dl.attemptFile)) {
        this.state.download = null;
        this.saveState();
      } else {
        this.setSnapshot({
          phase: 'downloading',
          currentVersion: this.currentVersion,
          bytes: dl.bytes,
          total: dl.total,
          percent: dl.total > 0 ? Math.min(100, Math.floor((dl.bytes / dl.total) * 100)) : 0,
        });
      }
    }
  }

  private cleanup(): void {
    const keep = new Set<string>();
    if (this.state.pending) keep.add(basename(this.state.pending.file));
    if (this.state.download) keep.add(basename(this.state.download.attemptFile));
    const deleted = cleanupDir(this.dir, keep);
    if (deleted.length) this.log?.(`update: cleaned ${deleted.length} stale file(s)`);
  }

  private persistDownload(force: boolean): void {
    const t = this.now();
    if (!force && t - this.lastPersistAt < 500) return;
    this.lastPersistAt = t;
    this.saveState();
  }

  private saveState(): void {
    saveUpdateState(this.state, this.stateFile);
  }

  private fail(manual: boolean, error: UpdateError, message: string): void {
    this.setSnapshot({ phase: 'failed', currentVersion: this.currentVersion, manual, error, message });
  }

  private setSnapshot(s: Snapshot): void {
    this.snapshot = s;
    this.emit();
  }

  private emit(): void {
    this.onSnapshot?.(this.getSnapshot());
  }
}
