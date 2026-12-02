// 引擎会话组装（M4.5-c）：EnhanceHost（引擎进程）+ CDP 会话（应用页面）接线。
//
//   ┌─ 引擎子进程（EnhanceHost spawn + 心跳监督）
//   │     stdout → telemetry 4Hz 节流 → 界面面板（window.__xsTelemetry；返回值兼作串流门控的轮询依据）
//   │     stdin  ← config 一行 JSON（合并自：面板 patch + 偏好）
//   └─ CDP 会话（Runtime.evaluate 注入界面 + Runtime.addBinding 回传）
//
// 偏好持久化：localStorage（键 xs-enhance-prefs）——引擎键、音频延迟、链路档位、界面显隐；
// attach / 重注入后由 syncFromPrefs 统一回灌。
// 断线重连：CDP 会话断开（页面导航/崩溃）→ 2s 退避重试 attach+注入（幂等脚本）；
// 持续连不上超过 giveUpAfterMs（应用已关闭）→ onGone，由启动器退出。
//
// 2026-11-29 修（都在用户真机上复现过）：
//   - 串流门控只听 Page.frameNavigated（整页跳转）。应用是单页应用，切到串流页不发这个事件
//     → 整局停在待机、引擎一直暂停、插帧从没生效。现在三路：frameNavigated +
//     navigatedWithinDocument + 遥测返回值轮询（4Hz，零额外往返）。
//   - 推给界面的遥测没带 enabled → 状态灯永远「已关闭」。
//   - 镂空矩形每 60ms 无条件上报，每次都触发一轮回灌 + 一行引擎配置。现在界面只在变化时
//     上报，这里只有引擎键真的变了才回灌面板。
//   - 码率采样对 Promise 做了 JSON.stringify，拿到的永远是空对象（现由 net_stats.ts 负责）。
import { CdpSession, findPageTarget, isInternalPageUrl, type CdpTarget } from './cdp_client.ts';
import {
  DEFAULT_CONFIG,
  configMessage,
  mergeConfig,
  asTelemetry,
  asReady,
  type EngineConfig,
} from './enhance_protocol.ts';
import { drawerScript } from './drawer_script.ts';
import { DEFAULT_LINK, linkLatencyScript, normalizeLink, type LinkLatencyConfig } from './link_latency.ts';
import { screenRecorderScript } from './screen_recorder.ts';
import { netStatsScript } from './net_stats.ts';
import { isStreamUrl } from './ui_logic.ts';
import type { EnhanceHost, EngineMessage } from './enhance_host.ts';

// 端口属主被别的进程确定性持有（cdp_guard 校验 mismatch）：重试无意义的快速放弃通道
class PortOwnerChangedError extends Error {}

export interface EngineSessionOptions {
  cdpPort: number; // 应用 --remote-debugging-port
  urlHint?: string; // page target 过滤（如 'xbox.com'）
  verifyPort?: (port: number) => Promise<{ ok: boolean; fatal: boolean }>; // 注入前端口属主校验
  // 缺省跳过（假 CDP 测试没有真实进程属主）。fatal=true = 端口被别的进程确定性持有，
  // 立即放弃；fatal=false = 暂时不可判定/没人监听，按"连不上"重试。
  onSessionLost?: () => void; // CDP 会话断开、即将重连：调用方可作废属主校验缓存（端口可能已易主）
  onLog?: (line: string) => void;
  onReady?: (ready: { interp: boolean; gpu: string }) => void;
  onGone?: (reason: string) => void; // 应用持续连不上（已关闭）——调用方据此退出
  onReattach?: () => void; // 应用关了又开、同一个会话重新贴上：窗口句柄变了，调用方该换引擎目标
  prefsKey?: string; // localStorage 偏好键，默认 xs-enhance-prefs
  streamAlways?: boolean; // 调试：不在串流页也启用增强（验证覆盖层/镂空用）
  giveUpAfterMs?: number; // 连不上调试端口多久后放弃，默认 180000
  onUpdateAction?: (msg: { action: string; tag?: string; enabled?: boolean }) => void; // 抽屉里的更新按钮
  updateSnapshot?: () => unknown | null; // attach 后把当前更新状态推给抽屉
}

// 引擎配置里会随面板操作变化的标量键（excludeRects 镂空不算：它变了不用回灌面板）
const ENGINE_SCALARS = [
  'enabled', 'paused', 'interp', 'enhance', 'sharpen', 'sharpenStrength', 'sharpenLumaOnly', 'allowTearing',
  'dedupSensitivity', 'uiProtection', 'splitCompare', 'interpMultiplier', 'vsrScale', 'aiInterp',
  'toneLevel', 'hdrOutput', 'recordFrames', 'recordPath', 'frameLog', 'gpuTiming',
] as const;
// 随改动落 localStorage 的引擎键
const PREF_ENGINE_KEYS = [
  'interp', 'enhance', 'sharpen', 'sharpenStrength', 'dedupSensitivity', 'uiProtection',
  'splitCompare', 'interpMultiplier', 'vsrScale', 'allowTearing', 'aiInterp', 'toneLevel',
  'hdrOutput',
] as const;

interface ReadyState {
  ever: boolean; // 收到过 ready
  interp: boolean; // 最近一次 ready 的 caps.interp
  nvofa: boolean;
  gpu: string;
  driver: string;
  reason: string;
}

export class EngineSession {
  private cdp: CdpSession | null = null;
  private attachTimer: ReturnType<typeof setTimeout> | null = null;
  private stopped = false;
  private config: EngineConfig = { ...DEFAULT_CONFIG };
  private lastTelemetryPush = 0;
  private readonly opts: EngineSessionOptions;
  private readonly log: (line: string) => void;

  private readonly host: EnhanceHost;

  constructor(host: EnhanceHost, opts: EngineSessionOptions) {
    this.host = host;
    this.opts = opts;
    this.log = opts.onLog ?? (() => {});
    this.giveUpAfterMs = opts.giveUpAfterMs ?? 180000;
  }

  /** 启动：host.start() 由调用侧先行；本方法开始 CDP attach 循环。 */
  startAttachLoop(): void {
    this.stopped = false;
    void this.attachWithRetry();
  }

  stop(): void {
    this.stopped = true;
    if (this.attachTimer) clearTimeout(this.attachTimer);
    this.attachTimer = null;
    if (this.netPollTimer) clearInterval(this.netPollTimer); // 不清则 node 进程不退出
    this.netPollTimer = null;
    const cdp = this.cdp;
    this.cdp = null;
    if (cdp) {
      // 新文档脚本随 target 走：摘掉，避免之后还有别的调试会话继承我们的钩子
      if (this.newDocScriptId) {
        void cdp.call('Page.removeScriptToEvaluateOnNewDocument', { identifier: this.newDocScriptId }).catch(() => {});
      }
      cdp.close();
    }
  }

  /** 面板/外部入口：合并配置并下发引擎（引擎键变了才回灌面板真值）。 */
  applyConfig(patch: Record<string, unknown>): void {
    // '_auto_'：面板无文件系统访问——Host 生成 cwd 绝对路径（审阅 P2）
    if (patch.recordPath === '_auto_') {
      patch = { ...patch, recordPath: 'XS_RECORD_' + Date.now() + '.xsr' };
    }
    const has = (k: string): boolean => Object.prototype.hasOwnProperty.call(patch, k);
    // 界面显隐偏好（应用层键，不下发引擎）
    if (has('_uiPref')) {
      const p = (patch._uiPref ?? {}) as Record<string, unknown>;
      const pref: Record<string, unknown> = {};
      if ('monitor' in p) pref.uiMonitor = !!p.monitor;
      if ('detail' in p) pref.uiDetail = !!p.detail;
      if ('advanced' in p) pref.uiAdvanced = !!p.advanced;
      if (Object.keys(pref).length) this.savePrefs(pref);
    }
    const audioMs = patch._audioDelayMs;
    const dpr = patch._dpr;
    const drawerRects = patch._drawerRects;
    // 链路降延迟键拦截（应用层键，不下发引擎；换档即重注入脚本，幂等）
    let linkChanged = false;
    const linkPatch: Partial<LinkLatencyConfig> = {};
    if ('_linkMode' in patch) {
      linkPatch.mode = patch._linkMode as LinkLatencyConfig['mode'];
      linkChanged = true;
    }
    if ('_linkAvUnbind' in patch) {
      linkPatch.avUnbind = patch._linkAvUnbind === true;
      linkChanged = true;
    }
    if ('_linkTurbo' in patch) {
      linkPatch.turboGamepad = patch._linkTurbo === true;
      linkChanged = true;
    }
    if (linkChanged) {
      this.linkCfg = normalizeLink({ ...this.linkCfg, ...linkPatch });
      this.savePrefs({
        linkMode: this.linkCfg.mode,
        linkAvUnbind: this.linkCfg.avUnbind,
        linkTurbo: this.linkCfg.turboGamepad,
      });
      this.pushLinkState();
    }
    if (typeof patch.paused === 'boolean') {
      // paused 单一来源（E1/A1）：面板来的 paused 是"用户意图"，与流门控正交——
      // 生效值 = 用户暂停 ∨ 不在串流页。门控切换不覆盖用户意图。
      this.userPaused_ = patch.paused;
    }
    const before = this.config;
    this.config = mergeConfig(this.config, patch as Partial<EngineConfig>);
    if (typeof dpr === 'number' && dpr > 0 && Array.isArray(drawerRects)) {
      // CSS px → 物理像素（引擎覆盖层是物理像素坐标；A.3 excludeRects 语义）
      this.config.excludeRects = (drawerRects as { x: number; y: number; w: number; h: number }[]).map((r) => ({
        x: Math.round(r.x * dpr),
        y: Math.round(r.y * dpr),
        w: Math.max(0, Math.round(r.w * dpr)),
        h: Math.max(0, Math.round(r.h * dpr)),
      }));
    }
    // 生效 paused 下发（合并用户意图与流门控）
    this.config.paused = this.userPaused_ || !this.streamActive_;
    const engineChanged =
      ENGINE_SCALARS.some((k) => this.config[k] !== before[k]) ||
      JSON.stringify(this.config.viewport) !== JSON.stringify(before.viewport);
    this.host.sendConfig(configMessage(this.config) as unknown as Record<string, unknown>);
    if (engineChanged) {
      void this.cdp
        ?.evaluate(
          `window.__xsSetConfig && window.__xsSetConfig(${JSON.stringify({
            interp: this.config.interp,
            enhance: this.config.enhance,
            sharpen: this.config.sharpen,
            sharpenStrength: this.config.sharpenStrength,
            dedupSensitivity: this.config.dedupSensitivity,
            uiProtection: this.config.uiProtection,
            splitCompare: this.config.splitCompare,
            interpMultiplier: this.config.interpMultiplier,
            vsrScale: this.config.vsrScale,
            allowTearing: this.config.allowTearing,
            recordFrames: this.config.recordFrames,
            aiInterp: this.config.aiInterp,
            toneLevel: this.config.toneLevel,
            hdrOutput: this.config.hdrOutput,
          })})`,
        )
        .catch(() => {});
      // 引擎键偏好持久化（A1）：白名单键随改动落 localStorage，attach 时回灌
      const prefPatch: Record<string, unknown> = {};
      for (const k of PREF_ENGINE_KEYS) if (has(k)) prefPatch[k] = this.config[k];
      if (Object.keys(prefPatch).length) this.savePrefs(prefPatch);
    }
    if (typeof audioMs === 'number') {
      this.savePrefs({ audioDelayMs: audioMs });
    }
  }

  currentConfig(): EngineConfig {
    return { ...this.config };
  }

  /** 当前是否判定为串流页（门控态；测试与诊断用）。 */
  streamActive(): boolean {
    return this.streamActive_;
  }

  private async attachWithRetry(): Promise<void> {
    const since = Date.now();
    while (!this.stopped) {
      try {
        await this.attachOnce();
        return; // attach 成功 → 会话内长驻；断线由 close 回调重启循环
      } catch (e) {
        if (this.stopped) return;
        if (e instanceof PortOwnerChangedError) {
          // 调试端口被别的进程持有：确定性失败，重试只会撞同一个错——立即交给
          // 调用方（启动器据此以独立退出码退出；红线：绝不注入外部调试服务）
          this.log('cdp port owner check failed — giving up immediately');
          this.opts.onGone?.('cdp port owner changed');
          return;
        }
        this.log('cdp attach failed, retry in 2s');
        // 应用关了（或没带调试端口在跑）：持续连不上就别永远空转——交给启动器退出。
        // 首次启动等久一点（应用冷启动慢）；贴上过之后又连不上 = 应用被关了，
        // 只留 3 秒容忍端口抖动，然后退出（用户要求：关掉应用启动器立马退出）
        const limit = this.attachedBefore_ ? Math.min(this.giveUpAfterMs, 3000) : this.giveUpAfterMs;
        if (Date.now() - since > limit) {
          this.log(`app unreachable for ${Math.round(limit / 1000)}s, giving up`);
          this.opts.onGone?.('app unreachable');
          return;
        }
        await new Promise((r) => (this.attachTimer = setTimeout(r, 2000)));
      }
    }
  }

  private async attachOnce(): Promise<void> {
    // 属主校验先行（注入前的硬门）：端口上应答的必须是目标应用的调试服务
    if (this.opts.verifyPort) {
      const v = await this.opts.verifyPort(this.opts.cdpPort);
      if (!v.ok) {
        if (v.fatal) throw new PortOwnerChangedError('cdp port owner mismatch');
        // no-listener / indeterminate：按普通"连不上"走重试
        throw new Error('cdp port owner check failed (will retry)');
      }
    }
    const target: CdpTarget = await findPageTarget(this.opts.cdpPort, this.opts.urlHint ?? '');
    this.log(`cdp target: ${this.urlHost(target.url)}`);
    const cdp = new CdpSession({
      onEvent: (method, params) => this.onCdpEvent(method, params),
      onLog: (line) => this.log(line),
    });
    await cdp.connect(target.webSocketDebuggerUrl);
    if (this.stopped) {
      cdp.close(); // attach 期间 stop()：即刻收尾（审阅 P2 泄漏路径）
      return;
    }
    // 页面身份门（注入前最后一道防线）：属主校验被竞态绕过时，至少不把 JS 注进
    // devtools/chrome 内部上下文。放在 this.cdp 赋值与任何 CDP 副作用之前
    // （Runtime.evaluate 无需先 enable）；探不到 href 视为不确定 → 重试，
    // 不能吞——吞了这道门在竞态下形同虚设。
    const href = await cdp.evaluate<string>('location.href').catch(() => null);
    if (typeof href !== 'string' || isInternalPageUrl(href)) {
      cdp.close(); // 套用上面的泄漏防护样板；此时 onClosedByPeer 未接线，不会误触重连
      throw new Error('page identity check failed: ' + JSON.stringify(href));
    }
    this.cdp = cdp;
    await cdp.call('Runtime.enable');
    void cdp.evaluate("window.addEventListener('beforeunload', function(){})").catch(() => {});
    await cdp.call('Page.enable'); // 流门控靠 Page.frameNavigated / navigatedWithinDocument
    await cdp.call('Runtime.addBinding', { name: '__xsHost' });
    await cdp.call('Runtime.addBinding', { name: '__xsUpdate' });
    // 网络统计钩子必须早于播放器建连：当前文档装一次，之后的每个新文档在页面脚本之前先装
    const nd = (await cdp
      .call('Page.addScriptToEvaluateOnNewDocument', { source: netStatsScript() })
      .catch(() => null)) as { identifier?: unknown } | null;
    this.newDocScriptId = typeof nd?.identifier === 'string' ? nd.identifier : null;
    await cdp.evaluate(netStatsScript()).catch(() => {});
    await cdp.evaluate(this.injectSource());
    this.log('ui injected');
    this.pushUpdate(this.opts.updateSnapshot ? this.opts.updateSnapshot() : null);
    cdp.onClosedByPeer = () => {
      this.cdp = null;
      if (this.netPollTimer) clearInterval(this.netPollTimer);
      this.netPollTimer = null;
      if (!this.stopped) {
        // 页面没了：先让引擎让路。不动会话配置（重连后由门控重新算生效值）
        this.host.sendConfig(
          configMessage({ ...this.config, paused: true }) as unknown as Record<string, unknown>,
        );
        this.log('cdp session lost, re-attaching');
        // 重连首轮重新做属主校验：断线期间端口可能已易主（终审 P2，
        // 不作废的话 TTL 缓存会让断线后 30s 内的重连跳过校验）
        this.opts.onSessionLost?.();
        this.startAttachLoop();
      }
    };
    // 流门控初始态：attach 时页面可能已经在串流页，导航事件不会再来
    const loc = await cdp.evaluate<string>('location.href').catch(() => '');
    this.updateStreamGate(typeof loc === 'string' ? loc : '');
    this.pushStreamConfig(); // 重连后会话里的 paused 可能是断线时下发的让路值：按门控重算
    await this.syncFromPrefs(cdp);
    this.startNetPoll();
    this.pushReady();
    this.pushEvent();
    const reattached = this.attachedBefore_;
    this.attachedBefore_ = true;
    if (reattached) this.opts.onReattach?.();
  }

  private attachedBefore_ = false;

  private reinjecting = false;
  private streamActive_ = false; // 流激活门控（增强只对流，用户定案）
  private userPaused_ = false; // 用户显式暂停——与门控分开，单一来源
  private netStats_: Record<string, unknown> | null = null;
  private netPollTimer: ReturnType<typeof setInterval> | null = null;
  private newDocScriptId: string | null = null;
  private linkCfg: LinkLatencyConfig = { ...DEFAULT_LINK }; // 串流链路降延迟（A1-①，页面侧钩子）
  private ready: ReadyState = { ever: false, interp: true, nvofa: false, gpu: '', driver: '', reason: '' };
  private lastEvent: { name: string; detail: string; at: number } | null = null;
  private readonly giveUpAfterMs: number;

  private async reinject(): Promise<void> {
    if (this.stopped || !this.cdp || this.reinjecting) return;
    this.reinjecting = true;
    try {
      await this.cdp.evaluate(this.injectSource());
      this.log('ui re-injected (navigation)');
      // 导航后页面钩子全部蒸发（新 context）：链路/录屏/网络统计三个幂等脚本补注入，
      // 回灌偏好与引擎能力位——否则换游戏后 F9 无反应、状态停在「正在启动」
      await this.cdp.evaluate(netStatsScript()).catch(() => {});
      await this.syncFromPrefs(this.cdp);
      void this.cdp.evaluate(screenRecorderScript()).catch(() => {});
      this.pushLinkState();
      this.pushGate();
      this.pushReady();
      this.pushEvent();
      this.startNetPoll();
    } catch {
      /* 导航竞态：下一轮 context 事件再试 */
    } finally {
      this.reinjecting = false;
    }
  }

  private injectSource(): string {
    return drawerScript();
  }

  private onCdpEvent(method: string, params: Record<string, unknown>): void {
    // 整页导航（xCloud 换游戏）= executionContextsCleared + 新 context；WS 不断、
    // onClosedByPeer 不触发——靠 context 事件幂等重注入（审阅 P1 实测死穴）
    if (method === 'Runtime.executionContextCreated') {
      void this.reinject();
      return;
    }
    // 流激活门控（用户定案：增强只对流）。单页应用内切页不发 frameNavigated，
    // 只发 navigatedWithinDocument——两个都听（第三路是遥测返回值轮询）
    if (method === 'Page.frameNavigated' || method === 'Page.navigatedWithinDocument') {
      const frame = params.frame as { url?: string; parentId?: string } | undefined;
      if (!frame || frame.parentId) return; // 只看主 frame
      this.updateStreamGate(frame.url ?? '');
      return;
    }
    if (method !== 'Runtime.bindingCalled') return;
    if (params.name === '__xsUpdate') {
      try {
        const msg = JSON.parse(String(params.payload)) as { action?: unknown; tag?: unknown; enabled?: unknown };
        if (typeof msg.action === 'string' && msg.action) {
          this.opts.onUpdateAction?.({
            action: msg.action,
            tag: typeof msg.tag === 'string' ? msg.tag : undefined,
            enabled: typeof msg.enabled === 'boolean' ? msg.enabled : undefined,
          });
        }
      } catch {
        this.log('bad update binding payload');
      }
      return;
    }
    if (params.name !== '__xsHost') return;
    try {
      const patch = JSON.parse(String(params.payload)) as Record<string, unknown>;
      // 录制状态回传（recorder → 面板按钮态；应用层键不下发引擎）
      if ('_recState' in patch) {
        void this.cdp
          ?.evaluate(`window.__xsSetRec && window.__xsSetRec(${JSON.stringify(patch._recState)})`)
          .catch(() => {});
        return;
      }
      this.applyConfig(patch);
    } catch {
      this.log('bad binding payload');
    }
  }

  private gateMiss_ = 0; // 遥测轮询连续回报「不在串流页」的次数（遥测轮询那一路的门控）

  private urlHost(u: string): string {
    try { return new URL(u).host || 'unknown'; } catch { return 'unknown'; }
  }

  /** 流门控单一入口（attach 初始检查、两种导航事件、遥测轮询共用）。 */
  private updateStreamGate(url: string): void {
    const isStream = !!this.opts.streamAlways || isStreamUrl(url);
    if (isStream === this.streamActive_) return;
    this.streamActive_ = isStream;
    this.log(`stream gate: ${isStream ? 'active' : 'standby'} (${this.urlHost(url)})`);
    this.pushStreamConfig();
  }

  /** 生效 paused = 用户暂停 ∨ 不在串流页；下发引擎并同步面板的门控态。 */
  private pushStreamConfig(): void {
    this.config.paused = this.userPaused_ || !this.streamActive_;
    this.host.sendConfig(configMessage(this.config) as unknown as Record<string, unknown>);
    this.pushGate();
  }

  /** 更新服务快照 → 抽屉的更新行（不联网；只在有 CDP 会话时推）。 */
  pushUpdate(snapshot: unknown | null): void {
    if (!this.cdp) return;
    void this.cdp
      .evaluate(`window.__xsSetUpdate && window.__xsSetUpdate(${JSON.stringify(snapshot ?? null)})`)
      .catch(() => {});
  }

  private pushGate(): void {
    void this.cdp
      ?.evaluate(`window.__xsSetGate && window.__xsSetGate(${this.streamActive_})`)
      .catch(() => {});
  }

  /** 链路降延迟状态回灌面板（配置真值 + 手柄探测结果 armed；换档后调用）。 */
  private pushLinkState(): void {
    void this.cdp
      ?.evaluate(linkLatencyScript(this.linkCfg))
      .then((r) => {
        let armed: boolean | null = null;
        try {
          const v = typeof r === 'string' ? JSON.parse(r) : null;
          armed = v && typeof v.armed === 'boolean' ? v.armed : null;
        } catch {
          /* 解析失败不回灌 armed */
        }
        void this.cdp
          ?.evaluate(`window.__xsSetLink && window.__xsSetLink(${JSON.stringify({
            mode: this.linkCfg.mode,
            avUnbind: this.linkCfg.avUnbind,
            turboGamepad: this.linkCfg.turboGamepad,
            ...(armed === null ? {} : { armed }),
          })})`)
          .catch(() => {});
      })
      .catch(() => {});
  }

  private pushReady(): void {
    if (!this.ready.ever) return;
    void this.cdp
      ?.evaluate(
        `window.__xsSetReady && window.__xsSetReady(${JSON.stringify({
          interp: this.ready.interp,
          nvofa: this.ready.nvofa,
          gpu: this.ready.gpu,
          driver: this.ready.driver,
          reason: this.ready.reason,
        })})`,
      )
      .catch(() => {});
  }

  private pushEvent(): void {
    void this.cdp
      ?.evaluate(`window.__xsSetEvent && window.__xsSetEvent(${JSON.stringify(this.lastEvent)})`)
      .catch(() => {});
  }

  /** 码率/丢包采样（1s）：__xsNetStats 返回 Promise<对象|null>，evaluate 带 awaitPromise 直接拿对象。 */
  private startNetPoll(): void {
    if (this.netPollTimer) clearInterval(this.netPollTimer);
    this.netStats_ = null;
    this.netPollTimer = setInterval(() => {
      void this.cdp
        ?.evaluate('window.__xsNetStats ? window.__xsNetStats() : null')
        .then((r) => {
          if (r && typeof r === 'object') this.netStats_ = r as Record<string, unknown>;
          else this.netStats_ = null;
        })
        .catch(() => {});
    }, 1000);
  }

  /** EnhanceHost.onMessage 转发进来：遥测节流推面板。 */
  onEngineMessage(msg: EngineMessage): void {
    const ready = asReady(msg);
    if (ready) {
      this.log(`engine ready: interp=${ready.interp} gpu=${ready.gpu}`);
      this.opts.onReady?.({ interp: ready.interp, gpu: ready.gpu });
      this.ready = {
        ever: true,
        interp: ready.interp,
        nvofa: ready.nvofa,
        gpu: ready.gpu,
        driver: ready.driver,
        reason: typeof msg.reason === 'string' ? msg.reason : '',
      };
      if (ready.interp) this.lastEvent = null; // 链路恢复：撤销降级提示
      this.pushReady();
      this.pushEvent();
      return;
    }
    if (msg.type === 'event') {
      this.lastEvent = {
        name: String(msg.name ?? ''),
        detail: String(msg.detail ?? ''),
        at: Date.now(),
      };
      this.pushEvent();
      return;
    }
    const t = asTelemetry(msg);
    if (!t) return;
    const cdp = this.cdp;
    if (!cdp) return;
    const now = Date.now();
    if (now - this.lastTelemetryPush < 250) return; // 4Hz 节流
    this.lastTelemetryPush = now;
    const raw = msg as Record<string, unknown>;
    // 全量实测键透传：监控与状态灯的数据源。enabled/能力位/门控态必须带——
    // 此前没带 enabled，面板的「是否关闭」判断永远为真
    void cdp
      .evaluate(
        `window.__xsTelemetry ? window.__xsTelemetry(${JSON.stringify({
          enabled: this.config.enabled,
          interp: this.config.interp,
          paused: this.config.paused,
          streaming: this.streamActive_,
          capReady: this.ready.ever,
          capInterp: this.ready.interp,
          reason: this.ready.reason,
          outFps: t.outFps,
          srcFps: t.srcFps,
          interpFps: raw.interpFps ?? 0,
          outFps1Low: t.outFps1Low,
          addedLatencyMs: t.addedLatencyMs,
          displayLatencyMs: raw.displayLatencyMs ?? 0,
          captureMs: raw.captureMs ?? 0,
          L_ms: t.L_ms,
          dupCount: t.dupCount,
          cutCount: t.cutCount,
          lowConfCount: t.lowConfCount,
          // 2026-11-30 真机监控发现的漏配：AI/HDR/split 的新键没进投影，界面标签永远拿不到值
          aiState: raw.aiState ?? 0,
          aiTicks: raw.aiTicks ?? 0,
          aiLost: raw.aiLost ?? 0,
          aiSaturated: raw.aiSaturated ?? 0,
          aiTimeouts: raw.aiTimeouts ?? 0,
          aiRestarts: raw.aiRestarts ?? 0,
          aiRtMs: raw.aiRtMs ?? 0,
          aiInferMs: raw.aiInferMs ?? 0,
          hdrState: raw.hdrState ?? 0,
          splitTicks: raw.splitTicks ?? 0,
          splitLateTicks: raw.splitLateTicks ?? 0,
          // 真实帧率拆解（2026-11-29）：上屏拍数、重复帧、没补帧的原因（累计拍数）
          presentFps: raw.presentFps ?? 0,
          repeatFps: raw.repeatFps ?? 0,
          stampWaits: raw.stampWaits ?? 0,
          holdTicks: raw.holdTicks ?? 0,
          passTicks: raw.passTicks ?? 0,
          noComposeTicks: raw.noComposeTicks ?? 0,
          capTicks: raw.capTicks ?? 0,
          extrapTicks: raw.extrapTicks ?? 0,
          flowGpuMs: t.flowGpuMs,
          synthGpuMs: t.synthGpuMs,
          rcasGpuMs: raw.rcasGpuMs ?? 0,
          wakeJitterMs: raw.wakeJitterMs ?? 0,
          missedVblanks: t.missedVblanks,
          refreshHz: t.refreshHz,
          mode: t.mode,
          net: this.netStats_,
        })}) : null`,
      )
      .then((r) => {
        // 第三路门控：面板按当前地址回报是否串流页（导航事件漏掉时的兜底，4Hz）
        if (r && typeof r === 'object' && typeof (r as { streaming?: unknown }).streaming === 'boolean') {
          // 离开串流页要连续两次（0.5 秒）都这么说才算：单次回报会让覆盖层白白隐掉一下再回来
          // （2026-11-29 真机：窗口最大化后出现过 1.5 秒的「待机 → 放行」）。回到串流页则立刻放行。
          const streaming = (r as { streaming: boolean }).streaming;
          this.gateMiss_ = streaming ? 0 : this.gateMiss_ + 1;
          if (streaming || this.gateMiss_ >= 2) this.updateStreamGate(streaming ? '/stream' : '');
        }
      })
      .catch(() => {});
  }

  /** 偏好回灌（attach / 重注入共用）：页面侧读 localStorage → 音频延迟 + 界面显隐直接生效；
   *  引擎键合并进会话配置下发；链路档位归一化。 */
  private async syncFromPrefs(cdp: CdpSession): Promise<void> {
    const key = this.opts.prefsKey ?? 'xs-enhance-prefs';
    let p: Record<string, unknown>;
    try {
      p = (await cdp.evaluate<Record<string, unknown>>(
        `(function(){try{var p=JSON.parse(localStorage.getItem('${key}')||'{}');` +
          `window.__xsSetAudioDelay && window.__xsSetAudioDelay(+(p.audioDelayMs||0));` +
          `window.__xsSetView && window.__xsSetView({monitor: p.uiMonitor !== false, detail: !!p.uiDetail, ` +
          `advanced: !!p.uiAdvanced});` +
          `return p;}catch(e){return {}}})()`,
      )) ?? {};
    } catch {
      return; // 偏好读取失败不阻断 attach
    }
    const eng: Partial<EngineConfig> = {};
    for (const k of ['interp', 'enhance', 'sharpen'] as const)
      if (typeof p[k] === 'boolean') eng[k] = p[k] as boolean;
    if (typeof p.sharpenStrength === 'number') eng.sharpenStrength = p.sharpenStrength;
    if (typeof p.dedupSensitivity === 'number') eng.dedupSensitivity = p.dedupSensitivity;
    if (typeof p.uiProtection === 'number') eng.uiProtection = p.uiProtection;
    // splitCompare 不再从偏好读（2026-12-02 分屏对比退出界面）：老用户残留的 0.5
    // 不能再下发引擎——config 默认 0，下一次保存偏好会把它覆盖愈合。
    if (typeof p.interpMultiplier === 'number') eng.interpMultiplier = p.interpMultiplier;
    if (typeof p.vsrScale === 'number') eng.vsrScale = p.vsrScale;
    if (typeof p.aiInterp === 'boolean') eng.aiInterp = p.aiInterp; // AI 插帧（R2 实验）
    if (typeof p.toneLevel === 'number') eng.toneLevel = p.toneLevel; // 影调增强（E6 实验）
    if (typeof p.hdrOutput === 'boolean') eng.hdrOutput = p.hdrOutput; // HDR 输出（HDR-M1 实验）
    if (typeof p.allowTearing === 'boolean') eng.allowTearing = p.allowTearing; // 垂直同步开关
    if (Object.keys(eng).length) {
      this.config = mergeConfig(this.config, eng);
      this.config.paused = this.userPaused_ || !this.streamActive_;
      this.host.sendConfig(configMessage(this.config) as unknown as Record<string, unknown>);
    }
    // 面板回灌真值（含默认值：页面那份从默认起，要知道会话里的生效值）
    void cdp
      .evaluate(
        `window.__xsSetConfig && window.__xsSetConfig(${JSON.stringify({
          interp: this.config.interp,
          enhance: this.config.enhance,
          sharpen: this.config.sharpen,
          sharpenStrength: this.config.sharpenStrength,
          dedupSensitivity: this.config.dedupSensitivity,
          uiProtection: this.config.uiProtection,
          splitCompare: this.config.splitCompare,
          interpMultiplier: this.config.interpMultiplier,
          vsrScale: this.config.vsrScale,
          allowTearing: this.config.allowTearing,
          aiInterp: this.config.aiInterp,
          toneLevel: this.config.toneLevel,
          hdrOutput: this.config.hdrOutput,
        })})`,
      )
      .catch(() => {});
    // 链路降延迟偏好（A1-①）
    this.linkCfg = normalizeLink({
      mode: p.linkMode as LinkLatencyConfig['mode'],
      avUnbind: typeof p.linkAvUnbind === 'boolean' ? p.linkAvUnbind : undefined,
      turboGamepad: typeof p.linkTurbo === 'boolean' ? p.linkTurbo : undefined,
    } as Partial<LinkLatencyConfig>);
  }

  // ---- 偏好持久化（localStorage；页面域内）----
  private savePrefs(patch: Record<string, unknown>): void {
    const key = this.opts.prefsKey ?? 'xs-enhance-prefs';
    void this.cdp
      ?.evaluate(
        `(function(){try{var p=JSON.parse(localStorage.getItem('${key}')||'{}');` +
          `Object.assign(p,${JSON.stringify(patch)});` +
          `localStorage.setItem('${key}',JSON.stringify(p));}catch(e){}})()`,
      )
      .catch(() => {});
  }
}
