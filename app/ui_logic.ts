// 界面纯逻辑（可单测、可注入）：状态推导 / 引擎原因映射 / 档位映射 / 串流网络统计差分。
//
// 注入方式：drawer_script.ts 用 fnSource(f) = f.toString() 把这里的函数源码写进页面脚本
// （node 原生 strip-types 之后 toString() 得到的已是去类型的源码）。因此本文件的函数必须：
//   - 只用可擦除的 TS 语法（无 enum / 参数属性 / namespace）；
//   - 自由变量只能是本文件里其它会被一起注入的函数与常量（注入顺序在 drawer_script 里）。
// 文案规则：说人话、先给结论；不出现英文缩写
// 当标签；引擎给的英文技术原因只放进悬停提示（title），界面上只写中文一句。
export type Tone = 'ok' | 'off' | 'warn' | 'wait';

/** 状态推导的输入：全部来自应用层已知的事实，不猜。 */
export interface StatusInput {
  engineAlive: boolean; // 最近 1 秒内收到引擎遥测
  everReady: boolean; // 收到过引擎 ready
  capInterp: boolean; // 最近一次 ready 的 caps.interp
  reason: string; // 最近一次 ready 的原因（英文技术串）
  streaming: boolean; // 当前页面是串流页
  enabled: boolean;
  interp: boolean; // 用户的插帧开关
  paused: boolean; // 生效暂停（按住原画）
  mode: string; // 引擎遥测 mode：passthrough / interp / off（extrapolate 已删除，2026-11-30）
  srcFps: number;
  outFps: number;
  event: { name: string; detail: string; at: number } | null; // 未撤销的引擎事件
  now: number;
}

export interface StatusText {
  code: string;
  tone: Tone;
  text: string;
  title: string; // 悬停提示：引擎原文（界面不展示英文技术串）
}

/** 状态优先级从上到下：引擎没了 > 没在串流 > 用户关了 > 引擎不支持 > 事件 > 启动中 > 工作中。 */
export function deriveStatus(s: StatusInput): StatusText {
  if (!s.engineAlive) {
    return s.everReady
      ? { code: 'engineLost', tone: 'wait', text: '增强引擎没响应，正在重新连接…', title: '' }
      : { code: 'engineStarting', tone: 'wait', text: '正在启动增强引擎…', title: '' };
  }
  if (!s.streaming) return { code: 'idle', tone: 'off', text: '还没开始串流', title: '' };
  if (!s.enabled || !s.interp) {
    return { code: 'off', tone: 'off', text: '插帧已关闭，现在显示的是原始画面', title: '' };
  }
  if (s.paused) return { code: 'paused', tone: 'off', text: '正在显示原画', title: '' };
  if (s.everReady && !s.capInterp) {
    const why = reasonZh(s.reason);
    return {
      code: 'noCap',
      tone: 'warn',
      text: '这台显卡用不了插帧：' + why.text,
      title: why.raw,
    };
  }
  if (s.event && s.now - s.event.at < kEventHintMs) {
    const ev = eventZh(s.event.name, s.event.detail);
    if (ev.text) return { code: 'event', tone: 'warn', text: ev.text, title: ev.raw };
  }
  if (s.mode === 'interp') {
    const both = s.srcFps > 0.5 && s.outFps > 0.5;
    const frames = both ? Math.round(s.srcFps) + ' 帧补到 ' + Math.round(s.outFps) + ' 帧' : '';
    const head = '插帧工作中';
    return { code: 'on', tone: 'ok', text: frames ? head + '，' + frames : head, title: '' };
  }
  return { code: 'starting', tone: 'wait', text: '正在启动插帧…', title: '' };
}

/** 引擎事件提示保留多久（引擎恢复会发 ready，届时应用层直接撤销；这里是兜底）。 */
export const kEventHintMs = 15000;

/** 是否串流页：应用是单页应用，切到串流页不重新加载文档，所以规则只看地址里的 /stream。 */
export function isStreamUrl(href: string): boolean {
  return String(href || '').indexOf('/stream') >= 0;
}

/** 页面视口在屏幕上的原点（CSS px）。
 *  window.screenX/Y 给的是窗口外框左上角（含看不见的缩放边框），画面从标题栏下面才开始。
 *  边框宽 = (outerWidth - innerWidth) / 2，上下的装饰合计 = outerHeight - innerHeight，底边框 = 侧边框。
 *  2026-11-29 真机实测（原生 ClientToScreen 对照）：窗口矩形 (369,207)、视口原点 (377,238)；
 *  最大化 (-8,-8) → (0,23)；全屏 (0,0) → (0,0)。此前直接拿 screenX/Y 当原点，镂空偏左上 8×31。 */
export function viewportOrigin(
  screenX: number, screenY: number, outerW: number, outerH: number, innerW: number, innerH: number,
): { x: number; y: number } {
  const border = (outerW - innerW) / 2;
  return { x: screenX + border, y: screenY + (outerH - innerH) - border };
}

/** 引擎英文原因 → 中文一句。认不出的只写「未知原因」，原文放 title。 */
export function reasonZh(raw: string): { text: string; raw: string } {
  const s = String(raw || '');
  const map: [RegExp, string][] = [
    [/nvofapi64.*(not loaded|missing)|exports missing/i, '找不到光流组件，需要装 NVIDIA 显卡驱动'],
    [/nvOFInit failed/i, '光流初始化失败（窗口太小或尺寸不支持）'],
    [/nvCreateOpticalFlow/i, '光流引擎创建失败'],
    [/bind|register/i, '光流资源注册失败'],
    [/resiz/i, '窗口尺寸变化，正在重建'],
    [/device (lost|removed)/i, '显卡设备丢失'],
    [/reclaim fence/i, '显卡同步异常'],
    [/present rebuild/i, '显示重建失败'],
    [/frame limit/i, '录制达到帧数上限'],
    [/capture.*fail|WGC and DDA/i, '画面采集不可用'],
  ];
  for (const [re, text] of map) if (re.test(s)) return { text, raw: s };
  return { text: s ? '未知原因' : '', raw: s };
}

/** 引擎事件名 → 中文一句。空串 = 不提示（内部事件）。 */
export function eventZh(name: string, detail: string): { text: string; raw: string } {
  const why = reasonZh(detail).text || '原因未知';
  switch (name) {
    case 'degraded':
      return { text: '画面增强暂时停了：' + why, raw: detail };
    case 'deviceLost':
      return { text: '显卡设备重置，正在恢复…', raw: detail };
    case 'watchdog':
      return { text: '画面卡住了，已临时切回原画', raw: detail };
    case 'nvofaLost':
      return { text: '插帧用不了了：' + why, raw: detail };
    default:
      return { text: '', raw: detail };
  }
}

export interface Level {
  key: string;
  label: string;
  hint: string;
}

/** 画面效果：三档只改引擎的判定灵敏度（越高越容易判成切镜/拿不准 → 补帧少、拖影少）。 */
export const EFFECT_LEVELS: { key: string; label: string; hint: string; sensitivity: number }[] = [
  { key: 'smooth', label: '流畅优先', hint: '尽量多补帧，偶尔会有拖影。', sensitivity: 3 },
  { key: 'balance', label: '均衡', hint: '补帧和拖影之间折中，适合大多数游戏。', sensitivity: 5 },
  { key: 'clean', label: '重影更少', hint: '拿不准的画面就不补，拖影更少但没那么顺。', sensitivity: 8 },
];

/** 影调增强（E6）：四档对应引擎的 toneLevel（0 = 关）。对比 S 曲线 + 饱和 + 高光拉伸。 */
export const TONE_LEVELS: { key: string; label: string; hint: string; level: number }[] = [
  { key: 'off', label: '关', hint: '不处理，画面和串流源一致。', level: 0 },
  { key: 'low', label: '轻', hint: '轻微提对比和饱和，画面更有精神。', level: 1 },
  { key: 'mid', label: '中', hint: '对比饱和更明显，高光更亮。', level: 2 },
  { key: 'high', label: '强', hint: '最浓。过头会假/塑料感，不喜欢就退档。', level: 3 },
];

/** 清晰度重建：四档对应引擎的工作分辨率百分比（100 = 关）。 */
export const VSR_LEVELS: { key: string; label: string; hint: string; scale: number }[] = [
  { key: 'off', label: '关', hint: '不处理。', scale: 100 },
  { key: 'low', label: '弱', hint: '边缘略锐。', scale: 85 },
  { key: 'mid', label: '中', hint: '边缘更锐，画面略软。', scale: 70 },
  { key: 'high', label: '强', hint: '最锐，也最软，可能发糊。', scale: 55 },
];

/** 网络缓冲：应用层键 _linkMode 的五个档位。 */
export const BUFFER_MODES: { key: string; label: string; hint: string }[] = [
  { key: 'zero', label: '无', hint: '延迟最低。网络稍有波动就会卡一下。' },
  { key: 'ultra', label: '极小', hint: '延迟很低，能吸收一点抖动。' },
  { key: 'wifi6', label: '小', hint: '适合不错的无线网络。' },
  { key: 'balanced', label: '标准', hint: '延迟高一些，更抗抖动。' },
  { key: 'default', label: '默认', hint: '播放器自己的默认缓冲。' },
];

export const INTERP_MULT_LABELS = ['自动', '2倍', '3倍', '4倍'];

/** 数值 → 命中的档位下标；不等于任何档位返回 -1（三块都不高亮，不假装命中）。 */
export function levelIndex(levels: { sensitivity?: number; scale?: number; level?: number }[], value: number,
                           by: 'sensitivity' | 'scale' | 'level'): number {
  return levels.findIndex((l) => l[by] === value);
}

export function fmt1(v: number): string {
  return (Math.round(v * 10) / 10).toFixed(1);
}

/** 毫秒 → 人读：整数值不带小数。 */
export function fmtMs(v: number): string {
  if (!Number.isFinite(v) || v <= 0) return '0 毫秒';
  return (Math.round(v * 10) / 10).toString().replace(/\.0$/, '') + ' 毫秒';
}

export interface NetSample {
  t: number; // performance.now() 采样时刻
  bytes: number; // bytesReceived（累计）
  recv: number; // packetsReceived（累计）
  lost: number; // packetsLost（累计）
  freeze: number; // freezeCount（累计）
  dropped: number; // framesDropped（累计）
  decoded: number; // framesDecoded（累计）
  decodeTime: number; // totalDecodeTime 秒（累计）
  rttMs: number;
  jitterMs: number;
  fps: number;
  w: number;
  h: number;
}

export interface NetStatsView {
  ok: boolean; // 已有两次采样，差分可信
  kbps: number;
  lossPct: number; // 区间丢包率 %
  rttMs: number;
  jitterMs: number;
  fps: number;
  w: number;
  h: number;
  freezes: number; // 区间新增卡顿次数
  droppedFrames: number; // 区间新增解码丢帧
  decodeMs: number; // 区间平均单帧解码耗时
}

/** 两次 getStats 采样差分 → 码率/丢包/卡顿。样本间隔 <300ms 或计数回绕（新连接）→ ok=false。 */
export function netStatsDelta(prev: NetSample | null, cur: NetSample): NetStatsView {
  const bad: NetStatsView = {
    ok: false, kbps: 0, lossPct: 0, rttMs: cur.rttMs, jitterMs: cur.jitterMs, fps: cur.fps,
    w: cur.w, h: cur.h, freezes: 0, droppedFrames: 0, decodeMs: 0,
  };
  if (!prev) return bad;
  const dt = (cur.t - prev.t) / 1000;
  if (!(dt >= 0.3)) return bad;
  const dBytes = cur.bytes - prev.bytes;
  const dRecv = cur.recv - prev.recv;
  const dLost = cur.lost - prev.lost;
  if (dBytes < 0 || dRecv < 0 || dLost < 0) return bad; // 计数回绕 = 换了连接
  const dDecoded = cur.decoded - prev.decoded;
  const dDecodeTime = cur.decodeTime - prev.decodeTime;
  const pkts = dRecv + dLost;
  return {
    ok: true,
    kbps: Math.round((dBytes * 8) / dt / 1000 * 10) / 10,
    lossPct: pkts > 0 ? Math.round((dLost / pkts) * 1000) / 10 : 0,
    rttMs: cur.rttMs,
    jitterMs: cur.jitterMs,
    fps: cur.fps,
    w: cur.w,
    h: cur.h,
    freezes: Math.max(0, cur.freeze - prev.freeze),
    droppedFrames: Math.max(0, cur.dropped - prev.dropped),
    decodeMs: dDecoded > 0 && dDecodeTime >= 0 ? Math.round((dDecodeTime / dDecoded) * 10000) / 10 : 0,
  };
}

/** 稳定性档位：按节拍抖动（起始值，未在真实内容上校准）。 */
export function stabilityLabel(jitterMs: number): string {
  if (!(jitterMs > 0)) return '--';
  if (jitterMs <= 1.8) return '稳定';
  if (jitterMs <= 4.2) return '轻微波动';
  return '波动明显';
}
