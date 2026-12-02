// cdp_guard 测试：端口整数闸 + 动态端口 + 属主校验（真实 PowerShell 探针）。
// 跑法：node app/cdp_guard_test.ts
// 属主校验的 ok 路径需要一个"命令行带 --remote-debugging-port=<port>"的监听进程：
// 用系统 Edge（headless）造，无 Edge 则跳过该段（对齐 m4_session_test 的先例）。
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import { existsSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createServer } from 'node:net';

import { parsePortInput, pickFreePort, probeAppDebugPort, verifyCdpOwner } from './cdp_guard.ts';

const delay = (ms) => new Promise((r) => setTimeout(r, ms));

function listen(port) {
  return new Promise((resolve, reject) => {
    const s = createServer(() => {});
    s.once('error', reject);
    s.listen(port, '127.0.0.1', () => resolve(s));
  });
}

// ---- parsePortInput：一切外部来源（CLI / cdp-port.json）必须过整数闸再进命令行 ----
{
  assert.equal(parsePortInput('9222'), 9222);
  assert.equal(parsePortInput(80), 80);
  assert.equal(parsePortInput(' 80 '), 80);
  assert.equal(parsePortInput('65535'), 65535);
  assert.equal(parsePortInput('9222; calc'), null, '注入串必须拒');
  assert.equal(parsePortInput('9222`calc'), null);
  assert.equal(parsePortInput('0'), null);
  assert.equal(parsePortInput('65536'), null);
  assert.equal(parsePortInput('-1'), null);
  assert.equal(parsePortInput('3.14'), null);
  assert.equal(parsePortInput('abc'), null);
  assert.equal(parsePortInput(''), null);
  assert.equal(parsePortInput(undefined), null);
  assert.equal(parsePortInput(null), null);
  assert.equal(parsePortInput({ port: 1 }), null);
  console.log('pass parsePortInput integer gate');
}

// ---- pickFreePort：拿到的端口立即可绑定 ----
{
  const port = await pickFreePort();
  assert.ok(Number.isInteger(port) && port >= 1 && port <= 65535);
  const s = await listen(port); // 能立即绑上 = 真的空
  s.close();
  console.log('pass pickFreePort');
}

// ---- verifyCdpOwner 拒绝路径：无监听 / 同名但命令行无调试参数 / 换名 ----
{
  const freePort = await pickFreePort();
  const none = await verifyCdpOwner(freePort, 'xstreaming');
  assert.equal(none.kind, 'no-listener');

  const s = await listen(0);
  const port = s.address().port;
  try {
    // 本测试进程就叫 node：名字匹配，但命令行没有调试参数 → 必须拒
    const sameNameNoFlag = await verifyCdpOwner(port, 'node');
    assert.equal(sameNameNoFlag.kind, 'mismatch');
    assert.ok(sameNameNoFlag.reason.includes('--remote-debugging-port'), '缺调试参数要挡');
    // 换名直接拒
    const wrongName = await verifyCdpOwner(port, 'xstreaming');
    assert.equal(wrongName.kind, 'mismatch');
    assert.ok(wrongName.reason.includes('node'), '拒因要指认实际属主');
  } finally {
    s.close();
  }
  console.log('pass verifyCdpOwner reject paths');
}

// ---- probeAppDebugPort：目标不在时返回 null（不误报别的进程端口）----
{
  assert.equal(await probeAppDebugPort('xs-no-such-app-xyz'), null);
  console.log('pass probeAppDebugPort none');
}

// ---- 真实 Chromium（Edge headless）：ok 路径 + 反查找回端口 ----
{
  const candidates = [
    'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
    'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
  ];
  const edge = candidates.find((p) => existsSync(p));
  if (!edge) {
    console.log('skip real-edge owner check (no msedge)');
  } else {
    const port = await pickFreePort();
    const userData = mkdtempSync(join(tmpdir(), 'xs-guard-'));
    const proc = spawn(edge, [
      '--headless=new',
      `--remote-debugging-port=${port}`,
      `--user-data-dir=${userData}`,
      '--no-first-run',
      '--disable-gpu',
      'about:blank',
    ], { stdio: 'ignore' });
    try {
      // 等监听出现（属主探针不依赖 /json，但要等 Edge 起来）
      let up = false;
      for (let i = 0; i < 50 && !up; ++i) {
        await delay(200);
        const v = await verifyCdpOwner(port, 'msedge');
        if (v.kind !== 'no-listener') up = true;
      }
      const ok = await verifyCdpOwner(port, 'msedge');
      assert.equal(ok.kind, 'ok', 'Edge 带调试参数启动应通过属主校验: ' + ok.reason);
      assert.equal(ok.localAddress, '127.0.0.1', '只听回环');
      const wrong = await verifyCdpOwner(port, 'xstreaming');
      assert.equal(wrong.kind, 'mismatch', '换名必须拒绝');
      const found = await probeAppDebugPort('msedge');
      assert.equal(found, port, '反查应找回 Edge 的调试端口');
      console.log('pass verifyCdpOwner ok path (real edge)');
    } finally {
      proc.kill();
      await delay(300);
      rmSync(userData, { recursive: true, force: true });
    }
  }
}
console.log('ALL CDP GUARD TESTS PASS');
