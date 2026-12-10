// 画面增强界面（2026-11-29 重做，用户定稿：风格 A「跟 XStreaming 一个样」+ 思源黑体）。
//
// 组成：
//   入口按钮 #xs-entry  右上角常驻，圆点显示工作状态，点击开合菜单（此前只能按 F8）
//   菜单     #xs-f8     常用 5 项 + 说明行 + 「高级选项」6 项（默认收起）
//   监控     #xs-f7     左上角，只在串流页显示；码率/延迟/丢包等，下半「详细」默认收起
//
// 文案与状态推导的纯函数在 ui_logic.ts（fnSource 注入，node 里可单测）。
// 通信不变：__xsHost binding 上行配置；镂空登记表（多矩形，100ms 跟随，只在变化时上报）；
// 热键 F7/F8/F9/F11；手柄 ⧉+R3=菜单、⧉+L3=监控。
//
// 2026-11-29 修掉的硬伤（都在真机/渲染测试里复现过）：
//   - 面板底色规则写成 `[data-xs] .panel`（找子元素），面板自己是那个元素 → 背景全透明
//   - 滑杆填充条 ::after 画在滑块之后 → 滑块左半边被盖
//   - 滑杆只在 mouseup 下发，松在窗口外就丢；拖动中没有实时预览
//   - 重注入只 ensure()，改了代码旧界面也换不掉 → 版本号不一致就整体重装
import { fnSource } from './inject.ts';
import {
  BUFFER_MODES,
  EFFECT_LEVELS,
  VSR_LEVELS,
  TONE_LEVELS,
  deriveStatus,
  eventZh,
  fmt1,
  fmtMs,
  isStreamUrl,
  kEventHintMs,
  levelIndex,
  reasonZh,
  stabilityLabel,
  viewportOrigin,
} from './ui_logic.ts';

/** 界面版本：改了界面就必须改它，否则已打开的页面不会换新。 */
export const UI_VERSION = '2026-12-05.1';

export interface DrawerOptions {
  audioDelayMaxMs?: number; // 默认 250
}

export function drawerScript(opts: DrawerOptions = {}): string {
  const maxDelay = Math.round(opts.audioDelayMaxMs ?? 250);
  return `
(function () {
  'use strict';
  var VERSION = ${JSON.stringify(UI_VERSION)};
  var MAX_DELAY = ${maxDelay};
  if (window.__xsUI && window.__xsUI.version === VERSION) { window.__xsUI.ensure(); return 'already'; }
  if (window.__xsUI && window.__xsUI.dispose) window.__xsUI.dispose();
  removeLegacy();

  // ---- 纯逻辑（ui_logic.ts 注入；node 里同一份源码跑单测）----
  var kEventHintMs = ${JSON.stringify(kEventHintMs)};
  ${pureBlock()}

  var EFFECT_LEVELS = ${JSON.stringify(EFFECT_LEVELS)};
  var VSR_LEVELS = ${JSON.stringify(VSR_LEVELS)};
  var TONE_LEVELS = ${JSON.stringify(TONE_LEVELS)};
  var BUFFER_MODES = ${JSON.stringify(BUFFER_MODES)};
  var MULT_LABELS = ${JSON.stringify(MULT_LABELS)};

  var CSS = ${JSON.stringify(CSS)};
  var MENU_HTML = ${JSON.stringify(menuHtml())};
  var MON_HTML = ${JSON.stringify(monHtml())};
  var DEFAULTS = { interp: true, enhance: true, sharpen: true, sharpenStrength: 0.5, dedupSensitivity: 5,
                   uiProtection: 0.75, splitCompare: 0, interpMultiplier: 0, vsrScale: 100, audioDelayMs: 0, vsync: true,
                   toneLevel: 0, hdrOutput: false };
  var streamClass = 'xse-stream';

  var state = JSON.parse(JSON.stringify(DEFAULTS));
  state.recordFrames = false;
  var caps = { ready: false, interp: true, gpu: '', driver: '', reason: '' };
  var link = { mode: null, avUnbind: null, turboGamepad: null, armed: null };
  var view = { menu: false, monitor: true, detail: false, advanced: false };
  var live = { lastTelAt: 0, streaming: false, enabled: true, paused: false, mode: '', event: null, net: null, tel: null };
  var rec = { active: false, seconds: 0 };
  var upd = { snap: null };
  var pending = [];
  var lastStatus = null;
  var timers = [];
  function later(fn, ms) { var id = setInterval(fn, ms); timers.push(id); return id; }
  function clamp(v, lo, hi) { return Math.min(hi, Math.max(lo, v)); }
  function num(v) { return typeof v === 'number' && isFinite(v) ? v : 0; }

  // ---- 音画同步钩子（AudioNode.connect → per-context DelayNode；API 与旧版一致）----
  var audio = window.__xsAudio = window.__xsAudio || { contexts: [], delayMs: 0 };
  function ensureChain(ctx) {
    for (var i = 0; i < audio.contexts.length; ++i) if (audio.contexts[i].ctx === ctx) return audio.contexts[i];
    var delay = ctx.createDelay(MAX_DELAY / 1000 + 0.001);
    delay.delayTime.value = audio.delayMs / 1000;
    var gain = ctx.createGain();
    gain.connect(delay);
    delay.connect(ctx.destination);
    var recd = { ctx: ctx, delay: delay, gain: gain };
    audio.contexts.push(recd);
    return recd;
  }
  if (!window.__xsAudioHooked) {
    window.__xsAudioHooked = true;
    var origConnect = AudioNode.prototype.connect;
    AudioNode.prototype.connect = function (dest) {
      try {
        if (dest && dest.context && dest.context.destination === dest && window.AudioContext &&
            dest.context instanceof window.AudioContext) {
          return origConnect.call(this, ensureChain(dest.context).gain);
        }
      } catch (e) { /* 钩子失败不阻断播放 */ }
      return origConnect.apply(this, arguments);
    };
  }
  function audioSet(ms) {
    audio.delayMs = clamp(Number(ms) || 0, 0, MAX_DELAY);
    window.__xsAudioDelayMs = audio.delayMs;
    for (var i = 0; i < audio.contexts.length; ++i) {
      try { audio.contexts[i].delay.delayTime.value = audio.delayMs / 1000; } catch (e) { /* 上下文已关闭 */ }
    }
    state.audioDelayMs = audio.delayMs;
  }
  window.__xsSetAudioDelay = audioSet;
  audioSet(audio.delayMs);

  // ---- 全屏 ----
  function fullscreenToggle() {
    if (document.fullscreenElement) {
      if (document.exitFullscreen) document.exitFullscreen();
    } else {
      var el = document.documentElement;
      (el.requestFullscreen || el.webkitRequestFullscreen || function () {}).call(el);
    }
  }
  window.__xsToggleFullscreen = fullscreenToggle;

  // ---- 上行（__xsHost binding；未就绪时攒着，attach 完成后补发）----
  function send(patch) {
    try {
      window.__xsHost(JSON.stringify(patch));
    } catch (e) {
      pending.push(patch);
    }
  }
  function flushPending() {
    if (!pending.length) return;
    var list = pending; pending = [];
    for (var i = 0; i < list.length; ++i) send(list[i]);
  }
  function sendUpdate(msg) {
    try {
      window.__xsUpdate(JSON.stringify(msg));
    } catch (e) {
      /* 更新通道未就绪：忽略（下次 push 会重画状态） */
    }
  }

  // ---- 镂空登记表：入口按钮常驻 + 菜单/监控可见时；只在矩形变化时上报 ----
  var holes = [];
  var lastHoles = '';
  // 镂空坐标 = 视口原点 + 面板的视口内矩形（应用层再乘 dpr）。视口原点不能直接用 window.screenX/Y
  //（那是窗口外框左上角，含标题栏与看不见的边框）——见 ui_logic.viewportOrigin
  function reportHoles() {
    var o = viewportOrigin(window.screenX || 0, window.screenY || 0, window.outerWidth, window.outerHeight,
                           window.innerWidth, window.innerHeight);
    var rects = [];
    for (var i = 0; i < holes.length; ++i) {
      var el = holes[i];
      if (el.style.display === 'none' || !el.isConnected) continue;
      var r = el.getBoundingClientRect();
      if (r.width <= 4 || r.height <= 4) continue;
      rects.push({ x: o.x + r.left, y: o.y + r.top, w: r.width, h: r.height });
    }
    var json = JSON.stringify(rects);
    if (json === lastHoles) return;
    lastHoles = json;
    send({ _drawerRects: rects, _dpr: window.devicePixelRatio || 1 });
  }
  function holeChanged() { lastHoles = ''; reportHoles(); }

  // ---- 样式与 DOM ----
  var css = document.createElement('style');
  css.id = 'xse-style';
  css.textContent = CSS;
  var entry = document.createElement('div');
  entry.id = 'xs-entry';
  entry.setAttribute('data-xse', '');
  entry.setAttribute('role', 'button');
  entry.tabIndex = 0;
  entry.title = '画面增强设置（F8）';
  entry.innerHTML = '<span class="dot"></span>画面增强';
  var menu = document.createElement('div');
  menu.id = 'xs-f8';
  menu.setAttribute('data-xse', '');
  menu.setAttribute('role', 'dialog');
  menu.setAttribute('aria-label', '画面增强');
  menu.innerHTML = MENU_HTML;
  var mon = document.createElement('div');
  mon.id = 'xs-f7';
  mon.setAttribute('role', 'status');
  mon.setAttribute('aria-label', '画面增强监控');
  mon.setAttribute('data-xse', '');
  mon.innerHTML = MON_HTML;
  function mount() {
    // 重挂到 DOM 末尾赢 z-index 平局（应用后挂的同层级元素会盖住我们）
    document.documentElement.appendChild(css);
    document.documentElement.appendChild(mon);
    document.documentElement.appendChild(menu);
    document.documentElement.appendChild(entry);
  }
  function $(id) { return document.getElementById(id); }
  mount(); // 先挂进文档，下面的 getElementById 才找得到
  var E = {};
  ['close','dot','status','sw-interp','row-effect','seg-effect','row-vsync','sw-vsync','sw-sharp','row-strength',
   'sl-sharp','v-sharp','sl-audio','v-audio','compare','rec','fs','reset','done','adv-toggle','adv-body',
   'upd','upd-text','upd-act','upd-ignore','upd-auto',
   'seg-mult','sl-uiprot','v-uiprot','seg-vsr','seg-buffer','sw-avunbind','turbo-state','sw-turbo','row-tone','seg-tone','row-hdr','sw-hdr','hdr-state',
   'm-vsr',
   'm-dot','m-status','m-hz','m-fps','m-gen','m-bps','m-rtt','m-loss','m-res','m-lat','more-toggle','more','bars',
   'm-low','m-gap','m-brk','m-cap','m-proc','m-disp','m-wait','m-why','m-stall'].forEach(function (k) {
    E[k] = $('xse-' + k);
  });

  // ---- 显隐 ----
  function showMenu(v) {
    view.menu = !!v;
    menu.style.display = view.menu ? 'block' : 'none';
    holeChanged();
  }
  function showMonitor(v) {
    view.monitor = !!v;
    send({ _uiPref: { monitor: view.monitor } });
    renderStatus();
    holeChanged();
  }
  holes = [entry, menu, mon];
  later(reportHoles, 100);
  window.addEventListener('resize', holeChanged);
  showMenu(false);

  // ---- 交互 ----
  function bindToggle(el, get, set) {
    function flip() { set(!get()); }
    el.addEventListener('click', flip);
    el.addEventListener('keydown', function (e) {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); flip(); }
    });
  }
  function bindSeg(el, pick) {
    el.addEventListener('click', function (e) {
      var t = e.target.closest('i');
      if (t && el.contains(t)) pick(t);
    });
  }
  function paintSlider(el, valEl, pct, text) {
    el.querySelector('b').style.width = pct + '%';
    el.querySelector('i').style.left = pct + '%';
    el.setAttribute('aria-valuenow', pct.replace('%', ''));
    el.setAttribute('aria-valuetext', text);
    if (valEl) valEl.textContent = text;
  }
  // 指针捕获：松在窗口外也会收到 pointerup/lostpointercapture；拖动中每 50ms 实时下发一次
  function bindSlider(el, valEl, opt) {
    var dragging = false, lastSend = 0;
    function valueFromX(x) {
      var r = el.getBoundingClientRect();
      var t = r.width > 0 ? clamp((x - r.left) / r.width, 0, 1) : 0;
      var raw = opt.lo + t * (opt.hi - opt.lo);
      if (opt.step) raw = Math.round(raw / opt.step) * opt.step;
      return clamp(raw, opt.lo, opt.hi);
    }
    function paint() {
      var v = state[opt.key];
      paintSlider(el, valEl, ((v - opt.lo) / (opt.hi - opt.lo) * 100).toFixed(2), opt.fmt(v));
    }
    function commit(force) {
      paint();
      var now = Date.now();
      if (force || now - lastSend >= 50) {
        lastSend = now;
        opt.send(state[opt.key]);
      }
    }
    el.addEventListener('pointerdown', function (e) {
      if (e.button !== 0) return;
      e.preventDefault();
      try { el.setPointerCapture(e.pointerId); } catch (err) { /* 捕获失败也能拖 */ }
      dragging = true;
      lastSend = 0;
      state[opt.key] = valueFromX(e.clientX);
      commit(true);
    });
    el.addEventListener('pointermove', function (e) {
      if (!dragging) return;
      state[opt.key] = valueFromX(e.clientX);
      commit(false);
    });
    function end() {
      if (!dragging) return;
      dragging = false;
      commit(true);
    }
    el.addEventListener('pointerup', end);
    el.addEventListener('pointercancel', end);
    el.addEventListener('lostpointercapture', end);
    el.addEventListener('dblclick', function () { state[opt.key] = opt.def; commit(true); });
    el.addEventListener('keydown', function (e) {
      var v = state[opt.key], d = opt.step || (opt.hi - opt.lo) / 20, used = true;
      if (e.key === 'ArrowLeft' || e.key === 'ArrowDown') v -= d;
      else if (e.key === 'ArrowRight' || e.key === 'ArrowUp') v += d;
      else if (e.key === 'Home') v = opt.lo;
      else if (e.key === 'End') v = opt.hi;
      else used = false;
      if (!used) return;
      e.preventDefault();
      state[opt.key] = clamp(opt.step ? Math.round(v / opt.step) * opt.step : v, opt.lo, opt.hi);
      commit(true);
    });
    el._paint = paint;
  }

  // 插帧开关
  bindToggle(E['sw-interp'], function () { return state.interp; }, function (v) {
    state.interp = v; send({ interp: v }); renderMenu(); renderStatus();
  });
  bindToggle(E['sw-sharp'], function () { return state.sharpen; }, function (v) {
    state.sharpen = v; send(v ? { sharpen: true, sharpenStrength: state.sharpenStrength } : { sharpen: false });
    renderMenu();
  });
  // 垂直同步：开 = 引擎 Present 不带撕裂标志（allowTearing=false）。输出帧率的上限始终是屏幕刷新率。
  bindToggle(E['sw-vsync'], function () { return state.vsync; }, function (v) {
    state.vsync = v; send({ allowTearing: !v }); renderMenu();
  });
  // HDR 输出：显示器 HDR 模式下 SDR→PQ 反色调映射呈现；引擎按能力如实降级
  bindToggle(E['sw-hdr'], function () { return state.hdrOutput; }, function (v) {
    state.hdrOutput = v; send({ hdrOutput: v }); renderMenu();
  });
  // 画面效果：三档 ↔ 引擎判定灵敏度
  bindSeg(E['seg-effect'], function (t) {
    var lv = EFFECT_LEVELS[Number(t.getAttribute('data-n'))];
    if (!lv) return;
    state.dedupSensitivity = lv.sensitivity;
    send({ dedupSensitivity: lv.sensitivity });
    renderMenu();
  });
  bindSeg(E['seg-mult'], function (t) {
    state.interpMultiplier = Number(t.getAttribute('data-n'));
    send({ interpMultiplier: state.interpMultiplier });
    renderMenu();
  });
  bindSeg(E['seg-tone'], function (t) {
    var lv = TONE_LEVELS[Number(t.getAttribute('data-n'))];
    if (!lv) return;
    state.toneLevel = lv.level;
    send({ toneLevel: lv.level });
    renderMenu();
  });
  bindSeg(E['seg-vsr'], function (t) {
    var lv = VSR_LEVELS[Number(t.getAttribute('data-n'))];
    if (!lv) return;
    state.vsrScale = lv.scale;
    send({ vsrScale: lv.scale });
    renderMenu();
  });
  bindSeg(E['seg-buffer'], function (t) {
    send({ _linkMode: t.getAttribute('data-n') });
  });
  bindToggle(E['sw-avunbind'], function () { return !!link.avUnbind; }, function (v) { send({ _linkAvUnbind: v }); });
  bindToggle(E['sw-turbo'], function () { return !!link.turboGamepad; }, function (v) { send({ _linkTurbo: v }); });

  bindSlider(E['sl-sharp'], E['v-sharp'], {
    key: 'sharpenStrength', lo: 0, hi: 2, def: 0.5,
    fmt: function (v) { return Math.round(v / 2 * 100) + '%'; },
    send: function (v) { send({ sharpenStrength: Math.round(v * 100) / 100 }); },
  });
  bindSlider(E['sl-uiprot'], E['v-uiprot'], {
    key: 'uiProtection', lo: 0, hi: 1, def: 0.75, step: 0.01,
    fmt: function (v) { return Math.round(v * 100) + '%'; },
    send: function (v) { send({ uiProtection: Math.round(v * 100) / 100 }); },
  });
  bindSlider(E['sl-audio'], E['v-audio'], {
    key: 'audioDelayMs', lo: 0, hi: MAX_DELAY, def: 0, step: 5,
    fmt: fmtMs,
    send: function (v) { audioSet(v); send({ _audioDelayMs: state.audioDelayMs }); },
  });

  E['adv-toggle'].addEventListener('click', function () {
    view.advanced = !view.advanced;
    renderMenu();
    send({ _uiPref: { advanced: view.advanced } });
  });
  E['more-toggle'].addEventListener('click', function () {
    view.detail = !view.detail;
    renderMonitor();
    send({ _uiPref: { detail: view.detail } });
  });
  // 原画/增强整幅切换（2026-12-02 取代分屏对比）：原画 = 锐化/清晰度重建/影调旁路，插帧不受影响
  E['compare'].addEventListener('click', function () {
    state.enhance = !state.enhance;
    send({ enhance: state.enhance });
    renderMenu();
  });
  E['rec'].addEventListener('click', recToggle);
  E['fs'].addEventListener('click', fullscreenToggle);
  E['reset'].addEventListener('click', function () {
    var d = JSON.parse(JSON.stringify(DEFAULTS));
    state.interp = d.interp; state.enhance = d.enhance; state.sharpen = d.sharpen;
    state.sharpenStrength = d.sharpenStrength; state.dedupSensitivity = d.dedupSensitivity;
    state.uiProtection = d.uiProtection; state.splitCompare = d.splitCompare;
    state.interpMultiplier = d.interpMultiplier; state.vsrScale = d.vsrScale; state.vsync = d.vsync;
    audioSet(0);
    send({ interp: d.interp, enhance: d.enhance, sharpen: d.sharpen, sharpenStrength: d.sharpenStrength,
           dedupSensitivity: d.dedupSensitivity, uiProtection: d.uiProtection, splitCompare: d.splitCompare,
           interpMultiplier: d.interpMultiplier, vsrScale: d.vsrScale, allowTearing: !d.vsync, _audioDelayMs: 0 });
    renderMenu(); renderStatus();
  });
  E['upd-act'].addEventListener('click', function () { doUpdateAction(); });
  E['upd-act'].addEventListener('keydown', function (e) {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); doUpdateAction(); }
  });
  E['upd-auto'].addEventListener('click', function () {
    var on = !(upd.snap && upd.snap.autoCheck);
    sendUpdate({ action: 'auto', enabled: on });
  });
  E['upd-auto'].addEventListener('keydown', function (e) {
    if (e.key === 'Enter' || e.key === ' ') {
      e.preventDefault();
      var on = !(upd.snap && upd.snap.autoCheck);
      sendUpdate({ action: 'auto', enabled: on });
    }
  });
  E['upd-ignore'].addEventListener('click', function () {
    var tag = E['upd-ignore']._tag;
    if (tag) sendUpdate({ action: 'ignore', tag: tag });
  });
  E['upd-ignore'].addEventListener('keydown', function (e) {
    if (e.key === 'Enter' || e.key === ' ') {
      e.preventDefault();
      var tag = E['upd-ignore']._tag;
      if (tag) sendUpdate({ action: 'ignore', tag: tag });
    }
  });
  E['close'].addEventListener('click', function () { showMenu(false); });
  E['done'].addEventListener('click', function () { showMenu(false); });
  entry.addEventListener('click', function () { showMenu(!view.menu); });
  entry.addEventListener('keydown', function (e) {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); showMenu(!view.menu); }
  });
  function recToggle() {
    if (!window.__xsRec) return;
    if (window.__xsRec.state().active) window.__xsRec.stop();
    else window.__xsRec.start();
  }

  // 面板内的事件不再冒泡给应用（应用在 window 上有鼠标移动→显示操作栏、按键→转发等监听）
  [menu, mon, entry].forEach(function (root) {
    ['pointerdown', 'pointermove', 'pointerup', 'mousedown', 'mousemove', 'mouseup', 'click', 'dblclick', 'wheel',
     'contextmenu', 'keydown', 'keyup', 'keypress'].forEach(function (ev) {
      root.addEventListener(ev, function (e) { e.stopPropagation(); });
    });
  });

  // ---- 热键 / 手柄 ----
  function onKey(e) {
    if (e.key === 'F8') { e.preventDefault(); showMenu(!view.menu); }
    else if (e.key === 'F7') { e.preventDefault(); showMonitor(!view.monitor); }
    else if (e.key === 'F9') { e.preventDefault(); recToggle(); }
    else if (e.key === 'F11') { e.preventDefault(); fullscreenToggle(); }
    else if (e.key === 'Escape' && view.menu) showMenu(false);
  }
  window.addEventListener('keydown', onKey, true);
  var padR3 = false, padL3 = false;
  later(function () {
    var pads = navigator.getGamepads ? navigator.getGamepads() : [];
    for (var i = 0; i < pads.length; ++i) {
      var p = pads[i];
      if (!p) continue;
      var viewBtn = !!(p.buttons[8] && p.buttons[8].pressed);
      var r3 = !!(p.buttons[11] && p.buttons[11].pressed);
      var l3 = !!(p.buttons[10] && p.buttons[10].pressed);
      if (viewBtn && r3 && !padR3) showMenu(!view.menu);
      if (viewBtn && l3 && !padL3) showMonitor(!view.monitor);
      padR3 = viewBtn && r3;
      padL3 = viewBtn && l3;
      break;
    }
  }, 60);

  // ---- 渲染 ----
  function markToggle(el, on) {
    el.classList.toggle('on', !!on);
    el.setAttribute('aria-checked', on ? 'true' : 'false');
  }
  function renderMenu() {
    markToggle(E['sw-interp'], state.interp);
    markToggle(E['sw-hdr'], state.hdrOutput);
    markToggle(E['sw-sharp'], state.sharpen);
    markToggle(E['sw-vsync'], state.vsync);
    E['row-effect'].classList.toggle('off', !state.interp);
    E['row-strength'].classList.toggle('off', !state.sharpen);
    var effIdx = levelIndex(EFFECT_LEVELS, state.dedupSensitivity, 'sensitivity');
    segMark(E['seg-effect'], function (t, i) { return i === effIdx; });
    segMark(E['seg-mult'], function (t) { return Number(t.getAttribute('data-n')) === state.interpMultiplier; });
    segMark(E['seg-vsr'], function (t, i) { return i === levelIndex(VSR_LEVELS, state.vsrScale, 'scale'); });
    segMark(E['seg-tone'], function (t, i) { return i === levelIndex(TONE_LEVELS, state.toneLevel, 'level'); });
    segMark(E['seg-buffer'], function (t) { return t.getAttribute('data-n') === link.mode; });
    E['sl-sharp']._paint(); E['sl-uiprot']._paint(); E['sl-audio']._paint();
    // 原画/增强：label = 现在能切去的状态的反义动作；高亮"原画生效中"（临时观察态）
    E['compare'].textContent = state.enhance ? '切回原画' : '打开增强';
    E['compare'].classList.toggle('on', !state.enhance);
    markToggle(E['sw-avunbind'], link.avUnbind);
    markToggle(E['sw-turbo'], link.turboGamepad);
    var armed = link.armed;
    E['turbo-state'].textContent = armed === null || armed === undefined ? '' : (armed ? '已生效' : '未生效');
    E['turbo-state'].classList.toggle('on', armed === true);
    E['adv-toggle'].classList.toggle('open', view.advanced);
    E['adv-body'].classList.toggle('open', view.advanced);
    holeChanged();
  }
  function segMark(seg, pred) {
    var kids = seg.querySelectorAll('i');
    for (var i = 0; i < kids.length; ++i) kids[i].classList.toggle('on', !!pred(kids[i], i));
  }

  // ---- 监控 ----
  var history = [];   // 输出帧率采样（4Hz × 56 ≈ 14 秒）
  var whyHist = [];   // 判定计数采样（近 10 秒）
  var stallTotal = 0; // 本局串流以来的卡顿次数（码率采样的区间增量累加）
  var wasStreaming = false;
  // 只在收到遥测时采集：渲染函数会被回灌/显隐反复调用，采集不能放在渲染里
  function collect() {
    var t = live.t || {};
    var net = live.net || null;
    history.push(num(t.outFps)); // 引擎 2026-11-29 起 outFps = 画面真正变化的帧率（旧口径是上屏拍数 = 刷新率）
    if (history.length > 56) history.shift();
    if (net && net.ok) stallTotal += num(net.freezes);
    whyHist.push({ t: Date.now(), d: num(t.dupCount), c: num(t.cutCount), h: num(t.holdTicks),
                   n: num(t.noComposeTicks), k: num(t.capTicks) });
    while (whyHist.length > 2 && Date.now() - whyHist[0].t > 10000) whyHist.shift();
  }
  function resetMonitor() { history = []; whyHist = []; stallTotal = 0; }
  function renderMonitor() {
    var t = live.t || {};
    var net = live.net || null;
    var ok = !!lastStatus && lastStatus.tone === 'ok';
    var src = num(t.srcFps), out = num(t.outFps), gen = num(t.interpFps), rep = num(t.repeatFps);
    var hz = num(t.refreshHz);
    // 标题行右侧：刷新率 · 稳定性（工作时才有）
    var hzText = hz > 1 ? Math.round(hz) + ' Hz' : '--';
    if (ok && out > 0.5) hzText += ' · ' + stabilityLabel(num(t.wakeJitterMs));
    E['m-hz'].textContent = hzText;
    // 游戏画面：原始帧率 → 画面真正在变的帧率。每秒重复显示的帧数跟在括号里（0 最顺）。
    // 此前这里显示的是上屏拍数——它就是刷新率，引擎再卡也显示满格（2026-11-29 用户："掉帧很严重，但他还是显示 144 帧"）。
    E['m-fps'].textContent = src > 0.5 && out > 0.5
      ? Math.round(src) + ' → ' + Math.round(out) + ' 帧' + (rep >= 1 ? '（重复 ' + Math.round(rep) + '）' : '') : '--';
    E['m-fps'].title = out > 0.5
      ? '原始 ' + Math.round(src) + ' 帧 → 画面真正在变 ' + Math.round(out) + ' 帧；屏幕每秒刷新 ' + Math.round(hz) + ' 次，输出超不过它'
        + (rep >= 1 ? '；其中 ' + Math.round(rep) + ' 帧是重复显示的' : '；没有重复帧') : '';
    E['m-gen'].textContent = ok ? (gen > 0.5 ? Math.round(gen) + ' 帧' : '0 帧') : '--';
    E['m-bps'].textContent = net && net.ok ? fmtBps(net.kbps) : '--';
    E['m-rtt'].textContent = net ? fmtMs(num(net.rttMs)) : '--';
    E['m-loss'].textContent = net && net.ok ? num(net.lossPct) + '% · ' + fmtMs(num(net.jitterMs)) : '--';
    var v = document.querySelector('video');
    var sw = v && v.videoWidth > 0 ? v.videoWidth : (net && net.w > 0 ? net.w : 0);
    var sh = v && v.videoHeight > 0 ? v.videoHeight : (net && net.h > 0 ? net.h : 0);
    var outW = Math.round(num(t.workW)), outH = Math.round(num(t.workH));
    function shortRes(w, h) {
      if (!w || !h) return '';
      var known = { 720: '720p', 1080: '1080p', 1440: '1440p', 2160: '4K' };
      return known[h] || (w + '×' + h);
    }
    var sFull = sw > 0 ? sw + ' × ' + sh : '';
    var oTxt = outW > 0 ? shortRes(outW, outH) : '';
    var sTxt = sw > 0 ? (oTxt ? shortRes(sw, sh) : sFull) : ''; // 只有源时用全尺寸（旧行为，放得下）
    E['m-res'].textContent = (sTxt && oTxt) ? sTxt + ' → ' + oTxt : (sTxt || oTxt || '--');
    E['m-res'].title = '源 = Xbox 发来的视频像素（协议上限 1080p）→ 输出 = 呈现画面的实际尺寸，全屏时就是显示器分辨率（'
      + (outW > 0 ? outW + ' × ' + outH : '未就绪') + '）。'
      + '驱动 VSR / 基座 FSR 改变的只是"源放大到输出"这一步的算法，不会改变输出分辨率';
    var vsr = typeof caps.vsr === 'number' ? caps.vsr : -1;
    E['m-vsr'].textContent = vsr < 0 ? '--' : (vsr === 0 ? '关' : vsr === 5 ? '开（自动）' : '开（' + vsr + ' 档）');
    E['m-vsr'].title = 'NVIDIA 驱动里的 RTX 视频超分开关（控制面板 → 调整视频图像设置 → RTX 视频增强）'
      + (typeof caps.vsrHdr === 'number' && caps.vsrHdr >= 0 ? '；驱动 RTX 视频 HDR：' + (caps.vsrHdr ? '开' : '关') : '')
      + '。驱动没有提供应用内的实时生效查询——开了之后是否真的在处理，看画面锐度或面板里的状态栏；开关改动重启应用后刷新';
    var add = num(t.addedLatencyMs);
    E['m-lat'].textContent = ok ? (add > 0.05 ? '+' + fmtMs(add) : '0 毫秒') : '--';
    E['more'].classList.toggle('open', view.detail);
    E['more-toggle'].classList.toggle('open', view.detail);
    // 帧率波动图：主视图常驻（用户定案：不用点开「详细」就能看）
    if (!E['bars'].childElementCount) {
      var h = '';
      for (var i = 0; i < 56; ++i) h += '<i class="none"></i>';
      E['bars'].innerHTML = h;
    }
    var bars = E['bars'].children;
    for (var j = 0; j < 56; ++j) {
      var v2 = j < history.length ? history[j] : -1;
      if (v2 < 0 || hz <= 1) { bars[j].className = 'none'; bars[j].style.height = '2px'; continue; }
      var ratio = Math.min(1, v2 / hz);
      bars[j].className = ratio < 0.9 ? 'bad' : '';
      bars[j].style.height = (2 + ratio * 14).toFixed(1) + 'px';
    }
    if (!view.detail) return;
    E['m-low'].textContent = num(t.outFps1Low) > 0.5 ? fmt1(num(t.outFps1Low)) + ' 帧' : '--';
    E['m-gap'].textContent = out > 0.5 ? fmt1(1000 / out) + ' ± ' + fmt1(num(t.wakeJitterMs)) + ' 毫秒' : '--';
    var cap = num(t.captureMs), proc = num(t.flowGpuMs) + num(t.synthGpuMs), disp = num(t.displayLatencyMs);
    E['m-brk'].textContent = ok ? fmtMs(add) : '--';
    E['m-cap'].textContent = ok ? fmtMs(cap) : '--';
    E['m-proc'].textContent = ok ? fmtMs(proc) : '--';
    E['m-disp'].textContent = ok ? fmtMs(disp) : '--';
    E['m-wait'].textContent = ok ? fmtMs(Math.max(0, add - cap - proc - disp)) : '--';
    var why = '--';
    if (whyHist.length >= 2) {
      var a = whyHist[0], b = whyHist[whyHist.length - 1];
      var parts = [];
      if (b.d - a.d > 0) parts.push('画面没变 ' + (b.d - a.d));
      if (b.c - a.c > 0) parts.push('切镜头 ' + (b.c - a.c));
      if (b.h - a.h > 0) parts.push('等光流 ' + (b.h - a.h) + ' 拍');
      if (b.n - a.n > 0) parts.push('没补成 ' + (b.n - a.n) + ' 拍');
      if (b.k - a.k > 0) parts.push('倍数上限 ' + (b.k - a.k) + ' 拍');
      why = parts.length ? parts.join(' · ') : '无';
    }
    E['m-why'].textContent = why;
    E['m-stall'].textContent = net ? stallTotal + ' 次' : '--';
  }
  function fmtBps(kbps) {
    if (kbps >= 1000) return (kbps / 1000).toFixed(1).replace(/\\.0$/, '') + ' Mbps';
    return Math.round(kbps) + ' kbps';
  }
  function shortGpu(name) {
    return String(name || '').replace(/^NVIDIA\\s+/, '').replace(/^GeForce\\s+/, '');
  }

  function statusNow() {
    var t = live.t || {};
    return deriveStatus({
      engineAlive: !!live.lastTelAt && Date.now() - live.lastTelAt <= 1000,
      everReady: caps.ready, capInterp: caps.interp, reason: caps.reason,
      streaming: live.streaming, enabled: live.enabled, interp: state.interp, paused: live.paused,
      mode: live.mode, srcFps: num(t.srcFps), outFps: num(t.outFps),
      event: live.event, now: Date.now(),
    });
  }
  function renderStatus() {
    var st = statusNow();
    lastStatus = st;
    document.documentElement.classList.toggle(streamClass, live.streaming);
    entry.className = st.tone;
    if (upd.snap && (upd.snap.phase === 'available' || upd.snap.phase === 'ready')) entry.classList.add('has-upd');
    E['dot'].className = 'dot ' + st.tone;
    E['m-dot'].className = 'dot ' + st.tone;
    var gpu = shortGpu(caps.gpu);
    E['status'].textContent = (gpu ? gpu + ' · ' : '') + st.text;
    E['status'].title = st.title || '';
    // HDR 输出状态：开了才有话（工作中/显示器不支持），关着不打扰
    var hdrTag = '';
    if (state.hdrOutput) {
      var hs = Math.round(num((live.t || {}).hdrState));
      hdrTag = hs === 1 ? '工作中' : (hs === 2 ? '显示器不支持/未开 HDR' : '加载中…');
    }
    if (E['hdr-state']) E['hdr-state'].textContent = hdrTag;
    // 监控标题只留结论（帧率数字在下面一行里）；低延迟模式用短句，免得把标题行挤换行
    E['m-status'].textContent = st.code === 'on' ? '插帧工作中' : st.text;
    E['m-status'].title = st.title || '';
    E['status'].className = 'stext ' + st.tone;
    E['m-status'].className = 'stext ' + st.tone;
    var showMon = view.monitor && live.streaming;
    mon.style.display = showMon ? 'block' : 'none';
    renderMonitor();
    holeChanged();
  }
  // ---- 更新状态（启动器推下来；这里只画，不联网） ----
  function renderUpdate() {
    if (!E['upd-text']) return;
    var s = upd.snap;
    var cur = (s && s.currentVersion) || '1.0.0.0';
    var text = 'v' + cur + ' · 更新未检查';
    var label = '检查更新';
    var act = 'check';
    var showIgnore = false;
    var busy = false;
    if (s) {
      if (s.phase === 'needConsent') {
        text = '检查更新会向 GitHub 发送请求（不含账号/机器信息）';
        label = '同意并检查'; act = 'consent';
      } else if (s.phase === 'checking') {
        text = '正在检查更新…'; label = '检查中'; act = ''; busy = true;
      } else if (s.phase === 'upToDate') {
        text = 'v' + cur + ' · 已是最新'; label = '再检查'; act = 'check';
      } else if (s.phase === 'available') {
        var a = s.available || {};
        text = '发现 ' + (a.tag || '新版本') + (a.canInstall ? '，可下载' : '，暂无可用安装包');
        label = a.canInstall ? '下载更新' : '查看说明';
        act = a.canInstall ? 'download' : 'open';
        showIgnore = true;
      } else if (s.phase === 'downloading') {
        text = '下载中 ' + (s.percent || 0) + '%'; label = '取消'; act = 'cancel';
      } else if (s.phase === 'ready') {
        text = '已下载 ' + (s.pendingTag || '') + '，重启应用后更新';
        label = '重启更新'; act = 'apply';
      } else if (s.phase === 'failed') {
        var err = s.error || '';
        if (err === 'rateLimited') text = 'GitHub 限流，稍后再试';
        else if (err === 'network') text = '网络连接失败';
        else if (err === 'verify') text = '下载内容校验失败，已丢弃';
        else if (err === 'download') text = '下载失败，可重试';
        else if (err === 'noSums' || err === 'noAsset') text = '这个版本没有可用安装包';
        else if (err === 'badResponse') text = '更新信息格式不对';
        else if (err === 'apply') text = '无法关闭 XStreaming，请手动关闭后重试';
        else if (err === 'install') text = '安装目录不可写，更新已中止';
        else text = '更新失败';
        label = (err === 'download' || err === 'verify') ? '重试下载' : ((err === 'apply' || err === 'install') ? '重试更新' : '重试');
        act = (err === 'download' || err === 'verify') ? 'download' : ((err === 'apply' || err === 'install') ? 'apply' : 'check');
      }
    }
    E['upd-text'].textContent = text;
    E['upd-text'].title = text;
    E['upd-act'].textContent = label;
    E['upd-act']._act = act;
    E['upd-act'].classList.toggle('off', !act);
    var tag = showIgnore && s && s.available ? s.available.tag : '';
    E['upd-ignore']._tag = tag;
    E['upd-ignore'].classList.toggle('off', !showIgnore);
    E['upd'].classList.toggle('busy', busy);
    markToggle(E['upd-auto'], !!(s && s.autoCheck));
    entry.classList.toggle('has-upd', !!(s && (s.phase === 'available' || s.phase === 'ready')));
  }
  function doUpdateAction() {
    var act = E['upd-act']._act;
    if (!act) return;
    if (act === 'open') {
      var u = upd.snap && upd.snap.available && upd.snap.available.htmlUrl;
      if (u) window.open(u, '_blank', 'noopener');
      return;
    }
    sendUpdate({ action: act });
  }
  window.__xsSetUpdate = function (s) {
    upd.snap = s && typeof s === 'object' ? s : null;
    renderUpdate();
  };
  renderUpdate();

  // 引擎停跳后 1 秒内界面要自己变「没响应」（没人再推遥测了；入口按钮的 wait 类由 renderStatus 写）
  later(function () {
    if (!live.lastTelAt || Date.now() - live.lastTelAt <= 1000) return;
    if (lastStatus && lastStatus.code === 'engineLost') return;
    renderStatus();
  }, 250);

  // ---- Host 回灌 ----
  window.__xsSetConfig = function (cfg) {
    var keys = ['interp', 'enhance', 'sharpen', 'sharpenStrength', 'dedupSensitivity', 'uiProtection',
                'splitCompare', 'interpMultiplier', 'vsrScale', 'recordFrames', 'toneLevel',
                'hdrOutput'];
    for (var i = 0; i < keys.length; ++i) if (keys[i] in cfg) state[keys[i]] = cfg[keys[i]];
    if (typeof cfg.allowTearing === 'boolean') state.vsync = !cfg.allowTearing;
    if ('audioDelayMs' in cfg) audioSet(cfg.audioDelayMs);
    renderMenu();
    renderStatus();
    flushPending();
  };
  window.__xsSetGate = function (streaming) { live.streaming = !!streaming; renderStatus(); };
  window.__xsSetReady = function (r) {
    caps.ready = true;
    caps.interp = !!r.interp;
    caps.reason = typeof r.reason === 'string' ? r.reason : '';
    if (r.gpu) caps.gpu = r.gpu;
    if (r.driver) caps.driver = r.driver;
    if (typeof r.vsr === 'number') caps.vsr = r.vsr;
    if (typeof r.vsrHdr === 'number') caps.vsrHdr = r.vsrHdr;
    if (r.interp) live.event = null;
    renderStatus();
  };
  window.__xsSetEvent = function (ev) {
    if (!ev) { live.event = null; } else { live.event = { name: String(ev.name || ''), detail: String(ev.detail || ''), at: Date.now() }; }
    renderStatus();
  };
  window.__xsSetLink = function (st) {
    Object.assign(link, st || {});
    renderMenu();
  };
  window.__xsSetRec = function (st) {
    rec.active = !!(st && st.active);
    rec.seconds = num(st && st.seconds);
    E['rec'].querySelector('.rt').textContent = rec.active ? '停止 ' + rec.seconds + ' 秒' : '录制';
    E['rec'].classList.toggle('pri', rec.active);
    E['rec'].classList.toggle('rec', rec.active);
    holeChanged();
  };
  window.__xsSetView = function (v) {
    Object.assign(view, v || {});
    renderMenu();
    renderStatus();
  };
  window.__xsTelemetry = function (t) {
    live.lastTelAt = Date.now();
    live.t = t;
    live.enabled = t.enabled !== false;
    live.paused = !!t.paused;
    live.streaming = !!t.streaming;
    live.mode = typeof t.mode === 'string' ? t.mode : '';
    live.net = t.net && typeof t.net === 'object' ? t.net : null;
    // 引擎能力位随遥测一起带过来：页面导航后重注入的那份界面不用等下一次 ready
    if (t.capReady === true) {
      caps.ready = true;
      caps.interp = !!t.capInterp;
      caps.reason = typeof t.reason === 'string' ? t.reason : '';
    }
    if (live.streaming && !wasStreaming) resetMonitor(); // 新的一局串流
    wasStreaming = live.streaming;
    if (live.streaming) collect();
    renderStatus();
    // 返回值给应用层做串流门控的轮询依据（4Hz，零额外往返）：应用切页不重新加载文档，
    // 只靠导航事件会漏（2026-11-29 真机实测：整局都停在待机）
    return { streaming: isStreamUrl(location.href) };
  };

  // ---- 入口对象 ----
  window.__xsUI = {
    version: VERSION,
    state: state,
    live: live,
    status: function () { return lastStatus || statusNow(); },
    show: function (which, want) {
      if (which === 'f7') showMonitor(want === undefined ? !view.monitor : !!want);
      else if (which === 'f8') showMenu(want === undefined ? !view.menu : !!want);
      else { showMonitor(true); showMenu(true); }
    },
    ensure: function () {
      mount();
      holeChanged();
      renderMenu();
      renderStatus();
      flushPending(); // 绑定就绪前攒下的上报（attach 早期 context 事件触发的那次注入）
    },
    dispose: function () {
      for (var i = 0; i < timers.length; ++i) clearInterval(timers[i]);
      timers = [];
      window.removeEventListener('keydown', onKey, true);
      window.removeEventListener('resize', holeChanged);
      document.documentElement.classList.remove(streamClass);
      [entry, menu, mon, css].forEach(function (el) { if (el.parentNode) el.parentNode.removeChild(el); });
    },
  };
  renderMenu();
  renderStatus();
  return 'installed';

  function removeLegacy() {
    var ids = ['xs-entry', 'xs-f7', 'xs-f8', 'xse-style'];
    for (var i = 0; i < ids.length; ++i) {
      var el = document.getElementById(ids[i]);
      if (el && el.parentNode) el.parentNode.removeChild(el);
    }
    // 2026-11-29 之前那版注入的样式表没有 id，按内容特征移除
    var styles = document.querySelectorAll('style');
    for (var j = styles.length - 1; j >= 0; --j) {
      if (styles[j].textContent.indexOf('[data-xs] .panel') >= 0 && styles[j].parentNode) {
        styles[j].parentNode.removeChild(styles[j]);
      }
    }
  }
})()
`;
}

// ---- 纯函数注入（顺序无关：都是函数声明，IIFE 内提升）----
function pureBlock(): string {
  return [
    fnSource(reasonZh),
    fnSource(eventZh),
    fnSource(deriveStatus),
    fnSource(levelIndex),
    fnSource(fmt1),
    fnSource(fmtMs),
    fnSource(stabilityLabel),
    fnSource(isStreamUrl),
    fnSource(viewportOrigin),
  ].join('\n');
}

/** 插帧倍数：0 = 自动（随刷新率），2/3/4 = 每帧对最多补 N-1 张。 */
const MULT_VALUES = [0, 2, 3, 4];
const MULT_LABELS = ['自动', '2倍', '3倍', '4倍'];

function menuHtml(): string {
  const segEffect = EFFECT_LEVELS.map((lv, i) => `<i data-n="${i}" data-hint="${lv.label}：${lv.hint}">${lv.label}</i>`).join('');
  const segMult = MULT_LABELS.map((lb, i) => `<i data-n="${MULT_VALUES[i]}">${lb}</i>`).join('');
  const segVsr = VSR_LEVELS.map((lv, i) => `<i data-n="${i}" data-hint="${lv.label}：${lv.hint}">${lv.label}</i>`).join('');
  const segTone = TONE_LEVELS.map((lv, i) => `<i data-n="${i}" data-hint="${lv.label}：${lv.hint}">${lv.label}</i>`).join('');
  const segBuf = BUFFER_MODES.map((m) => `<i data-n="${m.key}" data-hint="${m.label}：${m.hint}">${m.label}</i>`).join('');
  return `
<div class="head"><span class="title">画面增强</span><span class="x" id="xse-close" role="button" title="关闭（F8）">✕</span></div>
<div class="dev"><span class="dot" id="xse-dot"></span><span class="stext" id="xse-status">正在启动增强引擎…</span></div>
<div class="sec">
  <div class="row head-row" data-hint="把低帧率的画面补到显示器的刷新率。关掉后显示原始画面，延迟最低。">
    <span class="lb">插帧</span><span class="tg on" id="xse-sw-interp" role="switch" tabindex="0" aria-label="插帧"></span></div>
  <div class="row" id="xse-row-effect" data-hint="越往右拖影越少，但补出来的帧也越少。鼠标停在各档上有单独说明。">
    <span class="lb">画面效果</span><span class="seg" id="xse-seg-effect">${segEffect}</span></div>
  <div class="row" id="xse-row-vsync" data-hint="开：每张画面跟着屏幕刷新整张换上，不会撕裂。关：画面一补好就试着上屏，可能撕裂（实测两种模式延迟相同）。两种模式下输出帧率的上限都是屏幕刷新率。">
    <span class="lb">垂直同步</span><span class="tg on" id="xse-sw-vsync" role="switch" tabindex="0" aria-label="垂直同步"></span></div>
</div>
<div class="sec">
  <div class="row head-row" data-hint="让画面边缘更清楚。关掉后画面偏软。">
    <span class="lb">锐化</span><span class="tg on" id="xse-sw-sharp" role="switch" tabindex="0" aria-label="锐化"></span></div>
  <div class="row" id="xse-row-strength" data-hint="调太高，边缘会发白、出现颗粒。">
    <span class="lb">强度</span><div class="sl" id="xse-sl-sharp" role="slider" tabindex="0" aria-label="锐化强度"><b></b><i></i></div><span class="val" id="xse-v-sharp">25%</span></div>
</div>
<div class="sec">
  <div class="row" data-hint="声音比口型快，就往右调。">
    <span class="lb">音画同步</span><div class="sl" id="xse-sl-audio" role="slider" tabindex="0" aria-label="音画同步"><b></b><i></i></div><span class="val" id="xse-v-audio">0 毫秒</span></div>
</div>
<div class="foot">
  <span class="btn" id="xse-compare" role="button" tabindex="0" data-hint="整幅画面在增强和原画之间切换。原画 = 锐化、清晰度重建、影调全部旁路（看串流的原始画面）；插帧开着就照常生效。">切回原画</span>
  <span class="btn" id="xse-rec" role="button" tabindex="0" data-hint="录制成视频文件，再点一次结束并保存。快捷键 F9。"><i class="rdot"></i><span class="rt">录制</span></span>
  <span class="btn" id="xse-fs" role="button" tabindex="0" data-hint="切换全屏。快捷键 F11。">全屏</span>
  <span class="btn" id="xse-reset" role="button" tabindex="0" data-hint="把上面所有设置恢复成默认值。">恢复默认</span>
  <span class="btn pri" id="xse-done" role="button" tabindex="0" data-hint="关闭菜单。快捷键 F8。">完成</span>
</div>
<div class="upd" id="xse-upd">
  <span class="ust" id="xse-upd-text">更新未检查</span>
  <span class="upd-auto" data-hint="开启后每 24 小时最多自动检查一次；只向 GitHub 发请求，不含账号或机器信息。"><span>自动</span><span class="tg" id="xse-upd-auto" role="switch" tabindex="0" aria-label="自动检查更新"></span></span>
  <span class="lnk" id="xse-upd-act" role="button" tabindex="0">检查更新</span>
  <span class="lnk" id="xse-upd-ignore" role="button" tabindex="0">忽略</span>
</div>
<div class="adv" id="xse-adv-toggle" data-hint="不常动的设置。">高级选项<i class="chev"></i><span class="adv-n">8 项</span></div>
<div class="sec adv-body" id="xse-adv-body">
  <div class="row wide" data-hint="每张原始画面最多补几张。「自动」是一直补到屏幕刷新率。输出帧率的上限就是屏幕刷新率，倍数再高也超不过它；调低反而会让画面重复。"><span class="lb">插帧倍数</span>
    <span class="seg n4" id="xse-seg-mult">${segMult}</span></div>
  <div class="row" data-hint="血条、地图、文字不参与补帧，保持清晰。调高更清晰，调低更流畅。"><span class="lb">界面清晰保护</span>
    <div class="sl" id="xse-sl-uiprot" role="slider" tabindex="0" aria-label="界面清晰保护"><b></b><i></i></div><span class="val" id="xse-v-uiprot">75%</span></div>
  <div class="row wide" data-hint="先把画面缩小再放大，让边缘更锐。效果因游戏而异，也可能更糊。"><span class="lb">清晰度重建<em>实验</em></span>
    <span class="seg n4" id="xse-seg-vsr">${segVsr}</span></div>
  <div class="row wide" id="xse-row-tone" data-hint="让画面更透、更艳、高光更亮（不改变游戏本身的光影，只是调观感）。过头会假，不喜欢就退档或关。"><span class="lb">影调增强<em>实验</em></span>
    <span class="seg n4" id="xse-seg-tone">${segTone}</span></div>
  <div class="row" id="xse-row-hdr" data-hint="显示器支持 HDR 且 Windows 已开 HDR 时，把串流画面反向映射成真 HDR：高光真实变亮。显示器不支持或未开 HDR 时开关无效，这里会显示原因。"><span class="lb">HDR 输出<em>实验</em></span>
    <span class="tag" id="xse-hdr-state"></span><span class="tg" id="xse-sw-hdr" role="switch" tabindex="0" aria-label="HDR 输出"></span></div>
  <div class="row wide" data-hint="画面时不时卡一下就调大一档，越小延迟越低。"><span class="lb">网络缓冲</span>
    <span class="seg n5" id="xse-seg-buffer">${segBuf}</span></div>
  <div class="row" data-hint="画面不再等声音，延迟更低。口型对不上就调「音画同步」。"><span class="lb">画面不等声音<em>实验</em></span>
    <span class="tg on" id="xse-sw-avunbind" role="switch" tabindex="0" aria-label="画面不等声音"></span></div>
  <div class="row" data-hint="手柄按键立即发出，不排队。当前游戏不支持时会显示「未生效」。"><span class="lb">手柄提速</span>
    <span class="tag" id="xse-turbo-state"></span><span class="tg on" id="xse-sw-turbo" role="switch" tabindex="0" aria-label="手柄提速"></span></div>
</div>`;
}

const CSS = `
#xs-entry,#xs-f8,#xs-f7{position:fixed;z-index:2147483647;font-family:"Noto Sans SC","Microsoft YaHei UI",system-ui,sans-serif;
  font-size:14px;line-height:1.4;color:#f8fafc;font-variant-numeric:tabular-nums;-webkit-font-smoothing:antialiased;
  text-align:left;letter-spacing:normal;user-select:none}
/* 面板内的清零规则必须零优先级（:where）：写成 "#xs-f7 *" 会带着 id 的优先级，
   把后面所有类选择器里的 margin/padding 全部吃掉（渲染实测：行贴边、刷新率不靠右） */
:where(#xs-entry,#xs-f8,#xs-f7) *{box-sizing:border-box;margin:0;padding:0}
:where(#xs-f8,#xs-f7) :where(i,em){font-style:normal}
:where(#xs-f8,#xs-f7) b{font-weight:inherit}
#xs-entry{top:64px;right:12px;display:inline-flex;align-items:center;gap:6px;height:30px;padding:0 12px;border-radius:999px;
  background:#107c10;color:#fff;font-size:12px;font-weight:600;cursor:pointer;border:1px solid transparent}
#xs-entry:hover{background:#158a15}
#xs-entry.off,#xs-entry.warn{background:#131620;border-color:rgba(255,255,255,.16)}
#xs-entry.off:hover,#xs-entry.warn:hover{background:#1a1f2b}
#xs-entry.wait .dot{animation:xse-pulse 1.2s ease-in-out infinite}
html.xse-stream #xs-entry{top:12px;right:120px} /* 2026-11-30 用户要求左移：别挡住应用右上角自带的按钮 */
@keyframes xse-pulse{0%,100%{opacity:1}50%{opacity:.25}}
.dot{width:7px;height:7px;border-radius:50%;background:#22c55e;flex:none;display:inline-block}
#xs-entry .dot{background:#fff}
#xs-entry.off .dot{background:#6b7280}
#xs-entry.warn .dot,#xs-entry.wait .dot{background:#f59e0b}
.dot.off{background:#6b7280}
.dot.warn,.dot.wait{background:#f59e0b}
.stext.off,.stext.wait{color:#9ca3af}
.stext.warn{color:#fbbf24}
#xs-f8,#xs-f7{box-sizing:border-box;width:340px;background:#131620;border:1px solid rgba(255,255,255,.08);border-radius:14px;
  box-shadow:0 14px 44px rgba(0,0,0,.55);overflow:hidden}
#xs-f7{width:272px}
#xs-f8{top:102px;right:12px;padding:14px 16px;display:none;max-height:calc(100vh - 114px);overflow-y:auto;scrollbar-width:thin}
html.xse-stream #xs-f8{top:50px;max-height:calc(100vh - 62px)}
#xs-f7{top:12px;left:12px;display:none;max-height:calc(100vh - 24px);overflow-y:auto;scrollbar-width:thin}
.head{display:flex;align-items:center;justify-content:space-between}
.title{font-size:16px;font-weight:600}
.x{cursor:pointer;opacity:.55;font-size:16px;line-height:1;padding:0 2px}
.x:hover{opacity:1}
.dev{display:flex;align-items:flex-start;gap:6px;margin-top:4px;font-size:13px;color:#9ca3af}
.dev .dot{margin-top:6px}
.stext{min-width:0}
.sec{margin-top:12px;padding-top:10px;border-top:1px solid rgba(255,255,255,.08)}
.row{display:grid;grid-template-columns:100px minmax(0,1fr) 56px;column-gap:10px;align-items:center;height:36px;
  padding:0 6px;margin:0 -6px;border-radius:8px;cursor:default}
.row:hover{background:rgba(255,255,255,.05)}
.row.wide{grid-template-columns:120px minmax(0,1fr)}
.lb{white-space:nowrap}
.head-row .lb{font-weight:500}
.lb em{font-size:10px;line-height:16px;padding:0 4px;border-radius:999px;background:rgba(255,255,255,.1);color:#9ca3af;
  margin-left:4px;vertical-align:1px}
.row.off{opacity:.4;pointer-events:none}
.adv-body .row{grid-template-columns:120px minmax(0,1fr) 56px}
.adv-body .row.wide{grid-template-columns:120px minmax(0,1fr)}
.tg{grid-column:3;justify-self:end;position:relative;width:38px;height:20px;border-radius:999px;background:#3f3f46;
  cursor:pointer;flex:none}
.tg::after{content:"";position:absolute;top:2px;left:2px;width:16px;height:16px;border-radius:50%;background:#fff}
.tg.on{background:#107c10}
.tg.on::after{left:auto;right:2px}
.tg:hover{filter:brightness(1.12)}
.seg{grid-column:2/4;display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:3px}
.seg.n4{grid-template-columns:repeat(4,minmax(0,1fr))}
.seg.n5{grid-template-columns:repeat(5,minmax(0,1fr))}
.seg i{display:flex;align-items:center;justify-content:center;height:28px;padding:0 3px;border-radius:8px;
  background:#1c2130;color:#9ca3af;font-size:13px;cursor:pointer;white-space:nowrap}
.seg i:hover{background:#262d40;color:#e5e7eb}
.seg i.on{background:#107c10;color:#fff;font-weight:600}
.sl{position:relative;height:36px;cursor:pointer;touch-action:none;outline:none}
.sl::before{content:"";position:absolute;left:0;right:0;top:50%;height:4px;margin-top:-2px;border-radius:999px;background:#2a3040}
.sl b{position:absolute;left:0;top:50%;height:4px;margin-top:-2px;border-radius:999px;background:#107c10}
.sl i{position:absolute;top:50%;width:14px;height:14px;margin:-7px 0 0 -7px;border-radius:50%;background:#fff;
  box-shadow:0 1px 3px rgba(0,0,0,.5);z-index:1}
.sl:hover i{width:16px;height:16px;margin:-8px 0 0 -8px}
.sl:focus-visible::before{box-shadow:0 0 0 2px rgba(16,124,16,.6)}
.val{grid-column:3;text-align:right;color:#9ca3af;white-space:nowrap;font-size:13px}
.tag{grid-column:2;justify-self:end;font-size:12px;color:#9ca3af;white-space:nowrap}
.tag.on{color:#22c55e}
.foot{display:grid;grid-template-columns:repeat(4,minmax(0,1fr)) 60px;gap:6px;margin-top:12px}
.btn{height:34px;display:flex;align-items:center;justify-content:center;padding:0 6px;border-radius:8px;
  background:#3f3f46;color:#f8fafc;font-size:13px;white-space:nowrap;cursor:pointer}
.btn:hover{background:#52525b}
.btn.on{background:#1c2130;box-shadow:inset 0 0 0 1px #107c10;color:#fff}
.btn.pri{background:#107c10;color:#fff;font-weight:600}
.btn.pri:hover{background:#158a15}
.rdot{width:6px;height:6px;border-radius:50%;background:#ef4444;margin-right:6px;flex:none}
.btn.rec .rdot{background:#fff;animation:xse-pulse 1s steps(2,end) infinite}
.upd{display:flex;align-items:center;gap:8px;margin-top:8px;min-height:22px;font-size:12px;color:#9ca3af}
.upd .ust{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.upd .upd-auto{display:flex;align-items:center;gap:4px;flex:none;color:#9ca3af}
.upd .upd-auto .tg{grid-column:auto;width:30px;height:16px}
.upd .upd-auto .tg::after{width:12px;height:12px}
.upd .lnk{flex:none;cursor:pointer;color:#22c55e;white-space:nowrap}
.upd .lnk:hover{color:#4ade80;text-decoration:underline}
.upd .lnk.off{display:none}
.upd.busy .lnk{opacity:.55;pointer-events:none}
#xs-entry.has-upd::after{content:'';width:7px;height:7px;border-radius:50%;background:#f59e0b;flex:none}
.adv{margin:6px -6px 0 -6px;height:36px;display:flex;align-items:center;gap:8px;color:#9ca3af;font-size:13px;
  cursor:pointer;padding:0 6px;border-radius:8px;white-space:nowrap}
.adv:hover{background:rgba(255,255,255,.05);color:#e5e7eb}
.adv .adv-n{margin-left:auto}
.chev{width:6px;height:6px;border-right:1.5px solid currentColor;border-top:1.5px solid currentColor;
  transform:rotate(45deg);margin:0 3px 2px 1px}
.adv.open .chev{transform:rotate(-45deg);margin:2px 3px 0 1px}
.adv-body{display:none}
.adv-body.open{display:block}
.mhead{display:flex;align-items:flex-start;gap:6px;min-height:28px;padding:6px 14px 2px;font-weight:500}
.mhead .dot{margin-top:6px}
.hz{margin-left:auto;font-weight:400;color:#9ca3af;white-space:nowrap;padding-left:8px}
.mbtn{flex:none;display:inline-flex;align-items:center;gap:4px;cursor:pointer;color:#9ca3af;white-space:nowrap;
  padding-left:8px;font-size:12px;font-weight:400}
.mbtn:hover{color:#e5e7eb}
.mbtn.open .chev{transform:rotate(-45deg);margin:2px 3px 0 1px}
.kv{display:grid;grid-template-columns:96px minmax(0,1fr);column-gap:8px;align-items:baseline;min-height:22px;
  padding:0 14px;font-size:13px}
.kv span{color:#9ca3af;white-space:nowrap}
.kv b{font-weight:500;text-align:right;white-space:nowrap}
.kv.wrap{grid-template-columns:1fr;row-gap:2px;padding-top:4px}
.kv.wrap b{padding-bottom:2px}
.kv em{color:#6b7280;font-size:10px;margin-left:5px}
.kv2{display:grid;grid-template-columns:1fr 1fr;column-gap:10px;padding:0 14px 2px}
.kv2 div{display:grid;grid-template-columns:auto 1fr;column-gap:5px;align-items:baseline;min-height:22px;
  font-size:12px;color:#9ca3af;white-space:nowrap}
.kv2 b{font-weight:500;color:#f8fafc;text-align:right}
.more{display:none;padding:2px 0}
.more.open{display:block}
#xs-f7{padding-bottom:6px}
.bars{display:flex;align-items:flex-end;gap:1px;height:16px;align-self:center}
.bars i{flex:1;min-height:2px;background:#22c55e;border-radius:1px;opacity:.75}
.bars i.bad{background:#f59e0b;opacity:.95}
.bars i.none{background:#2a3040;opacity:1}
`;
function monHtml(): string {
  return `
<div class="mhead"><span class="dot" id="xse-m-dot"></span><span class="stext" id="xse-m-status">正在启动增强引擎…</span><span class="hz" id="xse-m-hz">--</span><span class="mbtn" id="xse-more-toggle" role="button" tabindex="0" title="展开或收起更细的数据">详细<i class="chev"></i></span></div>
<div class="kv"><span>帧率波动</span><div class="bars" id="xse-bars" title="最近 14 秒画面真正在变的帧率，每根 1/4 秒；发黄表示低于刷新率的九成"></div></div>
<div class="kv"><span>游戏画面</span><b id="xse-m-fps">--</b></div>
<div class="kv"><span>其中补帧</span><b id="xse-m-gen">--</b></div>
<div class="kv"><span>码率</span><b id="xse-m-bps">--</b></div>
<div class="kv"><span>网络延迟</span><b id="xse-m-rtt">--</b></div>
<div class="kv"><span>丢包 · 抖动</span><b id="xse-m-loss">--</b></div>
<div class="kv"><span>分辨率</span><b id="xse-m-res">--</b></div>
<div class="kv"><span>驱动超分</span><b id="xse-m-vsr">--</b></div>
<div class="kv"><span>插帧增加的延迟</span><b id="xse-m-lat">--</b></div>
<div class="more" id="xse-more">
  <div class="kv"><span>1% Low</span><b id="xse-m-low">--</b></div>
  <div class="kv"><span>帧间隔</span><b id="xse-m-gap">--</b></div>
  <div class="kv"><span>延迟构成</span><b id="xse-m-brk">--</b></div>
  <div class="kv2">
    <div><span>采集</span><b id="xse-m-cap">--</b></div><div><span>处理</span><b id="xse-m-proc">--</b></div>
    <div><span>上屏</span><b id="xse-m-disp">--</b></div><div><span>等下一帧</span><b id="xse-m-wait">--</b></div>
  </div>
  <div class="kv wrap"><span>没补帧的原因<em>近 10 秒</em></span><b id="xse-m-why">--</b></div>
  <div class="kv"><span>卡顿</span><b id="xse-m-stall">--</b></div>
</div>`;
}
