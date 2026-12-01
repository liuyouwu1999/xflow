// 级联下载：镜像失败/超时/内容不对时换下一个源；最后一个源不换。
// 每个尝试用 <资产名>.s<下标>.part；SHA-256 通过后才归位到资产原名。
import { renameSync } from 'node:fs';
import { join } from 'node:path';
import type { ReleaseAsset } from './assets.ts';
import { expectedHash, type Sums } from './sums.ts';
import { attemptFileName, cascadeFor, urlFor } from './sources.ts';
import { downloadToFile, HttpError, RangeInvalidError, TimeoutError } from './http.ts';
import { fileSize, safeUnlink, sha256File } from './files.ts';

export interface ResumeState {
  sourceIndex: number;
  bytes: number;
  etag: string | null;
}

export interface DownloadOptions {
  destDir: string;
  userAgent: string;
  sources?: string[];
  resume?: ResumeState | null;
  signal?: AbortSignal;
  allowInsecure?: boolean;
  onProgress?: (sourceIndex: number, bytes: number, total: number) => void;
}

export interface DownloadOutcome {
  file: string;
  assetName: string;
  sourceIndex: number;
  sha256: string;
  bytes: number;
}

export type DownloadFailureKind = 'no-sums' | 'network' | 'timeout' | 'verify' | 'size' | 'cancelled';

export class DownloadFailure extends Error {
  kind: DownloadFailureKind;
  sourceIndex: number;
  bytes: number;
  constructor(kind: DownloadFailureKind, sourceIndex: number, bytes: number, message?: string) {
    super(message ?? kind);
    this.name = 'DownloadFailure';
    this.kind = kind;
    this.sourceIndex = sourceIndex;
    this.bytes = bytes;
  }
}

function classify(e: unknown): DownloadFailureKind {
  if (e instanceof TimeoutError) return 'timeout';
  if (e instanceof RangeInvalidError) return 'network';
  if (e instanceof HttpError) return 'network';
  if (e instanceof Error && /size mismatch/i.test(e.message)) return 'size';
  return 'network';
}

export async function downloadAsset(asset: ReleaseAsset, sums: Sums, opts: DownloadOptions): Promise<DownloadOutcome> {
  const expected = expectedHash(sums, asset.name);
  if (!expected) throw new DownloadFailure('no-sums', 0, 0, `sums 缺少 ${asset.name}`);

  const cascade = cascadeFor(asset.url, opts.sources);
  const last = cascade.length - 1;
  const start = Math.min(Math.max(opts.resume?.sourceIndex ?? 0, 0), last);

  for (let index = start; index <= last; index++) {
    const attempt = join(opts.destDir, attemptFileName(asset.name, index));
    let resumeFrom = index === start ? Math.max(opts.resume?.bytes ?? 0, 0) : 0;
    if (resumeFrom > 0 && fileSize(attempt) < resumeFrom) resumeFrom = 0;
    let etag = index === start ? (opts.resume?.etag ?? null) : null;
    let retriedFromZero = false;

    for (;;) {
      try {
        const result = await downloadToFile(urlFor(cascade[index], asset.url), attempt, {
          resumeFrom,
          etag,
          userAgent: opts.userAgent,
          allowInsecure: opts.allowInsecure,
          noDataTimeoutMs: 20_000,
          stallTimeoutMs: 300_000,
          totalTimeoutMs: index === last ? 600_000 : 0,
          signal: opts.signal,
          onProgress: (bytes, total) => opts.onProgress?.(index, bytes, total),
        });

        const got = await sha256File(attempt);
        if (got !== expected) {
          safeUnlink(attempt);
          if (index < last) break; // 换源
          throw new DownloadFailure('verify', index, result.bytes, `SHA-256 不符: ${got}`);
        }

        const canonical = join(opts.destDir, asset.name);
        safeUnlink(canonical);
        renameSync(attempt, canonical);
        return {
          file: canonical,
          assetName: asset.name,
          sourceIndex: index,
          sha256: got,
          bytes: result.bytes,
        };
      } catch (e) {
        if (e instanceof DownloadFailure) throw e;
        if (opts.signal?.aborted) throw new DownloadFailure('cancelled', index, fileSize(attempt));

        // 续传被服务器拒绝：同一源从 0 重下一次
        if (e instanceof RangeInvalidError && resumeFrom > 0 && !retriedFromZero) {
          retriedFromZero = true;
          resumeFrom = 0;
          etag = null;
          safeUnlink(attempt);
          continue;
        }

        const kind = classify(e);
        const bytes = fileSize(attempt);
        if (index < last) {
          safeUnlink(attempt); // 换源：旧尝试没有续传价值
          break;
        }
        throw new DownloadFailure(kind, index, bytes, e instanceof Error ? e.message : String(e));
      }
    }
  }

  // 理论上到不了：循环里最后一个源要么 return 要么 throw
  throw new DownloadFailure('network', last, 0);
}
