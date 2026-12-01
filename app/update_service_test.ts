// 更新编排单测：检查/四门/忽略/下载/校验/取消/重启恢复/清理。跑法：node app/update_service_test.ts
import assert from 'node:assert';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { UpdateService } from './update/service.ts';
import {
  defaultSettings,
  defaultUpdateState,
  saveSettings,
  saveUpdateState,
  type UpdateState,
} from './update/state.ts';

const sha = (s: string) => createHash('sha256').update(s).digest('hex');
const CONTENT = 'fake zip bytes for update test';
const GOOD = sha(CONTENT);
const BAD = sha('wrong');
const STD = 'xflow-1.0.0.1-win-x64.zip';

function releaseJson(version = '1.0.0.1', tag = 'v1.0.0.1') {
  return JSON.stringify({
    tag_name: tag,
    html_url: `https://example.test/${tag}`,
    body: '修复内容\n\n```sha256\n' + `${GOOD} *${STD}\n` + '```\n',
    assets: [
      { name: STD, browser_download_url: 'https://github.com/o/r/releases/download/' + tag + '/std.zip' },
      { name: `xflow-${version}-win-x64-full.zip`, browser_download_url: 'https://github.com/o/r/full.zip' },
      { name: `SHA256SUMS-${version}.txt`, browser_download_url: 'https://sums.test/versioned.txt' },
      { name: 'SHA256SUMS.txt', browser_download_url: 'https://sums.test/fixed.txt' },
    ],
  });
}

interface FakeNet {
  calls: string[];
  downloadCalls: Array<{ asset: string; resume: unknown }>;
  getText: (url: string, opts: unknown) => Promise<{ status: number; body: string; finalUrl: string }>;
  download: (asset: any, sums: any, opts: any) => Promise<any>;
}

function fakeNet(over: { content?: string; digest?: string; tag?: string; version?: string } = {}): FakeNet {
  const version = over.version ?? '1.0.0.1';
  const tag = over.tag ?? 'v1.0.0.1';
  const calls: string[] = [];
  const downloadCalls: FakeNet['downloadCalls'] = [];
  return {
    calls,
    downloadCalls,
    getText: async (url: string) => {
      calls.push(url);
      if (url.includes('/releases/latest')) {
        return { status: 200, body: releaseJson(version, tag), finalUrl: url };
      }
      if (url.includes('sums')) {
        return { status: 200, body: `${GOOD} *${STD}\n`, finalUrl: url };
      }
      return { status: 404, body: '', finalUrl: url };
    },
    download: async (asset: any, _sums: any, opts: any) => {
      downloadCalls.push({ asset: asset.name, resume: opts.resume });
      const content = over.content ?? CONTENT;
      const file = join(opts.destDir, asset.name);
      writeFileSync(file, content);
      return {
        file,
        assetName: asset.name,
        sourceIndex: 0,
        sha256: over.digest ?? sha(content),
        bytes: content.length,
      };
    },
  };
}

function paths() {
  const dir = mkdtempSync(join(tmpdir(), 'xs-update-svc-'));
  const update = join(dir, 'update');
  mkdirSync(update, { recursive: true });
  return {
    dir,
    settings: join(dir, 'settings.json'),
    state: join(dir, 'update-state.json'),
    update,
  };
}

function svc(p: ReturnType<typeof paths>, net: FakeNet, currentVersion = '1.0.0.0') {
  return new UpdateService({
    currentVersion,
    apiUrl: 'https://api.test/releases/latest',
    settingsPath: p.settings,
    statePath: p.state,
    updateDir: p.update,
    httpGetText: net.getText as any,
    httpDownload: net.download as any,
    now: () => 1_000_000,
  });
}

async function main() {
  // 1) 同意 → 可用 → 下载 → 待装 → 重启恢复
  {
    const p = paths();
    const net = fakeNet();
    const s = svc(p, net);
    await s.init();
    await s.manualCheck();
    assert.equal(s.getSnapshot().phase, 'needConsent');

    s.consent();
    await s.manualCheck();
    const av = s.getSnapshot();
    assert.equal(av.phase, 'available');
    assert.equal(av.available?.tag, 'v1.0.0.1');
    assert.equal(av.available?.canInstall, true);
    assert.equal(av.available?.changelog[0], '修复内容');

    await s.startDownload();
    const ready = s.getSnapshot();
    assert.equal(ready.phase, 'ready');
    assert.equal(ready.pendingTag, 'v1.0.0.1');
    assert.ok(existsSync(join(p.update, STD)));
    assert.equal(net.downloadCalls.length, 1);

    // 重启后从持久化恢复为 ready（并校验文件哈希）
    const s2 = svc(p, net);
    await s2.init();
    assert.equal(s2.getSnapshot().phase, 'ready');
    assert.equal(s2.getSnapshot().pendingTag, 'v1.0.0.1');

    // 清理：旧 .part 删掉，待装包保留
    mkdirSync(p.update, { recursive: true });
    writeFileSync(join(p.update, 'old.s0.part'), 'x');
    const s3 = svc(p, net);
    await s3.init();
    assert.equal(existsSync(join(p.update, 'old.s0.part')), false);
    assert.ok(existsSync(join(p.update, STD)));
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 2) 无新版不再发额外请求
  {
    const p = paths();
    const net = fakeNet({ tag: 'v1.0.0.0' });
    const s = svc(p, net, '1.0.0.0');
    saveSettings({ ...defaultSettings(), consentVersion: 1 }, p.settings);
    await s.init();
    await s.manualCheck();
    assert.equal(s.getSnapshot().phase, 'upToDate');
    assert.equal(net.calls.length, 1); // 只有 API，没有 sums
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 3) 自动检查四门 + 节流
  {
    const p = paths();
    const net = fakeNet();
    const s = svc(p, net);
    await s.init();
    assert.equal(await s.maybeAutoCheck(true), false); // 默认开关关
    s.consent();
    assert.equal(await s.maybeAutoCheck(true), false); // 同意但开关关
    s.setAutoCheck(true);
    assert.equal(await s.maybeAutoCheck(true), true);
    assert.equal(net.calls.length > 0, true);
    const st = JSON.parse(readFileSync(p.state, 'utf8'));
    assert.equal(st.lastAutoCheckAt, 1_000_000);
    assert.equal(await s.maybeAutoCheck(true), false); // 24h 内
    assert.equal(await s.maybeAutoCheck(false), false); // 离线
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 4) 忽略此版本：自动静默，手动照常展示
  {
    const p = paths();
    const net = fakeNet();
    const s = svc(p, net);
    saveSettings({ autoCheck: true, consentVersion: 1, skippedTag: 'v1.0.0.1', appPath: null }, p.settings);
    await s.init();
    assert.equal(await s.maybeAutoCheck(true), true);
    assert.equal(s.getSnapshot().phase, 'upToDate');
    await s.manualCheck();
    assert.equal(s.getSnapshot().phase, 'available');
    assert.equal(s.getSnapshot().available?.ignored, true);
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 5) 下载后哈希不符：不待装、文件删除
  {
    const p = paths();
    const net = fakeNet({ digest: BAD });
    const s = svc(p, net);
    saveSettings({ ...defaultSettings(), consentVersion: 1 }, p.settings);
    await s.init();
    await s.manualCheck();
    await s.startDownload();
    assert.equal(s.getSnapshot().phase, 'failed');
    assert.equal(s.getSnapshot().error, 'verify');
    assert.equal(existsSync(join(p.update, STD)), false);
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 6) 取消下载：清状态、清临时文件
  {
    const p = paths();
    const net = fakeNet();
    let rejectFn: ((e: Error) => void) | null = null;
    net.download = (asset: any, _sums: any, opts: any) => {
      const file = join(opts.destDir, asset.name + '.s0.part');
      writeFileSync(file, 'partial');
      return new Promise((_resolve, reject) => {
        rejectFn = reject;
        opts.signal?.addEventListener('abort', () => reject(new Error('aborted')), { once: true });
      });
    };
    const s = svc(p, net);
    saveSettings({ ...defaultSettings(), consentVersion: 1 }, p.settings);
    await s.init();
    await s.manualCheck();
    const pDown = s.startDownload();
    await new Promise((r) => setTimeout(r, 10));
    s.cancelDownload();
    await pDown.catch(() => {});
    assert.equal(s.getSnapshot().phase, 'available');
    assert.equal(s.getSnapshot().pendingTag, undefined);
    const st = JSON.parse(readFileSync(p.state, 'utf8'));
    assert.equal(st.download, null);
    rmSync(p.dir, { recursive: true, force: true });
  }

  // 7) 重启后恢复下载：重新检查同一 tag，带上 resume
  {
    const p = paths();
    const net = fakeNet();
    mkdirSync(p.update, { recursive: true });
    writeFileSync(join(p.update, STD + '.s0.part'), 'partial');
    const st: UpdateState = {
      ...defaultUpdateState(),
      download: {
        gen: 1,
        tag: 'v1.0.0.1',
        assetName: STD,
        sourceIndex: 0,
        bytes: 7,
        total: 0,
        etag: null,
        attemptFile: join(p.update, STD + '.s0.part'),
        startedAt: 1,
      },
    };
    saveUpdateState(st, p.state);
    saveSettings({ ...defaultSettings(), consentVersion: 1 }, p.settings);
    const s = svc(p, net);
    await s.init();
    assert.equal(s.getSnapshot().phase, 'downloading');
    assert.equal(s.getSnapshot().bytes, 7);
    await s.resumeDownload();
    assert.equal(s.getSnapshot().phase, 'ready');
    assert.deepEqual(net.downloadCalls[0].resume, { sourceIndex: 0, bytes: 7, etag: null });
    rmSync(p.dir, { recursive: true, force: true });
  }

  console.log('update_service_test: 全部通过');
}

main().catch((e) => {
  console.error(e);
  process.exit(1);
});
