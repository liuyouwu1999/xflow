// HTTP/下载级联单测：真实本地 http 服务器；跑法：node app/update_download_test.ts
import assert from 'node:assert';
import { createHash } from 'node:crypto';
import { existsSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { downloadToFile, getText, HttpError, RangeInvalidError, TimeoutError } from './update/http.ts';
import { downloadAsset, DownloadFailure } from './update/download.ts';
import type { ReleaseAsset } from './update/assets.ts';

const CONTENT = '0123456789abcdef';
const GOOD = createHash('sha256').update(CONTENT).digest('hex');

async function listen(): Promise<{ server: ReturnType<typeof createServer>; base: string }> {
  const server = createServer((req, res) => {
    const url = req.url ?? '/';
    if (url.startsWith('/redir')) {
      res.writeHead(302, { Location: '/ok' });
      res.end();
      return;
    }
    if (url.startsWith('/forbidden')) {
      res.writeHead(403, { 'Content-Length': '0' });
      res.end();
      return;
    }
    if (url.startsWith('/no-data')) {
      res.writeHead(200, { 'Content-Length': '100' });
      res.flushHeaders();
      return; // 不写数据
    }
    if (url.startsWith('/stall')) {
      res.writeHead(200, { 'Content-Length': '100' });
      res.write('x');
      return; // 写一个字节后停
    }
    if (url.startsWith('/tiny')) {
      res.writeHead(416, { 'Content-Length': '0' });
      res.end();
      return;
    }
    if (url.startsWith('/range')) {
      const m = /bytes=(\d+)-/.exec(String(req.headers.range ?? ''));
      const start = m ? Number(m[1]) : 0;
      const body = CONTENT.slice(start);
      res.writeHead(206, {
        'Content-Length': String(body.length),
        'Content-Range': `bytes ${start}-${CONTENT.length - 1}/${CONTENT.length}`,
      });
      res.end(body);
      return;
    }
    if (url.startsWith('/bad')) {
      res.writeHead(200, { 'Content-Length': '3' });
      res.end('bad');
      return;
    }
    res.writeHead(200, { 'Content-Length': String(CONTENT.length) });
    res.end(CONTENT);
  });
  await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', () => resolve()));
  const addr = server.address();
  const port = typeof addr === 'object' && addr ? addr.port : 0;
  return { server, base: `http://127.0.0.1:${port}` };
}

function asset(url = 'https://github.com/o/r/releases/download/v1/x.zip'): ReleaseAsset {
  return { name: 'x.zip', url };
}

async function main() {
  const { server, base } = await listen();
  const dir = mkdtempSync(join(tmpdir(), 'xs-dl-test-'));
  try {
    // getText 跟随重定向
    {
      const r = await getText(base + '/redir', { userAgent: 'xs-test', allowInsecure: true });
      assert.equal(r.body, CONTENT);
    }

    // downloadToFile：200 + 进度 + 大小
    {
      const file = join(dir, 'a.bin');
      const progress: number[] = [];
      const r = await downloadToFile(base + '/ok', file, {
        userAgent: 'xs-test',
        allowInsecure: true,
        onProgress: (n) => progress.push(n),
      });
      assert.equal(r.status, 200);
      assert.equal(r.bytes, CONTENT.length);
      assert.equal(r.total, CONTENT.length);
      assert.equal(readFileSync(file, 'utf8'), CONTENT);
      assert.ok(progress.length > 0);
    }

    // 20s 无数据 → no-data 超时
    {
      await assert.rejects(
        downloadToFile(base + '/no-data', join(dir, 'nodata.bin'), {
          userAgent: 'xs-test',
          allowInsecure: true,
          noDataTimeoutMs: 120,
          stallTimeoutMs: 120,
        }),
        (e: unknown) => e instanceof TimeoutError && e.kind === 'no-data',
      );
    }

    // 已有进度后卡死 → stall 超时
    {
      await assert.rejects(
        downloadToFile(base + '/stall', join(dir, 'stall.bin'), {
          userAgent: 'xs-test',
          allowInsecure: true,
          noDataTimeoutMs: 120,
          stallTimeoutMs: 120,
        }),
        (e: unknown) => e instanceof TimeoutError && e.kind === 'stall',
      );
    }

    // 206 续传
    {
      const file = join(dir, 'range.bin');
      writeFileSync(file, CONTENT.slice(0, 5));
      const r = await downloadToFile(base + '/range', file, {
        userAgent: 'xs-test',
        allowInsecure: true,
        resumeFrom: 5,
      });
      assert.equal(r.status, 206);
      assert.equal(readFileSync(file, 'utf8'), CONTENT);
    }

    // 416 → RangeInvalidError
    {
      await assert.rejects(
        downloadToFile(base + '/tiny', join(dir, 'tiny.bin'), {
          userAgent: 'xs-test',
          allowInsecure: true,
          resumeFrom: 3,
        }),
        (e: unknown) => e instanceof RangeInvalidError,
      );
    }

    // 403 → HttpError
    {
      await assert.rejects(
        downloadToFile(base + '/forbidden', join(dir, 'forbidden.bin'), {
          userAgent: 'xs-test',
          allowInsecure: true,
        }),
        (e: unknown) => e instanceof HttpError && e.status === 403,
      );
    }

    // 级联：第一个源 403 → 第二个源成功
    {
      const out = await downloadAsset(asset(), new Map([['x.zip', GOOD]]), {
        destDir: dir,
        userAgent: 'xs-test',
        sources: [base + '/forbidden', base + '/ok'],
        allowInsecure: true,
      });
      assert.equal(out.sourceIndex, 1);
      assert.equal(readFileSync(out.file, 'utf8'), CONTENT);
      assert.equal(out.sha256, GOOD);
      assert.deepEqual(readdirSync(dir).filter((n) => n.endsWith('.part')), []);
    }

    // 第一个源内容哈希不对 → 换源成功
    {
      rmSync(join(dir, 'x.zip'), { force: true });
      const out = await downloadAsset(asset(), new Map([['x.zip', GOOD]]), {
        destDir: dir,
        userAgent: 'xs-test',
        sources: [base + '/bad', base + '/ok'],
        allowInsecure: true,
      });
      assert.equal(out.sourceIndex, 1);
      assert.equal(readFileSync(out.file, 'utf8'), CONTENT);
    }

    // 末源失败：不换源，失败带 sourceIndex
    {
      await assert.rejects(
        downloadAsset(asset(), new Map([['x.zip', GOOD]]), {
          destDir: dir,
          userAgent: 'xs-test',
          sources: [base + '/forbidden', base + '/forbidden'],
          allowInsecure: true,
        }),
        (e: unknown) => e instanceof DownloadFailure && e.kind === 'network' && e.sourceIndex === 1,
      );
    }

    // 缺 sums → no-sums
    {
      await assert.rejects(
        downloadAsset(asset(), new Map(), {
          destDir: dir,
          userAgent: 'xs-test',
          sources: [base + '/ok'],
          allowInsecure: true,
        }),
        (e: unknown) => e instanceof DownloadFailure && e.kind === 'no-sums',
      );
    }
  } finally {
    server.closeAllConnections();
    await new Promise<void>((resolve) => server.close(() => resolve()));
    rmSync(dir, { recursive: true, force: true });
  }

  console.log('update_download_test: 全部通过');
}

main().catch((e) => {
  console.error(e);
  process.exit(1);
});
