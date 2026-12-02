// 界面渲染与交互测试（真 Edge headless）：把 drawerScript 注入无头 Edge，断言版式不变量、
// 状态文案与交互行为。跑法：node app/ui_render_test.ts（无 msedge 则跳过）
// 截图落 build/ui-review/ 供人眼复核（不进仓库：build/ 已忽略）。
//
// 每条版式断言都对应 2026-11-29 真机上出现过的硬伤：
//   - 面板背景透明（底色规则选择器写错）        → 背景色必须不透明
//   - 滑块左半边被填充条盖住                    → 滑块 z-index 高于填充条
//   - 「超分重建 EASU 实验」等标签被截成省略号  → 标签列不得溢出
//   - 「低延迟外推」开关没有名字                → 每一行都有非空标签
//   - 状态灯永远「已关闭」                      → 各状态文案逐一断言
//   - 音频延迟滑杆拖了不生效                    → 拖动必须即时改 __xsAudioDelayMs 并上报
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { CdpSession, findPageTarget } from './cdp_client.ts';
import { drawerScript, UI_VERSION } from './drawer_script.ts';
import { netStatsScript } from './net_stats.ts';

const OUT = resolve('build/ui-review');
const edgeCandidates = [
  'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
  'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
];
const edge = edgeCandidates.find((p) => existsSync(p));
if (!edge) {
  console.log('skip ui render test (no msedge)');
  process.exit(0);
}
mkdirSync(OUT, { recursive: true });
const PORT = 19610 + (process.pid % 200);
const userData = mkdtempSync(join(tmpdir(), 'xs-uirender-'));
const proc = spawn(edge, [
  '--headless=new',
  `--remote-debugging-port=${PORT}`,
  `--user-data-dir=${userData}`,
  '--no-first-run',
  '--disable-gpu',
  '--hide-scrollbars',
  '--window-size=1280,900',
  'about:blank',
]);

// 一张「亮的游戏画面」当背景：面板不透明与否、文字压在亮背景上是否可读，一眼能看出来
const HOST = 'data:text/html;charset=utf-8,' + encodeURIComponent(
  '<!doctype html><html><body style="margin:0;height:100vh;overflow:hidden;' +
  'background:linear-gradient(160deg,#f6e7c8 0%,#edb868 38%,#8aa3bd 70%,#3b4d66 100%)">' +
  '<div id="app" style="position:fixed;left:0;right:0;top:0;height:60px;background:#090a0f"></div>' +
  '<div style="position:fixed;left:30px;top:90px;width:360px;height:180px;background:#131620;border-radius:14px"></div>' +
  '</body></html>',
);

try {
  let target = null as null | Awaited<ReturnType<typeof findPageTarget>>;
  for (let i = 0; i < 50 && !target; ++i) {
    await delay(200);
    try {
      target = await findPageTarget(PORT);
    } catch {
      /* 启动中 */
    }
  }
  assert.ok(target, 'Edge page target 出现');
  const cdp = new CdpSession();
  await cdp.connect(target.webSocketDebuggerUrl);
  await cdp.call('Page.enable');
  await cdp.call('Emulation.setDeviceMetricsOverride', { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });
  await cdp.call('Page.navigate', { url: HOST });
  const ev = <T = unknown>(expr: string): Promise<T> => cdp.evaluate<T>(expr);
  // 慢 runner 上 about:blank→页面 切换期间，evaluate 可能打进正在销毁的 context；
  // 等 readyState=complete 再注入（上限 10 秒），消除导航竞态偶发
  {
    const deadline = Date.now() + 10000;
    for (;;) {
      let state = '';
      try {
        state = await ev<string>('document.readyState');
      } catch {
        /* context 切换中，重试 */
      }
      if (state === 'complete') break;
      if (Date.now() > deadline) throw new Error('page not ready in 10s');
      await delay(200);
    }
  }
  await delay(100);
  const shot = async (name: string): Promise<void> => {
    const r = (await cdp.call('Page.captureScreenshot', { format: 'png' })) as { result?: { data?: string } };
    writeFileSync(join(OUT, name + '.png'), Buffer.from(r.result?.data ?? '', 'base64'));
  };

  // 桩：记录面板上行；再摆一份「旧版界面」的残留，验证会被替换掉
  await ev(`window.__sent = []; window.__xsHost = function (s) { window.__sent.push(JSON.parse(s)); };
    (function () {
      document.documentElement.insertAdjacentHTML('beforeend', '<div id="xs-f8" data-xs class="panel">legacy</div>');
      var s = document.createElement('style');
      s.textContent = ':root{color-scheme:dark}[data-xs] .panel{background:var(--panel)}';
      document.documentElement.appendChild(s);
    })(); void 0`);
  assert.equal(await ev<string>(drawerScript()), 'installed', '注入');
  assert.equal(await ev<string>(`window.__xsUI.version`), UI_VERSION, '界面版本号');
  assert.equal(await ev<string>(`JSON.stringify({ f8: document.querySelectorAll('#xs-f8').length,
    legacyCss: Array.prototype.some.call(document.querySelectorAll('style'), function (s) { return s.textContent.indexOf('[data-xs] .panel') >= 0; }) })`),
    '{"f8":1,"legacyCss":false}', '旧版界面的节点与样式被替换');
  // 同版本重复注入 = 幂等；版本号不同 = 整体重装（节点不重复）
  assert.equal(await ev<string>(drawerScript()), 'already', '同版本重复注入幂等');
  const next = drawerScript().replace(JSON.stringify(UI_VERSION), JSON.stringify(UI_VERSION + '-next'));
  assert.ok(next.includes(UI_VERSION + '-next'), '测试用的新版本号已写入脚本');
  assert.equal(await ev<string>(next), 'installed', '新版本注入');
  assert.equal(
    await ev<string>(`JSON.stringify({ v: window.__xsUI.version, f8: document.querySelectorAll('#xs-f8').length,
      f7: document.querySelectorAll('#xs-f7').length, entry: document.querySelectorAll('#xs-entry').length,
      css: document.querySelectorAll('#xse-style').length })`),
    JSON.stringify({ v: UI_VERSION + '-next', f8: 1, f7: 1, entry: 1, css: 1 }),
    '版本升级：旧界面卸载、节点各只有一个',
  );
  assert.equal(await ev<string>(drawerScript()), 'installed', '换回当前版本');
  console.log('pass install / idempotent / versioned replace / legacy removal');

  // ---- 版式不变量 ----
  await ev(`window.__xsUI.show('f8', true); window.__xsUI.show('f7', true);
    document.getElementById('xse-adv-toggle').click(); document.getElementById('xse-more-toggle').click(); void 0`);
  await delay(100);
  const layout = await ev<string>(`JSON.stringify((function () {
    var out = { problems: [] };
    function alpha(c) { var m = /rgba?\\(([^)]+)\\)/.exec(c); if (!m) return 1; var p = m[1].split(','); return p.length === 4 ? parseFloat(p[3]) : 1; }
    ['xs-f8', 'xs-f7'].forEach(function (id) {
      var cs = getComputedStyle(document.getElementById(id));
      if (alpha(cs.backgroundColor) < 1) out.problems.push(id + ' background is transparent: ' + cs.backgroundColor);
    });
    var menu = document.getElementById('xs-f8');
    if (getComputedStyle(menu).fontFamily.indexOf('Noto Sans SC') > 1) out.problems.push('font: ' + getComputedStyle(menu).fontFamily);
    menu.querySelectorAll('.row').forEach(function (row) {
      var lb = row.querySelector('.lb');
      if (row.closest('.adv-body') && !row.querySelector('.lb')) return;
      if (!lb || !lb.textContent.trim()) out.problems.push('row without label');
      if (row.scrollWidth > row.clientWidth + 1) out.problems.push('row overflows: ' + (lb ? lb.textContent : '?'));
    });
    menu.querySelectorAll('.lb,.seg i,.btn,.val,.tag').forEach(function (el) {
      if (!el.offsetParent) return;
      if (el.scrollWidth > el.clientWidth + 1) out.problems.push('text clipped: ' + el.textContent);
    });
    // 每个可点的东西都能被一句话解释（自己或所在行带 data-hint）
    menu.querySelectorAll('.row,.btn,.adv').forEach(function (el) {
      if (el.closest('.adv-body') && !el.classList.contains('row') && !el.classList.contains('adv')) return;
      if (!el.hasAttribute('data-hint') && !el.closest('[data-hint]')) out.problems.push('no hint: ' + el.textContent.slice(0, 12));
    });
    var sl = menu.querySelector('.sl');
    var zi = function (sel) { return getComputedStyle(sl.querySelector(sel)).zIndex; };
    out.thumbZ = zi('i'); out.fillZ = zi('b');
    if (parseInt(zi('i') || '0', 10) <= parseInt(zi('b') || '0', 10)) out.problems.push('thumb not above fill');
    var mr = menu.getBoundingClientRect(), er = document.getElementById('xs-entry').getBoundingClientRect();
    out.menu = [Math.round(mr.left), Math.round(mr.top), Math.round(mr.width), Math.round(mr.height)];
    out.entry = [Math.round(er.left), Math.round(er.top), Math.round(er.width), Math.round(er.height)];
    if (mr.bottom > innerHeight + 1) out.problems.push('menu taller than viewport');
    if (mr.right > innerWidth + 1 || er.right > innerWidth + 1) out.problems.push('overflows right edge');
    if (er.height < 24 || er.width < 60) out.problems.push('entry too small to click');
    out.advOpen = getComputedStyle(document.getElementById('xse-adv-body')).display;
    out.detailOpen = getComputedStyle(document.getElementById('xse-more')).display;
    out.labels = Array.prototype.map.call(menu.querySelectorAll('.lb'), function (l) { return l.textContent; });
    return out;
  })())`);
  const L = JSON.parse(layout) as { problems: string[]; menu: number[]; entry: number[]; advOpen: string; detailOpen: string; labels: string[] };
  assert.deepEqual(L.problems, [], '版式问题：' + L.problems.join(' | '));
  assert.equal(L.advOpen, 'block', '高级选项展开');
  assert.equal(L.detailOpen, 'block', '监控「详细」展开');
  assert.deepEqual(L.labels.slice(0, 5), ['插帧', '画面效果', '垂直同步', '锐化', '强度'], '常用项的名字与顺序（低延迟模式已删除）');
  assert.equal(L.labels.length, 15, '常用 6 行（锐化与强度算一项，低延迟已删）+ 高级 9 行');
  assert.ok(L.labels.includes('HDR 输出实验'), '高级选项里有 HDR 输出行');
  assert.ok(L.labels.includes('AI 插帧实验'), '高级选项里有 AI 插帧行（em 角标并入 textContent）');
  assert.ok(L.labels.includes('影调增强实验'), '高级选项里有影调增强行');
  console.log('pass layout invariants', JSON.stringify({ menu: L.menu, entry: L.entry }));

  // ---- 状态文案 ----
  const text = (id: string) => ev<string>(`document.getElementById('${id}').textContent`);
  const entryClass = () => ev<string>(`document.getElementById('xs-entry').className`);

  // ---- 更新行 ----
  {
    await ev(`window.__xsSetUpdate({ phase: 'available', currentVersion: '1.0.0.0', autoCheck: true,
      available: { tag: 'v1.0.0.1', canInstall: true, htmlUrl: 'https://example.test', changelog: [], ignored: false } })`);
    assert.equal(await text('xse-upd-text'), '发现 v1.0.0.1，可下载');
    assert.equal(await ev<boolean>(`document.getElementById('xse-upd-auto').classList.contains('on')`), true, '自动检查开关状态');
    assert.equal(await text('xse-upd-act'), '下载更新');
    assert.ok((await entryClass()).includes('has-upd'), '入口按钮出现更新提示');
    assert.equal(await ev<boolean>(`getComputedStyle(document.getElementById('xse-upd-ignore')).display !== 'none'`), true, '忽略链接可见');

    await ev(`window.__xsSetUpdate({ phase: 'downloading', currentVersion: '1.0.0.0', percent: 42 })`);
    assert.equal(await text('xse-upd-text'), '下载中 42%');
    assert.equal(await text('xse-upd-act'), '取消');

    await ev(`window.__xsSetUpdate({ phase: 'ready', currentVersion: '1.0.0.0', pendingTag: 'v1.0.0.1' })`);
    assert.equal(await text('xse-upd-act'), '重启更新');
    assert.ok((await entryClass()).includes('has-upd'), '待装时入口仍有更新提示');

    await ev(`window.__xsSetUpdate(null)`);
    assert.equal(await text('xse-upd-text'), 'v1.0.0.0 · 更新未检查');
    assert.equal((await entryClass()).includes('has-upd'), false, '清空后入口提示消失');
  }
  console.log('pass update row');
  const tel = (over: Record<string, unknown> = {}) =>
    ev(`window.__xsTelemetry(${JSON.stringify({
      enabled: true, interp: true, paused: false, streaming: true, capReady: true, capInterp: true, reason: '',
      mode: 'interp', srcFps: 48, outFps: 144, interpFps: 96, outFps1Low: 138.4, addedLatencyMs: 23.5, captureMs: 0.8,
      flowGpuMs: 0.21, synthGpuMs: 0.06, displayLatencyMs: 13.6, wakeJitterMs: 0.3, dupCount: 4, cutCount: 2,
      lowConfCount: 1, refreshHz: 144,
      net: { ok: true, kbps: 18200, lossPct: 0, rttMs: 3, jitterMs: 2, fps: 48, w: 1920, h: 1080, freezes: 0 },
      ...over,
    })})`);
  // 没在串流页：不管引擎起没起来，先说「还没开始串流」（比「启动中」有用）
  await tel({ streaming: false, paused: true, mode: 'off', srcFps: 0, outFps: 0, interpFps: 0, net: null, capReady: false });
  assert.equal(await text('xse-status'), '还没开始串流', '没在串流页');
  assert.equal(await entryClass(), 'off');
  await ev(`window.__xsSetReady(${JSON.stringify({ interp: true, nvofa: true, gpu: 'NVIDIA GeForce RTX 4070 Ti', driver: '610.88' })})`);
  assert.equal(await text('xse-status'), 'RTX 4070 Ti · 还没开始串流');
  assert.equal(await entryClass(), 'off');
  assert.equal(await ev<string>(`getComputedStyle(document.getElementById('xs-f7')).display`), 'none', '不在串流页不显示监控');
  assert.equal(await ev<boolean>(`document.documentElement.classList.contains('xse-stream')`), false, '不在串流页：面板让开应用顶栏');
  await shot('1-home-idle');
  // 工作中
  await tel({ paused: false });
  assert.equal(await text('xse-status'), 'RTX 4070 Ti · 插帧工作中，48 帧补到 144 帧');
  assert.equal(await entryClass(), 'ok');
  assert.equal(await text('xse-m-fps'), '48 → 144 帧');
  assert.equal(await text('xse-m-gen'), '96 帧');
  assert.equal(await text('xse-m-bps'), '18.2 Mbps', '码率');
  assert.equal(await text('xse-m-rtt'), '3 毫秒');
  assert.equal(await text('xse-m-loss'), '0% · 2 毫秒');
  assert.equal(await text('xse-m-lat'), '+23.5 毫秒');
  assert.equal(await text('xse-m-res'), '1920 × 1080', '没有 video 元素时用统计里的分辨率');
  assert.equal(await text('xse-m-hz'), '144 Hz · 稳定', '刷新率与稳定性并在标题行');
  // 监控面板要紧凑（用户：占地面积太大），帧率波动图不点「详细」也要看得到（用户定案）
  const monLayout = JSON.parse(await ev<string>(`JSON.stringify((function () {
    var mon = document.getElementById('xs-f7');
    var r = mon.getBoundingClientRect();
    var bars = document.getElementById('xse-bars');
    var br = bars.getBoundingClientRect();
    var bad = [];
    mon.querySelectorAll('.kv span,.kv b,.mhead,.mbtn,.hz').forEach(function (el) {
      if (!el.offsetParent) return;
      if (el.scrollWidth > el.clientWidth + 1) bad.push('clipped: ' + el.textContent.slice(0, 14));
    });
    var head = mon.querySelector('.mhead');
    if (head.scrollWidth > head.clientWidth + 1) bad.push('header overflows');
    return { w: Math.round(r.width), h: Math.round(r.height), bad: bad,
      barsInMainView: !bars.closest('.more'), barsShown: br.height >= 14 && br.width >= 100,
      detailOpen: getComputedStyle(document.getElementById('xse-more')).display };
  })())`)) as { w: number; h: number; bad: string[]; barsInMainView: boolean; barsShown: boolean; detailOpen: string };
  assert.deepEqual(monLayout.bad, [], '监控面板没有截断/溢出：' + monLayout.bad.join(' | '));
  assert.ok(monLayout.w <= 280, '监控面板宽度 ≤ 280（实际 ' + monLayout.w + '）');
  assert.equal(monLayout.detailOpen, 'block', '监控「详细」展开');
  assert.equal(monLayout.barsInMainView, true, '帧率波动图在主视图里');
  assert.equal(monLayout.barsShown, true, '帧率波动图有尺寸');
  // 默认（没点「详细」）时的高度才是日常占的面积
  const collapsedH = await ev<number>(`(function () { document.getElementById('xse-more-toggle').click();
    return Math.round(document.getElementById('xs-f7').getBoundingClientRect().height); })()`);
  assert.ok(collapsedH <= 240, '监控面板默认高度 ≤ 240（实际 ' + collapsedH + '；原来 258 还不含波动图）');
  assert.equal(await ev<boolean>(`(document.getElementById('xse-more-toggle').click(),
    getComputedStyle(document.getElementById('xse-more')).display === 'block')`), true, '再点一次重新展开');
  assert.equal(await text('xse-m-gap'), '6.9 ± 0.3 毫秒');
  assert.equal(await text('xse-m-disp'), '13.6 毫秒');
  assert.equal(await text('xse-m-wait'), '8.8 毫秒');
  assert.equal(await text('xse-m-why'), '--', '样本不足 10 秒时先不编');
  await tel({ dupCount: 9, cutCount: 4, lowConfCount: 2 });
  assert.equal(await text('xse-m-why'), '画面没变 5 · 切镜头 2');
  // 真实帧率口径（2026-11-29）：outFps = 画面真正在变的帧率，重复帧数跟在括号里；新原因进「没补帧的原因」
  await tel({ outFps: 106, interpFps: 58, repeatFps: 38, dupCount: 9, cutCount: 4, lowConfCount: 2, holdTicks: 6, noComposeTicks: 0, capTicks: 2 });
  assert.equal(await text('xse-m-fps'), '48 → 106 帧（重复 38）', '不再把上屏拍数（=刷新率）当输出帧率');
  assert.equal(await text('xse-m-gen'), '58 帧');
  assert.equal(await text('xse-m-why'), '画面没变 5 · 切镜头 2 · 等光流 6 拍 · 倍数上限 2 拍', '拿不准不再是不补帧的原因');
  assert.equal(await ev<string>(`getComputedStyle(document.getElementById('xs-f7')).display`), 'block');
  assert.equal(await ev<boolean>(`document.documentElement.classList.contains('xse-stream')`), true, '串流页：面板上移到顶');
  await shot('2-stream-working-detail');
  // 用户关了插帧
  await tel({ enabled: false, interp: false, mode: 'off' });
  assert.equal(await text('xse-status'), 'RTX 4070 Ti · 插帧已关闭，现在显示的是原始画面');
  assert.equal(await entryClass(), 'off');
  assert.equal(await text('xse-m-gen'), '--');
  // 显卡不支持
  await ev(`window.__xsSetReady(${JSON.stringify({ interp: false, nvofa: false, gpu: 'NVIDIA GeForce GTX 1060', driver: '0', reason: 'nvofapi64.dll not loaded' })})`);
  await tel({ capInterp: false, reason: 'nvofapi64.dll not loaded', mode: 'passthrough', interpFps: 0 });
  assert.equal(await text('xse-status'), 'GTX 1060 · 这台显卡用不了插帧：找不到光流组件，需要装 NVIDIA 显卡驱动');
  assert.equal(await entryClass(), 'warn');
  assert.equal(await ev<string>(`document.getElementById('xse-status').title`), 'nvofapi64.dll not loaded', '英文原文只在悬停提示里');
  await ev(`window.__xsSetReady(${JSON.stringify({ interp: true, nvofa: true, gpu: 'NVIDIA GeForce RTX 4070 Ti', driver: '610.88' })})`);
  await tel({});
  // 事件
  await ev(`window.__xsSetEvent(${JSON.stringify({ name: 'deviceLost', detail: 'rebuilding once', at: Date.now() })})`);
  assert.equal(await text('xse-status'), 'RTX 4070 Ti · 显卡设备重置，正在恢复…');
  await ev(`window.__xsSetEvent(null)`);
  assert.equal(await entryClass(), 'ok', '事件撤销后恢复');
  // 引擎停跳
  await delay(1500);
  assert.equal(await text('xse-status'), 'RTX 4070 Ti · 增强引擎没响应，正在重新连接…');
  assert.equal(await entryClass(), 'wait');
  await tel({});
  assert.equal(await entryClass(), 'ok');
  console.log('pass status texts (idle/working/off/low-latency/no-cap/event/engine-lost)');

  // ---- 交互 ----
  const last = (key: string) => ev<Record<string, unknown>>(`(function () { for (var i = window.__sent.length - 1; i >= 0; --i) if ("${key}" in window.__sent[i]) return window.__sent[i]; return null; })()`);
  const sentHas = (patch: Record<string, unknown>) =>
    ev<boolean>(`window.__sent.some(function (p) { return JSON.stringify(p) === ${JSON.stringify(JSON.stringify(patch))}; })`);
  const click = (id: string) => ev(`document.getElementById('${id}').click(); void 0`);
  const segClick = (id: string, n: string) => ev(`(function () { var t = document.querySelector('#${id} i[data-n="${n}"]');
    t.dispatchEvent(new PointerEvent('pointerover', { bubbles: true })); t.click(); return void 0; })()`);

  await click('xse-sw-interp');
  assert.equal(await ev<boolean>(`window.__xsUI.state.interp`), false);
  assert.deepEqual(await last('interp'), { interp: false });
  assert.equal(await ev<boolean>(`document.getElementById('xse-row-effect').classList.contains('off')`), true, '插帧关了，下面的行变暗不可点');
  await click('xse-sw-interp');
  await segClick('xse-seg-effect', '2');
  assert.deepEqual(await last('dedupSensitivity'), { dedupSensitivity: 8 }, '重影更少 = 判定灵敏度 8');
  assert.equal(await ev<string>(`document.querySelector('#xse-seg-effect i.on').textContent`), '重影更少');
  assert.equal(await ev<boolean>(`document.getElementById('xse-hint') === null`), true, '说明框已按用户要求移除');
  assert.equal(await ev<boolean>(`!document.querySelector('.hint')`), true, '菜单里没有说明框元素');
  await segClick('xse-seg-mult', '3');
  assert.deepEqual(await last('interpMultiplier'), { interpMultiplier: 3 }, '「3倍」是 3，不是按钮序号');
  await segClick('xse-seg-vsr', '3');
  assert.deepEqual(await last('vsrScale'), { vsrScale: 55 }, '清晰度重建「强」');
  await segClick('xse-seg-tone', '2');
  assert.deepEqual(await last('toneLevel'), { toneLevel: 2 }, '影调增强「中」是引擎档位 2，不是按钮序号下的别的值');
  await segClick('xse-seg-tone', '0');
  assert.deepEqual(await last('toneLevel'), { toneLevel: 0 }, '影调增强「关」');
  await segClick('xse-seg-buffer', 'balanced');
  assert.deepEqual(await last('_linkMode'), { _linkMode: 'balanced' }, '网络缓冲「标准」');
  // AI 插帧（R2）：M3 盲选（2026-11-29 用户弱偏好 AI）后默认开；关 = 发 aiInterp=false
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-ai').classList.contains('on')`), true, 'AI 插帧默认开');
  await click('xse-sw-ai');
  assert.deepEqual(await last('aiInterp'), { aiInterp: false }, 'AI 插帧关');
  await ev(`window.__xsSetConfig({ aiInterp: false })`);
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-ai').classList.contains('on')`), false, '回灌 aiInterp=false → 开关灭');
  await click('xse-sw-ai');
  assert.deepEqual(await last('aiInterp'), { aiInterp: true }, 'AI 插帧开（恢复默认）');
  // HDR 输出（HDR-M1）：默认关；开 = 发 hdrOutput=true；回灌如实
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-hdr').classList.contains('on')`), false, 'HDR 输出默认关');
  await click('xse-sw-hdr');
  assert.deepEqual(await last('hdrOutput'), { hdrOutput: true }, 'HDR 输出开');
  await ev(`window.__xsSetConfig({ hdrOutput: true })`);
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-hdr').classList.contains('on')`), true, '回灌 hdrOutput=true → 开关亮');
  await click('xse-sw-hdr');
  assert.deepEqual(await last('hdrOutput'), { hdrOutput: false }, 'HDR 输出关（恢复默认）');
  // 垂直同步（2026-11-29 用户要求）：默认开；关 = 引擎 allowTearing=false 之外的那个值
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-vsync').classList.contains('on')`), true, '垂直同步默认开');
  await click('xse-sw-vsync');
  assert.deepEqual(await last('allowTearing'), { allowTearing: true }, '垂直同步关 = 允许撕裂');
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-vsync').classList.contains('on')`), false);
  await ev(`window.__xsSetConfig(${JSON.stringify({ allowTearing: false })})`);
  assert.equal(await ev<boolean>(`document.getElementById('xse-sw-vsync').classList.contains('on')`), true, '引擎回灌 allowTearing=false → 开关亮');
  // 原画/增强整幅切换（2026-12-02 取代分屏对比）：增强态 → "切回原画"；原画态 → "打开增强"
  assert.equal(await ev<string>(`document.getElementById('xse-compare').textContent`), '切回原画', '默认增强态的按钮文案');
  await click('xse-compare');
  assert.deepEqual(await last('enhance'), { enhance: false }, '切回原画 = enhance=false');
  assert.equal(await ev<string>(`document.getElementById('xse-compare').textContent`), '打开增强', '原画态的按钮文案');
  assert.equal(await ev<boolean>(`document.getElementById('xse-compare').classList.contains('on')`), true, '原画生效中高亮');
  await click('xse-compare');
  assert.deepEqual(await last('enhance'), { enhance: true }, '打开增强 = enhance=true');
  assert.equal(await ev<string>(`document.getElementById('xse-compare').textContent`), '切回原画');
  await ev(`window.__xsSetConfig(${JSON.stringify({ enhance: false })})`);
  assert.equal(await ev<string>(`document.getElementById('xse-compare').textContent`), '打开增强', '回灌 enhance=false → 原画态文案');
  await click('xse-compare');
  assert.deepEqual(await last('enhance'), { enhance: true }, '原画态再点 = 回增强');
  console.log('pass toggles / segments / compare');

  // 滑杆：指针拖动 → 拖动中就上报，松手再报一次终值
  const drag = (id: string, t0: number, t1: number) => ev(`(function () {
    var el = document.getElementById('${id}'); var r = el.getBoundingClientRect();
    function pe(type, t) { return new PointerEvent(type, { clientX: r.left + r.width * t, clientY: r.top + r.height / 2,
      pointerId: 7, pointerType: 'mouse', button: 0, buttons: 1, bubbles: true, cancelable: true }); }
    window.__sent.length = 0;
    el.dispatchEvent(pe('pointerdown', ${t0})); el.dispatchEvent(pe('pointermove', ${t1})); el.dispatchEvent(pe('pointerup', ${t1}));
    return document.getElementById('${id.replace('sl-', 'v-')}').textContent;
  })()`);
  assert.equal(await drag('xse-sl-sharp', 0.25, 0.75), '75%');
  const sharpSends = await ev<Record<string, unknown>[]>(`window.__sent.slice()`);
  assert.ok(sharpSends.length >= 2, '按下 + 松手各上报一次：' + sharpSends.length);
  assert.ok(sharpSends.every((p) => typeof p.sharpenStrength === 'number'), '只上报 sharpenStrength');
  assert.ok(Math.abs((sharpSends[sharpSends.length - 1].sharpenStrength as number) - 1.5) < 0.03, '松手的终值 = 75% 处');
  // 键盘：方向键步进
  await ev(`(function () { var el = document.getElementById('xse-sl-audio'); window.__sent.length = 0;
    el.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true, cancelable: true })); return void 0; })()`);
  assert.deepEqual(await last('_audioDelayMs'), { _audioDelayMs: 5 }, '方向键右 = +5 毫秒并上报');
  assert.equal(await ev<number>(`window.__xsAudioDelayMs`), 5, '拖音频滑杆必须真的改延迟（此前只动了界面）');
  assert.equal(await drag('xse-sl-audio', 0.2, 0.6), '150 毫秒');
  assert.equal(await ev<number>(`window.__xsAudioDelayMs`), 150);
  assert.equal(await drag('xse-sl-uiprot', 0.75, 0.1), '10%');
  // 面板内的事件不冒泡到 window（应用在 window 上有鼠标→显示操作栏、按键→转发的监听）
  assert.equal(await ev<string>(`(function () { var seen = 0; var h = function () { ++seen; };
    window.addEventListener('mousemove', h); window.addEventListener('keydown', h);
    var el = document.getElementById('xse-sw-sharp');
    el.dispatchEvent(new MouseEvent('mousemove', { bubbles: true }));
    el.dispatchEvent(new KeyboardEvent('keydown', { key: 'a', bubbles: true }));
    window.removeEventListener('mousemove', h); window.removeEventListener('keydown', h); return String(seen); })()`), '0', '面板内的鼠标/按键事件不传给应用');
  console.log('pass sliders (pointer drag live + keyboard) / audio delay applies / events contained');

  // 说明行 / 高级 / 详细 / 恢复默认 / 入口
  await ev(`var adv = document.getElementById('xse-adv-toggle'); adv.click(); var more = document.getElementById('xse-more-toggle').click(); void 0`);
  assert.equal(await ev<boolean>(`document.getElementById('xse-hint') === null`), true, '说明框已移除（第二轮确认）');
  assert.equal(await ev<string>(`getComputedStyle(document.getElementById('xse-adv-body')).display`), 'none', '高级选项收起');
  assert.equal(await sentHas({ _uiPref: { advanced: false } }), true, '高级选项的开关状态存成偏好');
  assert.equal(await sentHas({ _uiPref: { detail: false } }), true, '「详细」的开关状态存成偏好');
  await click('xse-reset');
  const reset = await last('dedupSensitivity');
  assert.equal(reset?.dedupSensitivity, 5, '恢复默认');
  assert.equal(await ev<number>(`window.__xsAudioDelayMs`), 0);
  assert.equal(await ev<string>(`document.querySelector('#xse-seg-effect i.on').textContent`), '均衡');
  await click('xse-done');
  assert.equal(await ev<string>(`getComputedStyle(document.getElementById('xs-f8')).display`), 'none');
  await click('xs-entry');
  assert.equal(await ev<string>(`getComputedStyle(document.getElementById('xs-f8')).display`), 'block', '入口按钮点开菜单');
  await ev(`window.__xsUI.show('f8', false); document.getElementById('xse-adv-toggle').click(); void 0`);
  await shot('3-menu-advanced');
  await ev(`window.__xsUI.show('f8', true); window.__xsUI.show('f7', false); void 0`);
  await shot('4-menu-plain');
  // 手柄提速状态
  await ev(`window.__xsSetLink(${JSON.stringify({ mode: 'zero', avUnbind: true, turboGamepad: true, armed: false })})`);
  assert.equal(await text('xse-turbo-state'), '未生效');
  assert.equal(await ev<string>(`document.querySelector('#xse-seg-buffer i.on').textContent`), '无');
  console.log('pass hint / collapse / reset / entry / link state');

  // ---- 网络统计钩子：返回 Promise<对象>，差分由两次采样得出 ----
  assert.equal(await ev<string>(netStatsScript()), 'installed');
  assert.equal(await ev<string>(netStatsScript()), 'installed', '幂等');
  assert.equal(await ev<null>(`window.__xsNetStats()`), null, '没有连接 → null');
  assert.equal(await ev<string>(`String(window.RTCPeerConnection.name !== 'RTCPeerConnection' && new window.RTCPeerConnection().connectionState)`), 'new', '连接被登记且仍是合法 RTCPeerConnection');
  console.log('pass net stats hook');
  cdp.close();
  console.log('ALL UI RENDER TESTS PASS  (screenshots: ' + OUT + ')');
} catch (e) {
  console.error('FAIL', e);
  process.exitCode = 1;
} finally {
  proc.kill();
  await delay(300);
  try {
    rmSync(userData, { recursive: true, force: true });
  } catch {
    /* Windows 句柄延迟 */
  }
}
process.exit(process.exitCode ?? 0);
