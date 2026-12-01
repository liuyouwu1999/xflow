# -*- coding: utf-8 -*-
# M4 审阅门修复批次：P0 caps 形态 + 4 P1 + P2/P3 快赢
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    n = 0
    for tag, old, new in reps:
        if new in s:
            continue  # 幂等：已应用
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
        n += 1
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, n)

# ============ P0 + P1-2：协议视图对齐引擎实际形态 ============
patch('app/enhance_protocol.ts', [
    ('P0 ready caps',
     '''export function asReady(msg: EngineMessage): ReadyInfo | null {
  if (msg.type !== 'ready') return null;
  return {
    interp: msg.interp === true,
    nvofa: msg.nvofa === true,
    crossAdapter: msg.crossAdapter === true,
    hdr: msg.hdr === true,
    gpu: typeof msg.gpu === 'string' ? msg.gpu : '',
    driver: typeof msg.driver === 'string' ? msg.driver : '',
    apiVersion: typeof msg.apiVersion === 'string' ? msg.apiVersion : '',
  };
}''',
     '''export function asReady(msg: EngineMessage): ReadyInfo | null {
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
  };
}'''),
    ('P1-2 error message',
     '''export function asError(msg: EngineMessage): ErrorInfo | null {
  if (msg.type !== 'error') return null;
  return { msg: typeof msg.msg === 'string' ? msg.msg : '', fatal: msg.fatal === true };
}''',
     '''export function asError(msg: EngineMessage): ErrorInfo | null {
  // 引擎发 "message"（config.h errorMessage；审阅 P1：读 msg 恒空串）
  if (msg.type !== 'error') return null;
  return { msg: typeof msg.message === 'string' ? msg.message : '', fatal: msg.fatal === true };
}'''),
    ('P3 mode default',
     '''    mode: str(msg.mode),
    degradeStage: num(msg.degradeStage),
  };
}''',
     '''    mode: str(msg.mode),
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
}'''),
    ('P3 mode str default',
     '''  const str = (v: unknown): string => (typeof v === 'string' ? v : 'passthrough');''',
     '''  const str = (v: unknown): string => (typeof v === 'string' ? v : ''); // 缺省空串（伪装合法值，P3）'''),
])

# ============ P1-3 + P3：EnhanceHost stdin EPIPE / 冷启动宽限 / ticker 清理 ============
patch('app/enhance_host.ts', [
    ('P1-3 stdin error',
     '''    this.child.stderr?.on('data', (d: Buffer) => {''',
     '''    // 引擎死时写 stdin 会 EPIPE——无监听 = 未捕获异常崩应用主进程（审阅 P1）
    this.child.stdin?.on('error', () => {
      /* EPIPE 等写错误：心跳监督路径接管 */
    });
    this.child.stderr?.on('data', (d: Buffer) => {'''),
    ('P3 grace monitor',
     '''    this.spawnChild();
    this.monitor = new HeartbeatMonitor(this.timeoutMs, this.nowFn);''',
     '''    this.spawnChild();
    // 冷启动宽限：引擎首行 stdout 在全链路初始化（D3D+NVOFA）之后（审阅 P2）
    this.monitor = new HeartbeatMonitor(this.timeoutMs, this.nowFn, 5000);'''),
    ('P3 grace impl',
     '''export class HeartbeatMonitor {
  private lastBeat: number;
  private readonly timeoutMs: number;
  private readonly nowFn: () => number;

  constructor(timeoutMs: number, nowFn: () => number) {
    this.timeoutMs = timeoutMs;
    this.nowFn = nowFn;
    this.lastBeat = nowFn();
  }

  beat(): void {
    this.lastBeat = this.nowFn();
  }

  timedOut(): boolean {
    return this.nowFn() - this.lastBeat > this.timeoutMs;
  }''',
     '''export class HeartbeatMonitor {
  private lastBeat: number;
  private readonly timeoutMs: number;
  private readonly nowFn: () => number;
  private readonly createdAt: number;
  private readonly graceMs: number;

  constructor(timeoutMs: number, nowFn: () => number, graceMs = 0) {
    this.timeoutMs = timeoutMs;
    this.nowFn = nowFn;
    this.lastBeat = nowFn();
    this.createdAt = nowFn();
    this.graceMs = graceMs;
  }

  beat(): void {
    this.lastBeat = this.nowFn();
  }

  timedOut(): boolean {
    if (this.nowFn() - this.createdAt < this.graceMs) return false; // 冷启动宽限
    return this.nowFn() - this.lastBeat > this.timeoutMs;
  }'''),
    ('P3 ticker clear',
     '''      if (this.restarts >= 1) {
        this.stopped = true;
        this.opts.onGone?.('heartbeat timeout after restart');
        return;
      }''',
     '''      if (this.restarts >= 1) {
        this.stopped = true;
        if (this.ticker) clearInterval(this.ticker); // onGone 后停空转（审阅 P3）
        this.ticker = null;
        this.opts.onGone?.('heartbeat timeout after restart');
        return;
      }'''),
])

# ============ P2：CDP 客户端 close 帧/握手超时/帧上限/控制帧交错 ============
patch('app/cdp_client.ts', [
    ('P2 close frame reconnect',
     '''      } else if (ev.type === 'close') {
        this.close();
      } else if (ev.type === 'text') {''',
     '''      } else if (ev.type === 'close') {
        // 走 handleClose 置 closed 并触发 onClosedByPeer（审阅 P2：this.close()
        // 先置 closed → 'close' 事件早退 → 重连死）
        this.handleClose('peer closed');
      } else if (ev.type === 'text') {'''),
    ('P2 handshake timeout',
     '''    return new Promise((resolve, reject) => {
      const key = newHandshakeKey();
      const socket = netConnect(port, '127.0.0.1', () => {''',
     '''    return new Promise((resolve, reject) => {
      const key = newHandshakeKey();
      // 握手超时（审阅 P2：服务端不应答则 promise 永挂，attach 循环停摆）
      const handshakeTimer = setTimeout(() => {
        socket.destroy();
        reject(new CdpWsError('handshake timeout'));
      }, 5000);
      const handshakeDone = () => clearTimeout(handshakeTimer);
      const socket = netConnect(port, '127.0.0.1', () => {'''),
    ('P2 handshake timer done',
     '''        handshook = true;
        resolve();
        if (chunk.length > offset) this.feedParser(chunk.subarray(offset));''',
     '''        handshakeDone();
        handshook = true;
        resolve();
        if (chunk.length > offset) this.feedParser(chunk.subarray(offset));'''),
    ('P2 handshake timer error',
     '''      socket.on('error', (e) => {
        if (!handshook) reject(new CdpWsError('connect failed: ' + String(e)));''',
     '''      socket.on('error', (e) => {
        handshakeDone();
        if (!handshook) reject(new CdpWsError('connect failed: ' + String(e)));'''),
])

patch('app/cdp_ws.ts', [
    ('P2 control frames not merged',
     '''    const maskLen = masked ? 4 : 0;
    if (buf.length < offset + maskLen + len) return null;
    const mask = masked ? buf.subarray(offset, offset + 4) : null;
    const payload = Buffer.alloc(len);
    const src = buf.subarray(offset + maskLen, offset + maskLen + len);
    if (mask) {
      for (let i = 0; i < len; ++i) payload[i] = src[i] ^ mask[i % 4];
    } else {
      src.copy(payload);
    }
    this.buf = buf.subarray(offset + maskLen + len);
    if (!fin) {
      // 分片：记录首个数据帧 opcode，续帧 0
      if (opcode !== 0) this.fragmentOpcode = opcode;
      this.fragments.push(payload);
      return this.tryReadFrame();
    }
    const fullOpcode = this.fragments.length ? this.fragmentOpcode || opcode : opcode;
    const payloadOut =
      this.fragments.length
        ? Buffer.concat([...this.fragments, payload])
        : payload;
    this.fragments = [];
    this.fragmentOpcode = 0;
    return { opcode: opcode === 0 ? fullOpcode : opcode, payload: payloadOut };''',
     '''    const maskLen = masked ? 4 : 0;
    if (buf.length < offset + maskLen + len) return null;
    const mask = masked ? buf.subarray(offset, offset + 4) : null;
    const payload = Buffer.alloc(len);
    const src = buf.subarray(offset + maskLen, offset + maskLen + len);
    if (mask) {
      for (let i = 0; i < len; ++i) payload[i] = src[i] ^ mask[i % 4];
    } else {
      src.copy(payload);
    }
    this.buf = buf.subarray(offset + maskLen + len);
    // 控制帧（close/ping/pong）允许插在分片之间（RFC6455 §5.4）——不并进数据流
    if (opcode === 0x8 || opcode === 0x9 || opcode === 0xA) {
      return { opcode, payload };
    }
    if (!fin) {
      // 分片：记录首个数据帧 opcode，续帧 0
      if (opcode !== 0) this.fragmentOpcode = opcode;
      this.fragments.push(payload);
      return this.tryReadFrame();
    }
    const fullOpcode = this.fragments.length ? this.fragmentOpcode || opcode : opcode;
    const payloadOut =
      this.fragments.length
        ? Buffer.concat([...this.fragments, payload])
        : payload;
    this.fragments = [];
    this.fragmentOpcode = 0;
    return { opcode: opcode === 0 ? fullOpcode : opcode, payload: payloadOut };'''),
    ('P3 frame cap',
     '''      const big = buf.readBigUInt64BE(2);
      if (big > BigInt(Buffer.poolSize * 1024)) throw new CdpWsError('frame too large');''',
     '''      const big = buf.readBigUInt64BE(2);
      if (big > 64n * 1024n * 1024n) throw new CdpWsError('frame too large'); // 64MB 显式上限'''),
])

# ============ P2：抽屉幂等 + 录制路径标记 ============
patch('app/drawer_script.ts', [
    ('P2 idempotent visible',
     '''  if (window.__xsDrawer) {
    window.__xsDrawer.show(true);
    return 'already';
  }''',
     '''  if (window.__xsDrawer) {
    // 幂等（审阅 P2：show(true) 是切换语义，重复注入会翻转可见态）——确保可见
    window.__xsDrawer.ensureVisible();
    return 'already';
  }'''),
    ('P2 ensureVisible api',
     '''  window.__xsDrawer = {
    show: function (toggle) {
      var show = toggle ? d.style.display === 'none' : d.style.display !== 'block';
      d.style.display = show ? 'block' : 'none';
    },
    state: state,
  };''',
     '''  window.__xsDrawer = {
    show: function (toggle) {
      var show = toggle ? d.style.display === 'none' : d.style.display !== 'block';
      d.style.display = show ? 'block' : 'none';
    },
    ensureVisible: function () {
      d.style.display = 'block';
    },
    state: state,
  };'''),
    ('P2 record path marker',
     '''  var bRecord = bindBtn('xs-b-record', 'recordFrames', '录', '关', function (s) {
    return { recordPath: s.recordPath || ('XS_RECORD_' + Date.now() + '.xsr') };
  });''',
     '''  var bRecord = bindBtn('xs-b-record', 'recordFrames', '录', '关', function (s) {
    // 路径由 Host 侧解析（页面无文件系统访问）；'_auto_' = Host 生成绝对路径
    return { recordPath: s.recordPath || '_auto_' };
  });'''),
])

# ============ P1-1 + P2：会话层导航重注入 / stop 竞态 / 录制路径解析 ============
patch('app/engine_session.ts', [
    ('P1-1 context re-inject',
     '''  private onCdpEvent(method: string, params: Record<string, unknown>): void {
    if (method !== 'Runtime.bindingCalled') return;
    if (params.name !== '__xsHost') return;''',
     '''  private onCdpEvent(method: string, params: Record<string, unknown>): void {
    // 整页导航（xCloud 换游戏）= executionContextsCleared + 新 context；WS 不断、
    // onClosedByPeer 不触发——靠 context 事件幂等重注入（审阅 P1 实测死穴）
    if (method === 'Runtime.executionContextCreated') {
      void this.reinject();
      return;
    }
    if (method !== 'Runtime.bindingCalled') return;
    if (params.name !== '__xsHost') return;'''),
    ('P1-1 reinject impl',
     '''  private injectSource(): string {''',
     '''  private reinjecting = false;

  private async reinject(): Promise<void> {
    if (this.stopped || !this.cdp || this.reinjecting) return;
    this.reinjecting = true;
    try {
      await this.cdp.evaluate(this.injectSource());
      this.log('drawer re-injected (navigation)');
    } catch {
      /* 导航竞态：下一轮 context 事件再试 */
    } finally {
      this.reinjecting = false;
    }
  }

  private injectSource(): string {'''),
    ('P2 stop race',
     '''    await cdp.connect(target.webSocketDebuggerUrl);
    this.cdp = cdp;''',
     '''    await cdp.connect(target.webSocketDebuggerUrl);
    if (this.stopped) {
      cdp.close(); // attach 期间 stop()：即刻收尾（审阅 P2 泄漏路径）
      return;
    }
    this.cdp = cdp;'''),
    ('P3 remove beforeunload',
     '''    cdp.evaluate("window.addEventListener('beforeunload', function(){})").catch(() => {});
    await cdp.call('Runtime.enable');''',
     '''    await cdp.call('Runtime.enable');'''),
    ('P2 record path resolve',
     '''  applyConfig(patch: Record<string, unknown>): void {
    this.config = mergeConfig(this.config, patch as Partial<EngineConfig>);''',
     '''  applyConfig(patch: Record<string, unknown>): void {
    // '_auto_'：抽屉无文件系统访问——Host 生成 cwd 绝对路径（审阅 P2）
    if (patch.recordPath === '_auto_') {
      patch = { ...patch, recordPath: 'XS_RECORD_' + Date.now() + '.xsr' };
    }
    this.config = mergeConfig(this.config, patch as Partial<EngineConfig>);'''),
])

print('M4 REVIEW FIX BATCH DONE')
