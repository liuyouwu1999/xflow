// M4.1/M4.2 测试：协议层 + WebSocket 帧编解码。跑法：node app/m4_test.ts
import assert from 'node:assert';
import {
  DEFAULT_CONFIG,
  asError,
  asReady,
  asTelemetry,
  clamp,
  configMessage,
  mergeConfig,
} from './enhance_protocol.ts';
import {
  CdpWsError,
  WsFrameParser,
  acceptKey,
  encodeCloseFrame,
  encodeFrame,
  encodePongFrame,
  encodeTextFrame,
  handshakeRequest,
  newHandshakeKey,
  parseHandshakeResponse,
} from './cdp_ws.ts';
import { isInternalPageUrl, pickPageTarget } from './cdp_client.ts';

// ---- 协议层 ----
{
  const cfg = mergeConfig(DEFAULT_CONFIG, {
    interp: false,
    sharpenStrength: 5,
    dedupSensitivity: 99,
    viewport: { x: 1, y: 2, w: 0, h: 800 },
    excludeRects: [{ x: 0, y: 0, w: 10, h: 10 }],
    recordPath: 'C:/tmp/x.xsr',
  });
  assert.ok(cfg.interp === false);
  assert.ok(cfg.sharpenStrength === 2, 'sharpenStrength 钳到 0..2');
  assert.ok(cfg.dedupSensitivity === 10, 'sensitivity 钳到 1..10');
  assert.ok(cfg.viewport.w === 1, 'viewport.w 下限 1');
  assert.ok(cfg.excludeRects.length === 1);
  assert.ok(cfg.recordPath === 'C:/tmp/x.xsr');
  const msg = configMessage(cfg);
  assert.ok(msg.type === 'config' && (msg as any).interp === false);
  // 未知键忽略：patch 里带垃圾键不影响
  const cfg2 = mergeConfig(DEFAULT_CONFIG, { evil: true } as any);
  assert.ok(!('evil' in cfg2));
  console.log('pass protocol config merge/clamp');
}
{
  // 附录 A.2 契约原样形态（审阅 P0 复验要求）：能力位在嵌套 caps
  const ready = asReady({
    type: 'ready',
    caps: { interp: true, nvofa: true, crossAdapter: false, hdr: false },
    gpu: 'RTX',
  });
  assert.ok(ready?.interp === true && ready.nvofa === true && ready.gpu === 'RTX');
  // 旧 bug 形状（顶层 interp）必须得 false——防回归
  assert.ok(asReady({ type: 'ready', interp: true } as any)?.interp === false);
  assert.ok(asReady({ type: 'telemetry' }) === null);
  const t = asTelemetry({ type: 'telemetry', srcFps: 60, mode: 'interp', junk: 1 });
  assert.ok(t?.srcFps === 60 && t.mode === 'interp' && t.junk === 1, '未知键透传');
  const tBad = asTelemetry({ type: 'telemetry', srcFps: 'NaN?' });
  assert.ok(tBad?.srcFps === 0, '非法数值降级 0');
  // 引擎实际发 "message"（config.h errorMessage；审阅 P1 复验要求）
  const e = asError({ type: 'error', message: 'boom', fatal: true });
  assert.ok(e?.fatal === true && e.msg === 'boom');
  console.log('pass protocol typed views');
}

// ---- WebSocket 帧编解码（RFC6455 互验：自己编码 → 自己解码）----
{
  const key = newHandshakeKey();
  const req = handshakeRequest('/devtools/page/1', key);
  assert.ok(req.includes('Upgrade: websocket'));
  assert.ok(req.includes(`Sec-WebSocket-Key: ${key}`));
  // 服务端应答（正确 accept）
  const resp = Buffer.from(
    'HTTP/1.1 101 Switching Protocols\r\n' +
      `Sec-WebSocket-Accept: ${acceptKey(key)}\r\n\r\n` +
      'EXTRA',
    'latin1',
  );
  const off = parseHandshakeResponse(resp, key);
  assert.ok(resp.toString('latin1', off) === 'EXTRA', '帧数据偏移正确');
  // 错误 accept 拒绝
  assert.throws(() => parseHandshakeResponse(resp, 'wrong-key'), CdpWsError);
  console.log('pass ws handshake');
}
{
  const parser = new WsFrameParser();
  const texts = ['hello', '{"type":"telemetry","srcFps":60}', 'x'.repeat(70000)]; // 70KB 跨 16-bit 长度
  for (const t of texts) parser.feed(encodeTextFrame(t));
  assert.ok(parser.events.length === 3);
  assert.ok(parser.events[0].type === 'text');
  assert.ok(parser.events[0].payload.toString() === 'hello');
  assert.ok(parser.events[2].payload.length === 70000);
  console.log('pass ws text frames roundtrip');
}
{
  const parser = new WsFrameParser();
  // 分片：FIN=0 opcode=1（首）+ FIN=0 opcode=0（续）+ FIN=1 opcode=0（尾）
  const p1 = encodeFrame(0x01, Buffer.from('frag'));
  p1[0] = 0x01; // FIN=0（清高位），opcode=1 保留
  const p2 = encodeFrame(0x00, Buffer.from('ment'));
  p2[0] = 0x00;
  const p3 = encodeFrame(0x00, Buffer.from('ed')); // FIN=1 + opcode 0 = 0x80 ✓
  parser.feed(Buffer.concat([p1, p2, p3]));
  assert.ok(parser.events.length === 1);
  assert.ok(parser.events[0].payload.toString() === 'fragmented');
  // ping → 上层回 pong；close
  parser.feed(encodeFrame(0x9, Buffer.from('ka')));
  parser.feed(encodeCloseFrame());
  assert.ok(parser.events[1].type === 'ping');
  assert.ok(parser.events[2].type === 'close');
  const pong = encodePongFrame(Buffer.from('ka'));
  const pp = new WsFrameParser();
  pp.feed(pong);
  assert.ok(pp.events[0].type === 'pong');
  console.log('pass ws fragmentation/ping/close');
}
{
  // 增量喂入：逐字节喂（解析器需缓冲跨 chunk 帧）
  const parser = new WsFrameParser();
  const frame = encodeTextFrame('chunky');
  for (const b of frame) parser.feed(Buffer.from([b]));
  assert.ok(parser.events.length === 1);
  assert.ok(parser.events[0].payload.toString() === 'chunky');
  console.log('pass ws incremental feed');
}

// ---- page target 选取（安全审阅风险 1 修复：不再盲选首个 page）----
{
  const mk = (id, url, type = 'page') => ({
    id, type, title: id, url,
    webSocketDebuggerUrl: `ws://127.0.0.1:1/devtools/${type}/${id}`,
  });
  const targets = [
    mk('d', 'devtools://devtools/bundled/inspector.html'),
    mk('ext', 'chrome-extension://abc/popup.html'),
    mk('blank', 'about:blank'),
    mk('app', 'app://xstreaming/index.html'),
    mk('web', 'https://www.xbox.com/play'),
  ];
  // hint 命中最优先
  assert.ok(pickPageTarget(targets, 'xbox.com').id === 'web');
  // hint 不中 → app:// 次选
  assert.ok(pickPageTarget(targets, 'contoso.com').id === 'app');
  // 都不中 → 首个非内部页（about:blank 放行——冷启动首窗常态；内部页跳过）
  const noApp = [
    mk('d', 'devtools://devtools/bundled/inspector.html'),
    mk('ext', 'chrome-extension://abc/popup.html'),
    mk('blank', 'about:blank'),
    mk('web', 'https://www.xbox.com/play'),
  ];
  assert.ok(pickPageTarget(noApp, '').id === 'blank');
  // 全是内部页：宁可抛错重试，也不往 devtools/chrome 内部上下文注入
  assert.throws(() => pickPageTarget([mk('d', 'devtools://x'), mk('c', 'chrome://settings')], ''), CdpWsError);
  // 没有任何 page target
  assert.throws(() => pickPageTarget([mk('svc', 'x', 'service')], ''), CdpWsError);
  // isInternalPageUrl：大小写不敏感 + 全前缀
  assert.ok(isInternalPageUrl('CHROME://settings'));
  assert.ok(isInternalPageUrl('chrome-error://chromewebdata'));
  assert.ok(isInternalPageUrl('view-source:http://x'));
  assert.ok(isInternalPageUrl('chrome-untrusted://x'));
  assert.ok(isInternalPageUrl('edge://version'));
  assert.ok(!isInternalPageUrl('about:blank'), 'about:blank 刻意放行');
  assert.ok(!isInternalPageUrl('app://main'));
  assert.ok(!isInternalPageUrl('https://xbox.com'));
  console.log('pass cdp page target selection');
}
console.log('ALL M4 TESTS PASS');
