// EnhanceHost（M1.8）：xstreaming-engine.exe 子进程的 spawn / 心跳监督 / 配置下发。
// 心跳定义：引擎 stdout 任意一行（telemetry 每 250ms 一条即天然心跳，附录 A.1/A.2）。
// >2s 无心跳 → 终止引擎进程 + 重启一次（§6.9 进程外监督）；
// 再失败 → onGone 让应用让路上报。
// 红线（CONTRIBUTING L8）：本模块只允许杀**自己 spawn 的引擎子进程**，绝不动应用。
// 零第三方依赖；Electron 集成在 M4，本文件只依赖 node:child_process / node:readline。
// 语法注：只用可擦除 TS（no 参数属性/枚举），node 原生 strip-types 可直接跑。
import { spawn, type ChildProcess } from 'node:child_process';
import { createInterface } from 'node:readline';

export interface EngineMessage {
  type: string;
  [key: string]: unknown;
}

export interface HostOptions {
  exePath: string;
  args?: string[];
  heartbeatTimeoutMs?: number; // 默认 2000（§6.9）
  restartDelayMs?: number; // 默认 500
  now?: () => number; // 测试注入时钟
  onMessage?: (msg: EngineMessage) => void;
  onGone?: (reason: string) => void;
  onLog?: (line: string) => void;
}

/** 纯逻辑心跳监督（可单测）：beat() 喂心跳，timedOut() 判定。 */
export class HeartbeatMonitor {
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
  }

  msSinceBeat(): number {
    return this.nowFn() - this.lastBeat;
  }
}

export class EnhanceHost {
  private child: ChildProcess | null = null;
  private monitor: HeartbeatMonitor | null = null;
  private ticker: ReturnType<typeof setInterval> | null = null;
  private restartTimer: ReturnType<typeof setTimeout> | null = null;
  private restarts = 0;
  private restartedAt_ = 0;
  private readonly expectedExit_ = new WeakSet<ChildProcess>(); // 被我们 kill 的子进程：其 exit 不算故障
  private stopped = false;
  private lastConfig: Record<string, unknown> = {};
  private readonly timeoutMs: number;
  private readonly restartDelayMs: number;
  private readonly nowFn: () => number;
  private readonly opts: HostOptions;

  constructor(opts: HostOptions) {
    this.opts = opts;
    this.timeoutMs = opts.heartbeatTimeoutMs ?? 2000;
    this.restartDelayMs = opts.restartDelayMs ?? 500;
    this.nowFn = opts.now ?? (() => Date.now());
  }

  /** 当前引擎子进程 pid；没有/已退出为 null（更新器等它退出用）。 */
  get pid(): number | null {
    return this.child?.pid ?? null;
  }

  start(): void {
    this.stopped = false;
    this.spawnChild();
    // 冷启动宽限：引擎首行 stdout 在全链路初始化（D3D+NVOFA）之后（审阅 P2）
    this.monitor = new HeartbeatMonitor(this.timeoutMs, this.nowFn, 5000);
    this.ticker = setInterval(() => {
      if (this.stopped || !this.monitor || !this.child) return;
      // 重启过的引擎健康运行 15s → 恢复重启额度（长会话里每次"出事"都该有一次自救机会）
      if (this.restarts > 0 && this.nowFn() - this.restartedAt_ > 15000 && !this.monitor.timedOut()) {
        this.restarts = 0;
      }
      if (!this.monitor.timedOut()) return;
      this.recover(`heartbeat timeout ${this.monitor.msSinceBeat().toFixed(0)}ms`);
    }, 200);
  }

  /**
   * 引擎没了（心跳超时 / 进程自己退出）→ 杀残留 + 重启一次；再没了 → onGone。
   * 2026-11-29 真机实测：引擎崩溃退出后，旧实现只把 child 置空——定时器见 child 为空直接返回，
   * 启动器从此没有引擎、界面一直停在「增强引擎没响应」。进程退出必须和心跳超时走同一条恢复路径。
   */
  private recover(reason: string): void {
    this.log(`${reason}, restarting (attempt ${this.restarts + 1})`);
    this.killChild();
    this.monitor?.beat();
    if (this.restarts >= 1) {
      this.stopped = true;
      if (this.ticker) clearInterval(this.ticker); // onGone 后停空转（审阅 P3）
      this.ticker = null;
      this.opts.onGone?.(reason);
      return;
    }
    this.restarts += 1;
    this.restartedAt_ = this.nowFn();
    this.restartTimer = setTimeout(() => {
      this.restartTimer = null;
      if (!this.stopped) this.spawnChild();
    }, this.restartDelayMs);
  }

  /** 配置下发（附录 A.3）：一行 JSON 到 stdin。attach 期（child 未起）的配置
   *  存 pending，spawn 后立即补发（流门控 paused 就是这样丢的）。 */
  sendConfig(patch: Record<string, unknown>): void {
    this.lastConfig = { ...this.lastConfig, ...patch };
    this.writeLine(JSON.stringify({ type: 'config', ...this.lastConfig }));
  }

  stop(): void {
    this.stopped = true;
    if (this.ticker) clearInterval(this.ticker);
    this.ticker = null;
    if (this.restartTimer) clearTimeout(this.restartTimer);
    this.restartTimer = null;
    this.killChild();
  }

  private spawnChild(): void {
    const args = this.opts.args ?? [];
    const child = spawn(this.opts.exePath, args, { stdio: ['pipe', 'pipe', 'pipe'] });
    this.child = child;
    this.log(`engine spawned (pid ${child.pid})`);
    if (Object.keys(this.lastConfig).length) {
      this.writeLine(JSON.stringify({ type: 'config', ...this.lastConfig }));
      this.log('pending config flushed');
    }
    const stdout = child.stdout;
    if (stdout) {
      const rl = createInterface({ input: stdout });
      rl.on('line', (line: string) => {
        this.monitor?.beat();
        try {
          const msg = JSON.parse(line) as EngineMessage;
          this.opts.onMessage?.(msg);
        } catch {
          this.log(`bad stdout line: ${line.slice(0, 80)}`);
        }
      });
    }
    // 引擎死时写 stdin 会 EPIPE——无监听 = 未捕获异常崩应用主进程（审阅 P1）
    child.stdin?.on('error', () => {
      /* EPIPE 等写错误：心跳监督路径接管 */
    });
    child.stderr?.on('data', (d: Buffer) => {
      for (const line of d.toString().split('\n')) {
        const t = line.trim();
        if (t) this.log(`engine: ${t}`);
      }
    });
    child.on('exit', (code) => {
      this.log(`engine exited code=${code}`);
      if (this.child === child) this.child = null; // 旧实例迟到的 exit 不能抹掉新实例
      // 进程自己退了（崩溃 / 异常退出）：和心跳超时走同一条恢复路径。
      // 我们主动 kill 的那次退出不算（killChild 先登记）。
      if (!this.stopped && !this.expectedExit_.has(child)) this.recover(`engine exited code=${code}`);
    });
    // spawn 异步失败（ENOENT：引擎被杀软误隔离/误删，是这类工具最常见的"损坏"形态）：
    // 只有 'error' 事件、没有 'exit'，不接线就是未捕获事件裸崩（终审 P1）。走同一条恢复路径。
    child.on('error', (err: Error) => {
      const code = (err as NodeJS.ErrnoException).code ?? 'error';
      this.log(`engine spawn failed: ${code}`);
      if (this.child === child) this.child = null;
      if (!this.stopped && !this.expectedExit_.has(child)) this.recover(`engine spawn failed (${code})`);
    });
  }

  private killChild(): void {
    const c = this.child;
    if (!c) return;
    this.child = null;
    this.expectedExit_.add(c);
    try {
      c.kill(); // 只杀自己 spawn 的引擎子进程
    } catch {
      /* 已退出 */
    }
  }

  private writeLine(line: string): void {
    if (this.child?.stdin) {
      this.child.stdin.write(line + '\n');
    }
  }

  private log(line: string): void {
    this.opts.onLog?.(line);
  }
}
