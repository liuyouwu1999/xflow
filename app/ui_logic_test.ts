// 界面纯逻辑单测（ui_logic.ts）。跑法：node app/ui_logic_test.ts
import assert from 'node:assert';
import {
  BUFFER_MODES,
  EFFECT_LEVELS,
  VSR_LEVELS,
  deriveStatus,
  eventZh,
  fmtMs,
  isStreamUrl,
  levelIndex,
  netStatsDelta,
  reasonZh,
  stabilityLabel,
  viewportOrigin,
  type StatusInput,
} from './ui_logic.ts';
import { fnSource } from './inject.ts';

const S = (over: Partial<StatusInput> = {}): StatusInput => ({
  engineAlive: true,
  everReady: true,
  capInterp: true,
  reason: '',
  streaming: true,
  enabled: true,
  interp: true,
  paused: false,
  mode: 'interp',
  srcFps: 48,
  outFps: 144,
  event: null,
  now: 1000000,
  ...over,
});

// ---- 状态推导：优先级 + 文案 ----
{
  assert.equal(deriveStatus(S({ engineAlive: false })).code, 'engineLost');
  assert.equal(deriveStatus(S({ engineAlive: false, everReady: false })).code, 'engineStarting');
  assert.equal(deriveStatus(S({ engineAlive: false, streaming: false })).text, '增强引擎没响应，正在重新连接…');
  // 没在串流：哪怕插帧开关开着也不能说「已关闭」
  const idle = deriveStatus(S({ streaming: false }));
  assert.equal(idle.code, 'idle');
  assert.equal(idle.text, '还没开始串流');
  assert.equal(deriveStatus(S({ enabled: false })).text, '插帧已关闭，现在显示的是原始画面');
  assert.equal(deriveStatus(S({ interp: false })).code, 'off');
  assert.equal(deriveStatus(S({ paused: true })).text, '正在显示原画');
  // 2026-11-29 真机 bug 的回归：enabled 缺失/开着时不得显示「已关闭」
  assert.notEqual(deriveStatus(S()).text, '已关闭');
  assert.equal(deriveStatus(S()).tone, 'ok');
  assert.equal(deriveStatus(S()).text, '插帧工作中，48 帧补到 144 帧');
  assert.equal(deriveStatus(S({ srcFps: 0, outFps: 0 })).text, '插帧工作中', '没有帧率数据就只说工作中，不编数字');
  assert.equal(deriveStatus(S({ mode: 'passthrough' })).code, 'starting');
  assert.equal(deriveStatus(S({ mode: 'off' })).text, '正在启动插帧…');
  console.log('pass deriveStatus priority/text');
}
{
  // 显卡不支持：界面只写中文一句，英文原文进 title
  const noCap = deriveStatus(S({ capInterp: false, reason: 'nvofapi64.dll not loaded' }));
  assert.equal(noCap.tone, 'warn');
  assert.equal(noCap.text, '这台显卡用不了插帧：找不到光流组件，需要装 NVIDIA 显卡驱动');
  assert.equal(noCap.title, 'nvofapi64.dll not loaded');
  const unknown = deriveStatus(S({ capInterp: false, reason: 'something odd' }));
  assert.equal(unknown.text, '这台显卡用不了插帧：未知原因');
  assert.equal(unknown.title, 'something odd');
  // 用户自己关了插帧 → 不该再报显卡问题
  assert.equal(deriveStatus(S({ capInterp: false, interp: false })).code, 'off');
  // 不在串流页时也不报
  assert.equal(deriveStatus(S({ capInterp: false, streaming: false })).code, 'idle');
  console.log('pass deriveStatus no-cap mapping');
}
{
  const ev = { name: 'degraded', detail: 'reclaim fence failed', at: 1000000 - 1000 };
  const r = deriveStatus(S({ event: ev }));
  assert.equal(r.tone, 'warn');
  assert.equal(r.text, '画面增强暂时停了：显卡同步异常');
  // 过了保留期不再提示
  assert.equal(deriveStatus(S({ event: ev, now: 1000000 + 16000 })).tone, 'ok');
  assert.equal(deriveStatus(S({ event: { name: 'watchdog', detail: '', at: 999999 } })).text, '画面卡住了，已临时切回原画');
  assert.equal(deriveStatus(S({ event: { name: 'rebuild', detail: 'x', at: 999999 } })).tone, 'ok', '内部事件不提示');
  console.log('pass deriveStatus events');
}

// ---- 原因 / 事件映射 ----
{
  assert.equal(reasonZh('').text, '');
  assert.equal(reasonZh('nvOFInit failed (w=160 h=28 grid=4)').text, '光流初始化失败（窗口太小或尺寸不支持）');
  assert.equal(reasonZh('resizing').text, '窗口尺寸变化，正在重建');
  assert.equal(reasonZh('device removed twice').text, '显卡设备丢失');
  assert.equal(reasonZh('present rebuild failed').text, '显示重建失败');
  assert.equal(eventZh('deviceLost', 'rebuilding once').text, '显卡设备重置，正在恢复…');
  assert.equal(eventZh('nvofaLost', 'execute failed').text, '插帧用不了了：未知原因');
  assert.equal(eventZh('whatever', 'x').text, '', '未知事件不提示');
  console.log('pass reasonZh/eventZh');
}

// ---- 档位映射 ----
{
  assert.deepEqual(EFFECT_LEVELS.map((l) => l.sensitivity), [3, 5, 8]);
  assert.deepEqual(VSR_LEVELS.map((l) => l.scale), [100, 85, 70, 55]);
  assert.deepEqual(BUFFER_MODES.map((m) => m.key), ['zero', 'ultra', 'wifi6', 'balanced', 'default']);
  assert.equal(levelIndex(EFFECT_LEVELS, 3, 'sensitivity'), 0);
  assert.equal(levelIndex(EFFECT_LEVELS, 8, 'sensitivity'), 2);
  assert.equal(levelIndex(EFFECT_LEVELS, 7, 'sensitivity'), -1, '不是任何一档：不高亮');
  assert.equal(levelIndex(VSR_LEVELS, 100, 'scale'), 0);
  assert.equal(levelIndex(VSR_LEVELS, 54, 'scale'), -1, '旧界面留下的 54% 不假装命中');
  console.log('pass level mappings');
}

// ---- 格式化 ----
{
  assert.equal(fmtMs(0), '0 毫秒');
  assert.equal(fmtMs(23.5), '23.5 毫秒');
  assert.equal(fmtMs(120.04), '120 毫秒');
  assert.equal(isStreamUrl('app://./zh/stream/?serverid=X'), true);
  assert.equal(isStreamUrl('https://www.xbox.com/play/streaming'), true);
  assert.equal(isStreamUrl('app://./zh/home'), false);
  assert.equal(isStreamUrl(''), false);
  assert.equal(stabilityLabel(0), '--');
  assert.equal(stabilityLabel(1.2), '稳定');
  assert.equal(stabilityLabel(3), '轻微波动');
  assert.equal(stabilityLabel(9), '波动明显');
  console.log('pass fmt / stream url / stability');
}

// ---- 网络统计差分 ----
{
  const base = {
    t: 1000, bytes: 1000, recv: 10, lost: 0, freeze: 0, dropped: 0, decoded: 10, decodeTime: 0.1,
    rttMs: 3, jitterMs: 2, fps: 60, w: 1920, h: 1080,
  };
  assert.equal(netStatsDelta(null, base).ok, false, '首次采样没有差分');
  assert.equal(netStatsDelta(base, { ...base, t: 1100 }).ok, false, '间隔太短');
  assert.equal(netStatsDelta(base, { ...base, t: 2000, bytes: 10 }).ok, false, '计数回绕 = 换了连接');
  const r = netStatsDelta(base, {
    ...base, t: 3000, bytes: 2_325_000 + 1000, recv: 1350, lost: 5, freeze: 1, dropped: 2, decoded: 70, decodeTime: 0.7,
  });
  assert.equal(r.ok, true);
  assert.equal(r.kbps, 9300); // 2,325,000 字节 / 2 秒 × 8 = 9,300,000 bps
  assert.equal(r.lossPct, 0.4); // 5 / (1340 + 5)
  assert.equal(r.freezes, 1);
  assert.equal(r.droppedFrames, 2);
  assert.equal(r.decodeMs, 10); // 0.6 秒 / 60 帧
  console.log('pass netStatsDelta');
}

// ---- 镂空坐标：视口原点（2026-11-29 真机实测数值；原生 ClientToScreen 对照过）----
{
  assert.deepEqual(viewportOrigin(369, 207, 1282, 858, 1266, 819), { x: 377, y: 238 }, '普通窗口');
  assert.deepEqual(viewportOrigin(-8, -8, 1936, 1048, 1920, 1009), { x: 0, y: 23 }, '最大化');
  assert.deepEqual(viewportOrigin(0, 0, 1920, 1080, 1920, 1080), { x: 0, y: 0 }, '全屏 / 无边框');
  console.log('pass viewportOrigin');
}

// ---- 可注入性：fnSource 得到的是去类型的合法 JS ----
{
  for (const f of [deriveStatus, reasonZh, eventZh, levelIndex, fmtMs, stabilityLabel, isStreamUrl, netStatsDelta, viewportOrigin]) {
    const src = fnSource(f);
    assert.ok(/^function \w+\(/.test(src), '注入源码以 function 开头：' + src.slice(0, 30));
    assert.doesNotMatch(src, /:\s*(string|number|boolean)\b/, '不应残留类型标注');
    assert.ok(!src.includes('export '), '不应残留 export');
    assert.doesNotThrow(() => new Function(src), '注入源码可解析：' + src.slice(0, 30));
  }
  console.log('pass fnSource injectable');
}
console.log('ALL UI LOGIC TESTS PASS');
