// EnhanceHost 协议层（M4.1）：引擎 stdout JSON 行的类型化视图 + 配置下发。
//
// 引擎 → 应用（附录 A.1/A.2）：
//   ready      能力位（interp/nvofa/crossAdapter/hdr + gpu/driver/apiVersion）
//   telemetry  32 契约键（250ms 一条 = 天然心跳）
//   event      事件（yield/pause/degraded/deviceLost/...）
//   error      错误（fatal 位）
//   selfTestResult 自检结论
// 应用 → 引擎：{"type":"config", ...}（附录 A.3）；未知键引擎侧忽略（向前兼容）。
//
// 全部纯函数/类型，无 IO——CI 可测。健壮性原则：引擎侧键名漂移不得崩应用，
// 校验失败降级为 unknown 消息交给上层日志。
import type { EngineMessage } from './enhance_host.ts';

// ---- 应用 → 引擎 配置（附录 A.3 全 13 键）----
export interface EngineConfig {
  enabled: boolean;
  paused: boolean;
  interp: boolean;
  enhance: boolean; // false = 原画模式：锐化/VSR/影调旁路，插帧不受影响（2026-12-02）
  sharpen: boolean;
  sharpenStrength: number; // 0..2
  sharpenLumaOnly: boolean; // 锐化只作用于亮度（默认 true）
  allowTearing: boolean; // false = 垂直同步开（Present 不带撕裂标志）
  viewport: { x: number; y: number; w: number; h: number } | null;
  excludeRects: { x: number; y: number; w: number; h: number }[];
  dedupSensitivity: number; // 1..10
  uiProtection: number; // 0..1 界面保护
  splitCompare: number; // 0..1 分屏对比
  interpMultiplier: number; // 0=自动 2/3/4 每帧对插帧上限
  vsrScale: number; // 50..95 VSR 重建实验；100=关
  toneLevel: number; // 影调增强（E6 实验）：0=关 1..3=轻/中/强
  hdrOutput: boolean; // HDR 输出（HDR-M1）：显示器 HDR 模式才生效；默认关
  recordFrames: boolean;
  recordPath: string;
  frameLog: boolean;
  gpuTiming: boolean; // 驱动崩溃实验键（false = 不每帧新建 GPU 时间戳查询）
}

export const DEFAULT_CONFIG: EngineConfig = {
  enabled: true,
  paused: false,
  interp: true,
  enhance: true,
  sharpen: true,
  sharpenStrength: 0.5,
  sharpenLumaOnly: true,
  allowTearing: false, // 垂直同步默认开：两种模式实测上屏延迟一样，没有理由默认允许撕裂
  viewport: null,
  excludeRects: [],
  dedupSensitivity: 5,
  uiProtection: 0.75,
  splitCompare: 0.0,
  interpMultiplier: 0,
  vsrScale: 100,
  toneLevel: 0,
  hdrOutput: false,
  recordFrames: false,
  recordPath: '',
  frameLog: false,
  gpuTiming: true,
};

export function clamp(v: number, lo: number, hi: number): number {
  return Math.min(hi, Math.max(lo, v));
}

/** 深拷默认 + 白名单合并（未知键忽略；数值钳位在引擎侧也做，双保险）。 */
export function mergeConfig(base: EngineConfig, patch: Partial<EngineConfig>): EngineConfig {
  const out: EngineConfig = { ...base };
  if (typeof patch.enabled === 'boolean') out.enabled = patch.enabled;
  if (typeof patch.paused === 'boolean') out.paused = patch.paused;
  if (typeof patch.interp === 'boolean') out.interp = patch.interp;
  if (typeof patch.enhance === 'boolean') out.enhance = patch.enhance;
  if (typeof patch.sharpen === 'boolean') out.sharpen = patch.sharpen;
  if (typeof patch.sharpenStrength === 'number' && Number.isFinite(patch.sharpenStrength)) {
    out.sharpenStrength = clamp(patch.sharpenStrength, 0, 2);
  }
  if (typeof patch.allowTearing === 'boolean') out.allowTearing = patch.allowTearing;
  if (typeof patch.sharpenLumaOnly === 'boolean') out.sharpenLumaOnly = patch.sharpenLumaOnly;
  if (patch.viewport && typeof patch.viewport === 'object') {
    const v = patch.viewport;
    out.viewport = {
      x: Number(v.x) | 0,
      y: Number(v.y) | 0,
      w: clamp(Number(v.w) | 0, 1, 16384),
      h: clamp(Number(v.h) | 0, 1, 16384),
    };
  }
  if (Array.isArray(patch.excludeRects)) {
    out.excludeRects = patch.excludeRects.slice(0, 16).map((r) => ({
      x: Number(r.x) | 0,
      y: Number(r.y) | 0,
      w: clamp(Number(r.w) | 0, 0, 16384),
      h: clamp(Number(r.h) | 0, 0, 16384),
    }));
  }
  if (typeof patch.dedupSensitivity === 'number' && Number.isFinite(patch.dedupSensitivity)) {
    out.dedupSensitivity = clamp(Math.round(patch.dedupSensitivity), 1, 10);
  }
  if (typeof patch.uiProtection === 'number' && Number.isFinite(patch.uiProtection)) {
    out.uiProtection = clamp(patch.uiProtection, 0, 1);
  }
  if (typeof patch.splitCompare === 'number' && Number.isFinite(patch.splitCompare)) {
    out.splitCompare = clamp(patch.splitCompare, 0, 1);
  }
  if (typeof patch.interpMultiplier === 'number' && Number.isFinite(patch.interpMultiplier)) {
    out.interpMultiplier = clamp(Math.round(patch.interpMultiplier), 0, 4);
  }
  if (typeof patch.vsrScale === 'number' && Number.isFinite(patch.vsrScale)) {
    out.vsrScale = clamp(Math.round(patch.vsrScale), 50, 100);
  }
  if (typeof patch.toneLevel === 'number' && Number.isFinite(patch.toneLevel)) {
    out.toneLevel = clamp(Math.round(patch.toneLevel), 0, 3);
  }
  if (typeof patch.hdrOutput === 'boolean') out.hdrOutput = patch.hdrOutput;
  if (typeof patch.recordFrames === 'boolean') out.recordFrames = patch.recordFrames;
  if (typeof patch.recordPath === 'string') out.recordPath = patch.recordPath;
  if (typeof patch.frameLog === 'boolean') out.frameLog = patch.frameLog;
  if (typeof patch.gpuTiming === 'boolean') out.gpuTiming = patch.gpuTiming;
  return out;
}

/** 引擎 config 消息体（type=config + 键平铺）。 */
export function configMessage(cfg: EngineConfig): EngineMessage {
  return { type: 'config', ...cfg };
}

// ---- 引擎 → 应用 类型化视图 ----

export interface ReadyInfo {
  interp: boolean;
  nvofa: boolean;
  crossAdapter: boolean;
  hdr: boolean;
  gpu: string;
  driver: string;
  apiVersion: string;
  vsr: number; // 驱动 RTX 超分设置：-1 未知 0 关 1..4 档 5 自动（注册表只读）
  vsrHdr: number; // 驱动 RTX 视频 HDR：同口径
}

export interface Telemetry {
  srcFps: number;
  outFps: number;
  outFps1Low: number;
  L_ms: number;
  addedLatencyMs: number;
  dupCount: number;
  cutCount: number;
  lowConfCount: number;
  stallCount: number;
  captureSkip: number;
  flowGpuMs: number;
  synthGpuMs: number;
  missedVblanks: number;
  watchdogHides: number;
  blackHides: number;
  yieldCount: number;
  refreshHz: number;
  mode: string;
  degradeStage: number;
  [key: string]: unknown; // 其余契约键透传（32 键全量由引擎契约测试把关）
}

export function asReady(msg: EngineMessage): ReadyInfo | null {
  // 引擎/附录 A.2 实际形态：能力位在嵌套 caps 对象里（审阅 P0：顶层读恒 false
  // → 抽屉被反向灌"插帧关"）
  if (msg.type !== 'ready') return null;
  const caps = (msg.caps ?? {}) as Record<string, unknown>;
  const b = (v: unknown): boolean => v === true;
  return {
    interp: b(caps.interp),
    nvofa: b(caps.nvofa),
    crossAdapter: b(caps.crossAdapter),
    hdr: b(caps.hdr),
    gpu: typeof msg.gpu === 'string' ? msg.gpu : '',
    driver: typeof msg.driver === 'string' ? msg.driver : '',
    apiVersion: typeof msg.apiVersion === 'string' ? msg.apiVersion : '',
    vsr: typeof caps.vsr === 'number' ? caps.vsr : -1,
    vsrHdr: typeof caps.vsrHdr === 'number' ? caps.vsrHdr : -1,
  };
}

export function asTelemetry(msg: EngineMessage): Telemetry | null {
  if (msg.type !== 'telemetry') return null;
  const num = (v: unknown): number => (typeof v === 'number' && Number.isFinite(v) ? v : 0);
  const str = (v: unknown): string => (typeof v === 'string' ? v : ''); // 缺省空串（伪装合法值，P3）
  // 透传在前、归一化在后：非法数值/键型降级必须覆盖原始值（不能被 spread 反超）
  return {
    ...msg,
    srcFps: num(msg.srcFps),
    outFps: num(msg.outFps),
    outFps1Low: num(msg.outFps1Low),
    L_ms: num(msg.L_ms),
    addedLatencyMs: num(msg.addedLatencyMs),
    dupCount: num(msg.dupCount),
    cutCount: num(msg.cutCount),
    lowConfCount: num(msg.lowConfCount),
    stallCount: num(msg.stallCount),
    captureSkip: num(msg.captureSkip),
    flowGpuMs: num(msg.flowGpuMs),
    synthGpuMs: num(msg.synthGpuMs),
    missedVblanks: num(msg.missedVblanks),
    watchdogHides: num(msg.watchdogHides),
    blackHides: num(msg.blackHides),
    yieldCount: num(msg.yieldCount),
    refreshHz: num(msg.refreshHz),
    mode: str(msg.mode),
    degradeStage: num(msg.degradeStage),
  };
}

/** 自检结论视图（A.4"自检结论"的数据源；M4 审阅 P2 清单缺口）。 */
export interface SelfTestInfo {
  hw: boolean;
  ok: boolean;
  checks: { name: string; ok: boolean; detail: string }[];
}

export function asSelfTest(msg: EngineMessage): SelfTestInfo | null {
  if (msg.type !== 'selfTestResult') return null;
  const checks = Array.isArray(msg.checks)
    ? (msg.checks as Record<string, unknown>[]).map((c) => ({
        name: typeof c.name === 'string' ? c.name : '',
        ok: c.ok === true,
        detail: typeof c.detail === 'string' ? c.detail : '',
      }))
    : [];
  return { hw: msg.hw === true, ok: msg.ok === true, checks };
}

export interface ErrorInfo {
  msg: string;
  fatal: boolean;
}

export function asError(msg: EngineMessage): ErrorInfo | null {
  // 引擎发 "message"（config.h errorMessage；审阅 P1：读 msg 恒空串）
  if (msg.type !== 'error') return null;
  return { msg: typeof msg.message === 'string' ? msg.message : '', fatal: msg.fatal === true };
}
