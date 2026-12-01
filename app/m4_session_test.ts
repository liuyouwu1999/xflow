// M4.3-M4.6 集成测试：假 CDP 服务器（进程内）+ 真 Edge headless E2E（环境有则跑）。
// 跑法：node app/m4_session_test.ts
import assert from 'node:assert';
import { createServer, type Server } from 'node:http';
import { spawn, type ChildProcess } from 'node:child_process';
import { mkdtempSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';

import { acceptKey, WsFrameParser, encodeTextFrame } from './cdp_ws.ts';
import { EngineSession } from './engine_session.ts';
import { EnhanceHost } from './enhance_host.ts';
import { drawerScript } from './drawer_script.ts';
import { linkLatencyScript } from './link_latency.ts';
import { screenRecorderScript } from './screen_recorder.ts';

// ---------- 假 CDP 服务器（/json + WS echo）----------
interface FakeState {
  sawDrawerEval: boolean;
  sawTelemetryEval: number;
  configLines: Record<string, unknown>[];
  drawerEvals: number;
  lastSocket: import('node:net').Socket | null;
  setConfigEvals: number; // 收到的 __xsSetConfig 回灌次数
  lastTelemetryExpr: string; // 最近一次遥测推送的表达式
  pageStreaming: boolean | null; // 模拟面板对遥测的返回值（null = 页面上还没有界面）
}

function startFakeCdp(port: number): Promise<{ server: Server; state: FakeState }> {
  const state: FakeState = {
    sawDrawerEval: false,
    sawTelemetryEval: 0,
    configLines: [],
    drawerEvals: 0,
    lastSocket: null,
    setConfigEvals: 0,
    lastTelemetryExpr: '',
    pageStreaming: null,
  };
  const server = createServer((req, res) => {
    if (req.url === '/json') {
      res.setHeader('content-type', 'application/json');
      res.end(
        JSON.stringify([
          {
            id: 'T1',
            type: 'page',
            title: 'fake xcloud',
            url: 'https://www.xbox.com/play',
            webSocketDebuggerUrl: `ws://127.0.0.1:${port}/devtools/page/T1`,
          },
        ]),
      );
      return;
    }
    res.statusCode = 404;
    res.end();
  });
  server.on('upgrade', (req, socket) => {
    const key = String(req.headers['sec-websocket-key']);
    const accept = acceptKey(key);
    socket.write(
      'HTTP/1.1 101 Switching Protocols\r\n' +
        'Upgrade: websocket\r\nConnection: Upgrade\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );
    socket.setNoDelay(true);
    state.lastSocket = socket;
    const parser = new WsFrameParser();
    socket.on('data', (chunk: Buffer) => {
      parser.feed(chunk);
      for (const ev of parser.events.splice(0)) {
        if (ev.type !== 'text') continue;
        const msg = JSON.parse(ev.payload.toString('utf8')) as {
          id?: number;
          method?: string;
          params?: { expression?: string; name?: string };
        };
        if (msg.method === 'Runtime.enable' || msg.method === 'Runtime.addBinding') {
          socket.write(encodeTextFrame(JSON.stringify({ id: msg.id, result: {} })));
          // addBinding 后模拟抽屉回传一个配置 patch（binding 事件）
          if (msg.method === 'Runtime.addBinding') {
            socket.write(
              encodeTextFrame(
                JSON.stringify({
                  method: 'Runtime.bindingCalled',
                  params: { name: '__xsHost', payload: JSON.stringify({ interp: false }) },
                }),
              ),
            );
          }
        } else if (msg.method === 'Runtime.evaluate') {
          const expr = msg.params?.expression ?? '';
          // A2 界面重写后注入脚本用 __xsUI 标识（旧 __xsDrawer 兼容保留）
          if (expr.includes('__xsUI') || expr.includes('__xsDrawer')) {
            state.sawDrawerEval = true;
            state.drawerEvals += 1;
          }
          if (expr.includes('__xsSetConfig')) state.setConfigEvals += 1;
          if (expr.includes('__xsTelemetry')) {
            state.sawTelemetryEval += 1;
            state.lastTelemetryExpr = expr;
          }
          const isDrawer = expr.includes('__xsUI') || expr.includes('__xsDrawer');
          socket.write(
            encodeTextFrame(
              JSON.stringify({
                id: msg.id,
                result: {
                  result: {
                    value: isDrawer
                      ? 'installed'
                      : expr.includes('location.href')
                        ? 'http://x.test/'
                        : expr.includes('__xsTelemetry')
                          ? state.pageStreaming === null
                            ? null
                            : { streaming: state.pageStreaming }
                          : null,
                  },
                },
              }),
            ),
          );
        } else if (msg.id != null) {
          // 通用应答（Page.enable 等非 Runtime 方法：A1 attach 序列扩展后 fake
          // 也要应答，否则 call 挂起阻塞注入）
          socket.write(encodeTextFrame(JSON.stringify({ id: msg.id, result: {} })));
        }
      }
    });
    socket.on('error', () => socket.destroy());
  });
  return new Promise((resolve) => server.listen(port, '127.0.0.1', () => resolve({ server, state })));
}

// ---------- ① 假 CDP 全链路（attach → 注入 → binding 配置 → 遥测推抽屉）----------
async function fakeCdpFlow(): Promise<void> {
  const port = 19222 + (process.pid % 500);
  const { server, state } = await startFakeCdp(port);
  const engineLogs: string[] = [];
  const host = new EnhanceHost({
    exePath: process.execPath,
    args: [
      new URL('./test/fake_engine.mjs', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1'),
    ],
    heartbeatTimeoutMs: 5000,
    onLog: (l) => engineLogs.push(l),
  });
  const session = new EngineSession(host, {
    cdpPort: port,
    onLog: (l) => engineLogs.push('cdp: ' + l),
  });
  let gotInterpFalse = false;
  const origSendConfig = host.sendConfig.bind(host);
  host.sendConfig = (patch: Record<string, unknown>) => {
    state.configLines.push({ ...patch });
    if (patch.interp === false) gotInterpFalse = true;
    origSendConfig(patch);
  };
  host.onMessage = undefined;
  // EnhanceHost 的 onMessage 是构造期选项——重建一个带接线的 host
  host.stop();
  const host2 = new EnhanceHost({
    exePath: process.execPath,
    args: [
      new URL('./test/fake_engine.mjs', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1'),
    ],
    heartbeatTimeoutMs: 5000,
    onMessage: (m) => session.onEngineMessage(m),
    onLog: (l) => engineLogs.push(l),
  });
  session.startAttachLoop();
  host2.start();
  // 等待：注入完成 + binding 配置循环 + 遥测推送（fake engine 100ms 心跳 → 4Hz 节流）
  const deadline = Date.now() + 8000;
  while (Date.now() < deadline && !(state.sawDrawerEval && gotInterpFalse && state.sawTelemetryEval > 0)) {
    await delay(100);
  }
  assert.ok(state.sawDrawerEval, '抽屉脚本已注入');
  assert.ok(gotInterpFalse, 'binding 事件 → config 下发（interp=false）');
  assert.ok(state.configLines.some((c) => c.type === 'config'), 'config 消息形态正确');
  assert.ok(state.sawTelemetryEval > 0, '遥测已推送抽屉（4Hz 节流）');
  assert.ok(state.configLines.every((c) => !('_audioDelayMs' in c)), '应用层键不下发引擎');

  // ---- 2026-11-29 回归：串流门控。应用是单页应用，切到串流页只发 navigatedWithinDocument ----
  const lastCfg = () => state.configLines.filter((c) => c.type === 'config').pop() as Record<string, unknown> | undefined;
  const until = async (pred: () => boolean, ms = 5000) => {
    const end = Date.now() + ms;
    while (Date.now() < end && !pred()) await delay(50);
  };
  const nav = (method: string, url: string) =>
    state.lastSocket?.write(
      encodeTextFrame(JSON.stringify({ method, params: { frame: { url } } })),
    );
  assert.equal(lastCfg()?.paused, true, '主页：门控待机，引擎暂停');
  nav('Page.navigatedWithinDocument', 'https://www.xbox.com/stream?x=1');
  await until(() => lastCfg()?.paused === false);
  assert.equal(lastCfg()?.paused, false, '单页内切到串流页（navigatedWithinDocument）→ 门控放行');
  assert.equal(session.streamActive(), true);
  nav('Page.navigatedWithinDocument', 'https://www.xbox.com/home');
  await until(() => lastCfg()?.paused === true);
  assert.equal(lastCfg()?.paused, true, '切回主页 → 让路');
  // 第三路：导航事件漏掉时，靠遥测推送的返回值（面板回报当前地址是否串流页）
  state.pageStreaming = true;
  await delay(300); // 遥测 4Hz 节流
  session.onEngineMessage({ type: 'telemetry', srcFps: 48, outFps: 144, mode: 'interp', refreshHz: 144 });
  await until(() => lastCfg()?.paused === false);
  assert.equal(lastCfg()?.paused, false, '遥测返回值轮询 → 门控放行');
  assert.ok(state.lastTelemetryExpr.includes('"enabled":true'), '遥测必须带 enabled（否则状态灯永远「已关闭」）');
  assert.ok(/"streaming":(true|false)/.test(state.lastTelemetryExpr) && state.lastTelemetryExpr.includes('"capReady":'),
    '遥测带门控态与引擎能力位');
  state.pageStreaming = false;
  await delay(300);
  session.onEngineMessage({ type: 'telemetry', srcFps: 0, outFps: 0, mode: 'off' });
  await until(() => lastCfg()?.paused === true);
  assert.equal(lastCfg()?.paused, true, '面板回报离开串流页 → 让路');

  // ---- 镂空矩形变化：下发给引擎，但不回灌面板（此前每 60ms 回灌一次）----
  const binding = (payload: Record<string, unknown>) =>
    state.lastSocket?.write(
      encodeTextFrame(
        JSON.stringify({
          method: 'Runtime.bindingCalled',
          params: { name: '__xsHost', payload: JSON.stringify(payload) },
        }),
      ),
    );
  const echoBefore = state.setConfigEvals;
  binding({ _drawerRects: [{ x: 10, y: 20, w: 300, h: 400 }], _dpr: 1.5 });
  await until(() => Array.isArray(lastCfg()?.excludeRects) && (lastCfg()?.excludeRects as unknown[]).length === 1);
  await delay(300);
  assert.deepEqual(lastCfg()?.excludeRects, [{ x: 15, y: 30, w: 450, h: 600 }], 'CSS px × dpr → 物理像素');
  assert.equal(state.setConfigEvals, echoBefore, '只有镂空变化 → 不回灌面板');
  binding({ sharpenStrength: 1.25 });
  await until(() => lastCfg()?.sharpenStrength === 1.25);
  await until(() => state.setConfigEvals > echoBefore);
  assert.ok(state.setConfigEvals > echoBefore, '引擎键变了 → 回灌面板真值');
  console.log('pass gate (same-document nav + telemetry poll) / hole-only no echo');

  // ---- 审阅复验用例 A：target 关闭（裸 TCP close）→ 重连重注入 ----
  state.lastSocket?.destroy();
  const d1 = state.drawerEvals;
  const dl1 = Date.now() + 8000;
  while (Date.now() < dl1 && state.drawerEvals <= d1) await delay(100);
  assert.ok(state.drawerEvals > d1, 'target 关闭后重连并重注入');

  // ---- 审阅复验用例 B：整页导航（executionContextCreated）→ 幂等重注入 ----
  // 重连后的连接上发 context 事件（真 Edge 探针实测：WS 不断、DOM 全灭）
  state.lastSocket?.write(
    encodeTextFrame(JSON.stringify({ method: 'Runtime.executionContextCreated', params: {} })),
  );
  const d2 = state.drawerEvals;
  const dl2 = Date.now() + 8000;
  while (Date.now() < dl2 && state.drawerEvals <= d2) await delay(100);
  assert.ok(state.drawerEvals > d2, '导航 context 事件触发重注入');
  host2.stop();
  session.stop();
  server.close();
  console.log('pass fake-cdp full flow (attach/inject/binding/telemetry/reconnect/reinject)');
}

// ---------- ①b 应用关闭：持续连不上调试端口 → onGone（启动器据此退出，不再空转）----------
async function appGoneFlow(): Promise<void> {
  const host = new EnhanceHost({
    exePath: process.execPath,
    args: ['-e', 'setInterval(() => {}, 60000)'],
    heartbeatTimeoutMs: 60000,
  });
  let why = '';
  const session = new EngineSession(host, {
    cdpPort: 19997 + (process.pid % 20), // 没人监听的端口
    giveUpAfterMs: 300,
    onGone: (r) => {
      why = r;
    },
  });
  session.startAttachLoop();
  const end = Date.now() + 8000;
  while (Date.now() < end && !why) await delay(100);
  session.stop();
  assert.equal(why, 'app unreachable', '持续连不上 → onGone');
  console.log('pass app-gone → onGone');
}

// ---------- ② 真 Edge headless E2E（环境有则跑；无则跳过）----------
async function realEdgeFlow(): Promise<void> {
  const edgeCandidates = [
    'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
    'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
  ];
  const edge = edgeCandidates.find((p) => existsSync(p));
  if (!edge) {
    console.log('skip real-edge E2E (no msedge)');
    return;
  }
  const port = 19555 + (process.pid % 300);
  const userData = mkdtempSync(join(tmpdir(), 'xs-edge-'));
  const proc: ChildProcess = spawn(edge, [
    '--headless=new',
    `--remote-debugging-port=${port}`,
    `--user-data-dir=${userData}`,
    '--no-first-run',
    '--disable-gpu',
    'about:blank',
  ]);
  try {
    // 等 /json 就绪
    const { findPageTarget } = await import('./cdp_client.ts');
    let target = null as null | Awaited<ReturnType<typeof findPageTarget>>;
    for (let i = 0; i < 50 && !target; ++i) {
      await delay(200);
      try {
        target = await findPageTarget(port);
      } catch {
        /* 启动中 */
      }
    }
    assert.ok(target, 'Edge page target 出现');
    const { CdpSession } = await import('./cdp_client.ts');
    const cdp = new CdpSession();
    await cdp.connect(target!.webSocketDebuggerUrl);
    await cdp.call('Runtime.enable');
    const sum = await cdp.evaluate<number>('1+2');
    assert.ok(sum === 3, 'evaluate 往返');
    const r = await cdp.evaluate<string>(drawerScript());
    assert.ok(r === 'installed', '界面注入');
    const dom = await cdp.evaluate<string>(
      "document.getElementById('xs-f7') && document.getElementById('xs-f8') && document.getElementById('xs-entry') ? 'ok' : 'missing'",
    );
    assert.ok(dom === 'ok', '入口按钮 / 监控 / 菜单 DOM 建立成功');
    const uiState = await cdp.evaluate<string>(
      "window.__xsUI ? JSON.stringify({f8:document.getElementById('xs-f8').style.display}) : 'none'",
    );
    assert.ok(uiState.includes('f8'), 'UI 入口 __xsUI 就绪');
    // ---- 链路脚本：语法 smoke + 行为级验证（P0-1 形态的回归：catch 吞错=静默失效）----
    const link = await cdp.evaluate<string>(
      linkLatencyScript({ mode: 'zero', avUnbind: true, turboGamepad: false }),
    );
    assert.ok(typeof link === 'string' && link.includes('"armed"'), '链路脚本注入');
    const unbind = await cdp.evaluate<string>(
      "(function(){var c=document.createElement('canvas');var s=c.captureStream();" +
      "var v=document.createElement('video');v.srcObject=s;" +
      "return (v.srcObject!==s && v.__rawXsStream===s)?'unbound':'not-unbound';})()",
    );
    assert.ok(unbind === 'unbound', '音画解绑生效（srcObject 被替换+原始流保存），got=' + unbind);
    // 录屏脚本语法 smoke（new Function 只查解析错，行为靠真机）
    new Function(screenRecorderScript());
    // 音画钩子：设延迟 → 钩子状态生效
    await cdp.evaluate('window.__xsSetAudioDelay(120)');
    const d = await cdp.evaluate<number>('window.__xsAudioDelayMs');
    assert.ok(d === 120, '音画延迟设置生效');
    // binding 往返（Runtime.addBinding + 调用）
    await cdp.call('Runtime.addBinding', { name: '__xsT' });
    const got: string[] = [];
    cdp.onEvent = (method, params) => {
      if (method === 'Runtime.bindingCalled') got.push(String(params.payload));
    };
    await cdp.evaluate("window.__xsT && window.__xsT('hi')");
    for (let i = 0; i < 20 && !got.length; ++i) await delay(50);
    assert.ok(got.includes('hi'), 'binding 事件往返');
    // ---- 审阅复验：整页导航 → context 事件 → EngineSession 幂等重注入 ----
    // （重注入逻辑在 EngineSession——必须用它测，raw CdpSession 没有该行为）
    const navHost = new EnhanceHost({
      exePath: process.execPath,
      args: ['-e', 'setInterval(()=>{},60000)'],
      heartbeatTimeoutMs: 60000,
    });
    const navSession = new EngineSession(navHost, { cdpPort: port });
    navSession.startAttachLoop();
    await delay(1500); // 等它的 attach + 注入（幂等）
    await cdp.call('Page.enable');
    await cdp.call('Page.navigate', { url: 'about:blank' });
    let alive = 'dead';
    for (let i = 0; i < 40; ++i) {
      await delay(250);
      try {
        alive = await cdp.evaluate<string>(
          "window.__xsUI ? (document.getElementById('xs-f7') ? 'alive' : 'reinjecting') : 'dead'",
        );
        if (alive === 'alive') break;
      } catch {
        /* 导航窗口期 evaluate 失败可容忍 */
      }
    }
    navSession.stop();
    navHost.stop();
    assert.ok(alive === 'alive', '导航后抽屉存活（重注入生效），got=' + alive);
    cdp.close();
    console.log('pass real-edge E2E (evaluate/inject/delay/binding/navigation)');
  } finally {
    proc.kill();
    await delay(300);
    try {
      rmSync(userData, { recursive: true, force: true });
    } catch {
      /* Windows 句柄延迟 */
    }
  }
}

(async () => {
  await fakeCdpFlow();
  await appGoneFlow();
  await realEdgeFlow();
  console.log('ALL M4 SESSION TESTS PASS');
})().catch((e) => {
  console.error('FAIL', e);
  process.exit(1);
});
