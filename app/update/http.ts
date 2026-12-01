// 更新器 HTTP：只做 GET，跟随重定向，固定 UA，不带 cookie/auth。
// 测试可以传 allowInsecure=true 指向本地 http 服务器；生产只用 https。
import { createWriteStream, mkdirSync } from 'node:fs';
import { request as httpRequest } from 'node:http';
import { request as httpsRequest } from 'node:https';
import { dirname } from 'node:path';
import { URL } from 'node:url';
import type { IncomingMessage } from 'node:http';

export interface TextResult {
  status: number;
  body: string;
  finalUrl: string;
}

export interface DownloadResult {
  status: number;
  bytes: number;
  total: number;
  etag: string | null;
  lastModified: string | null;
  finalUrl: string;
}

export interface DownloadOptions {
  resumeFrom?: number;
  etag?: string | null;
  userAgent: string;
  accept?: string;
  allowInsecure?: boolean;
  noDataTimeoutMs?: number;
  stallTimeoutMs?: number;
  totalTimeoutMs?: number;
  onProgress?: (bytes: number, total: number) => void;
  signal?: AbortSignal;
}

export class HttpError extends Error {
  status: number;
  constructor(status: number, message = `HTTP ${status}`) {
    super(message);
    this.name = 'HttpError';
    this.status = status;
  }
}

export class TimeoutError extends Error {
  kind: 'no-data' | 'stall' | 'total';
  constructor(kind: 'no-data' | 'stall' | 'total') {
    super(`timeout: ${kind}`);
    this.name = 'TimeoutError';
    this.kind = kind;
  }
}

export class RangeInvalidError extends Error {
  constructor(message = 'range invalid') {
    super(message);
    this.name = 'RangeInvalidError';
  }
}

const MAX_REDIRECTS = 5;
const MAX_TEXT_BYTES = 2 * 1024 * 1024;

function headersFor(userAgent: string, accept?: string, extra?: Record<string, string>): Record<string, string> {
  const h: Record<string, string> = {
    'User-Agent': userAgent,
    'Accept': accept ?? '*/*',
  };
  return extra ? { ...h, ...extra } : h;
}

function openOnce(url: URL, headers: Record<string, string>, allowInsecure: boolean): Promise<IncomingMessage> {
  return new Promise((resolve, reject) => {
    if (url.protocol !== 'https:' && !(allowInsecure && url.protocol === 'http:')) {
      reject(new Error(`不允许的协议: ${url.protocol}`));
      return;
    }
    const fn = url.protocol === 'https:' ? httpsRequest : httpRequest;
    const req = fn(url, { method: 'GET', headers }, (res) => resolve(res));
    req.on('error', reject);
    req.end();
  });
}

function locationOf(res: IncomingMessage, base: string): string | null {
  const loc = res.headers.location;
  if (!loc) return null;
  try {
    return new URL(loc, base).toString();
  } catch {
    return null;
  }
}

function isRedirect(status: number): boolean {
  return status === 301 || status === 302 || status === 303 || status === 307 || status === 308;
}

export async function getText(url: string, opts: { userAgent: string; accept?: string; allowInsecure?: boolean; timeoutMs?: number; signal?: AbortSignal }): Promise<TextResult> {
  let current = url;
  for (let redirect = 0; redirect <= MAX_REDIRECTS; redirect++) {
    if (opts.signal?.aborted) throw new Error('aborted');
    const u = new URL(current);
    const res = await openOnce(u, headersFor(opts.userAgent, opts.accept), opts.allowInsecure === true);
    const status = res.statusCode ?? 0;
    if (isRedirect(status)) {
      const next = locationOf(res, current);
      res.resume();
      if (!next) throw new HttpError(status, 'redirect without location');
      current = next;
      continue;
    }
    if (status < 200 || status >= 300) {
      res.resume();
      throw new HttpError(status);
    }
    const timeoutMs = opts.timeoutMs ?? 20000;
    const text = await new Promise<string>((resolve, reject) => {
      let size = 0;
      let chunks: Buffer[] = [];
      let timer: NodeJS.Timeout | null = null;
      const arm = () => {
        if (timer) clearTimeout(timer);
        timer = setTimeout(() => {
          res.destroy();
          reject(new TimeoutError('no-data'));
        }, timeoutMs);
      };
      arm();
      res.on('data', (chunk: Buffer) => {
        arm();
        size += chunk.length;
        if (size > MAX_TEXT_BYTES) {
          res.destroy();
          reject(new Error('response too large'));
          return;
        }
        chunks.push(chunk);
      });
      res.on('end', () => {
        if (timer) clearTimeout(timer);
        resolve(Buffer.concat(chunks).toString('utf8'));
      });
      res.on('error', (e) => {
        if (timer) clearTimeout(timer);
        reject(e);
      });
      res.on('aborted', () => {
        if (timer) clearTimeout(timer);
        reject(new Error('aborted'));
      });
    });
    return { status, body: text, finalUrl: current };
  }
  throw new HttpError(0, 'too many redirects');
}

export async function downloadToFile(url: string, filePath: string, opts: DownloadOptions): Promise<DownloadResult> {
  mkdirSync(dirname(filePath), { recursive: true });
  let current = url;
  for (let redirect = 0; redirect <= MAX_REDIRECTS; redirect++) {
    if (opts.signal?.aborted) throw new Error('aborted');
    const u = new URL(current);
    const resumeFrom = opts.resumeFrom ?? 0;
    const extra: Record<string, string> = {};
    if (resumeFrom > 0) {
      extra['Range'] = `bytes=${resumeFrom}-`;
      if (opts.etag) extra['If-Range'] = opts.etag;
    }
    const res = await openOnce(u, headersFor(opts.userAgent, opts.accept ?? 'application/octet-stream', extra),
      opts.allowInsecure === true);
    const status = res.statusCode ?? 0;
    if (isRedirect(status)) {
      const next = locationOf(res, current);
      res.resume();
      if (!next) throw new HttpError(status, 'redirect without location');
      current = next;
      continue;
    }
    if (status === 416) {
      res.resume();
      throw new RangeInvalidError();
    }
    if (status !== 200 && status !== 206) {
      res.resume();
      throw new HttpError(status);
    }

    let startAt = 0;
    if (status === 206) {
      const cr = String(res.headers['content-range'] ?? '');
      const m = /^bytes\s+(\d+)-/i.exec(cr);
      if (!m || Number(m[1]) !== resumeFrom) {
        res.resume();
        throw new RangeInvalidError(`unexpected content-range: ${cr}`);
      }
      startAt = resumeFrom;
    } else if (resumeFrom > 0) {
      // 服务器忽略了 Range：从头写
      startAt = 0;
    }

    const etag = typeof res.headers.etag === 'string' ? res.headers.etag : null;
    const lastModified = typeof res.headers['last-modified'] === 'string' ? res.headers['last-modified'] : null;
    const lengthHeader = Number(res.headers['content-length'] ?? 0);
    const total = lengthHeader > 0 ? startAt + lengthHeader : 0;
    let bytes = startAt;

    const file = createWriteStream(filePath, { flags: startAt > 0 ? 'a' : 'w' });
    await new Promise<void>((resolve, reject) => {
      let settled = false;
      let timer: NodeJS.Timeout | null = null;
      let totalTimer: NodeJS.Timeout | null = null;
      const noDataMs = opts.noDataTimeoutMs ?? 20000;
      const stallMs = opts.stallTimeoutMs ?? 300000;
      const fail = (e: Error) => {
        if (settled) return;
        settled = true;
        if (timer) clearTimeout(timer);
        if (totalTimer) clearTimeout(totalTimer);
        res.destroy();
        file.destroy();
        reject(e);
      };
      const arm = () => {
        if (timer) clearTimeout(timer);
        timer = setTimeout(() => {
          fail(new TimeoutError(bytes === 0 ? 'no-data' : 'stall'));
        }, bytes === 0 ? noDataMs : stallMs);
      };
      if (opts.totalTimeoutMs && opts.totalTimeoutMs > 0) {
        totalTimer = setTimeout(() => fail(new TimeoutError('total')), opts.totalTimeoutMs);
      }
      if (opts.signal) {
        const onAbort = () => fail(new Error('aborted'));
        if (opts.signal.aborted) onAbort();
        else opts.signal.addEventListener('abort', onAbort, { once: true });
      }
      arm();
      res.on('data', (chunk: Buffer) => {
        bytes += chunk.length;
        arm();
        opts.onProgress?.(bytes, total);
      });
      res.on('error', fail);
      res.on('aborted', () => fail(new Error('aborted')));
      file.on('error', fail);
      file.on('finish', () => {
        if (settled) return;
        settled = true;
        if (timer) clearTimeout(timer);
        if (totalTimer) clearTimeout(totalTimer);
        if (total > 0 && bytes !== total) {
          reject(new Error(`size mismatch: ${bytes}/${total}`));
          return;
        }
        resolve();
      });
      res.pipe(file);
    });

    return { status, bytes, total, etag, lastModified, finalUrl: current };
  }
  throw new HttpError(0, 'too many redirects');
}
