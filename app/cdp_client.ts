// CDP 客户端（M4.3）：target 发现 + WebSocket 会话 + Runtime.evaluate 封装。
//
// 流程（asar 退役形态）：应用以 --remote-debugging-port=<port> 启动 →
// GET /json 拿 page target → HTTP Upgrade → JSON-RPC over WS。
// 零第三方依赖（node:http / node:net / node:crypto）。
// 消息循环：id 匹配挂起 evaluate；其余作为事件上抛（Runtime.bindingCalled
// 是抽屉 → Host 的配置回传通道，M4.4）。
import { connect as netConnect, type Socket } from 'node:net';
import { get as httpGet } from 'node:http';

import {
  CdpWsError,
  WsFrameParser,
  encodeCloseFrame,
  encodePongFrame,
  encodeTextFrame,
  newHandshakeKey,
  parseHandshakeResponse,
} from './cdp_ws.ts';

export interface CdpTarget {
  id: string;
  type: string;
  title: string;
  url: string;
  webSocketDebuggerUrl: string;
}

export function fetchTargets(port: number): Promise<CdpTarget[]> {
  return new Promise((resolve, reject) => {
    const req = httpGet({ host: '127.0.0.1', port, path: '/json', timeout: 3000 }, (res) => {
      let body = '';
      res.on('data', (c: Buffer) => (body += c.toString('utf8')));
      res.on('end', () => {
        try {
          const arr = JSON.parse(body) as CdpTarget[];
          resolve(Array.isArray(arr) ? arr : []);
        } catch (e) {
          reject(new CdpWsError('bad /json body: ' + String(e)));
        }
      });
    });
    req.on('timeout', () => {
      req.destroy();
      reject(new CdpWsError('/json timeout'));
    });
    req.on('error', (e) => reject(new CdpWsError('/json failed: ' + String(e))));
  });
}

export async function findPageTarget(port: number, urlHint = ''): Promise<CdpTarget> {
  return pickPageTarget(await fetchTargets(port), urlHint);
}

// ---- page target 选取（纯函数，launch.mjs 的 waitTargets 与会话层共用同一份逻辑）----
// 盲选首个 page 是安全审阅点名的风险：调试端口上是什么页面就往哪注入。这里的次序：
//   1. url 命中 urlHint（如 xbox.com 的串流页）
//   2. app:// 开头（应用原生页面）
//   3. 首个非内部页的 page target
// about:blank 刻意放行：冷启动首个窗口常为 about:blank，附着后靠导航事件跟进。
// 全是内部页则抛错（宁可 attach 重试也不往 devtools/chrome 内部上下文里注入）。
const INTERNAL_URL_PREFIXES = [
  'devtools://',
  'chrome://',
  'chrome-extension://',
  'edge://',
  'chrome-untrusted://',
  'view-source:',
  'chrome-error://',
] as const;

export function isInternalPageUrl(url: string): boolean {
  const u = String(url || '').toLowerCase();
  return INTERNAL_URL_PREFIXES.some((p) => u.startsWith(p));
}

export function pickPageTarget(targets: CdpTarget[], urlHint = ''): CdpTarget {
  const pages = targets.filter((t) => t.type === 'page' && t.webSocketDebuggerUrl);
  if (!pages.length) throw new CdpWsError('no page target');
  const hint = String(urlHint || '');
  if (hint) {
    const hit = pages.find((t) => t.url.includes(hint));
    if (hit) return hit;
  }
  const appPage = pages.find((t) => t.url.toLowerCase().startsWith('app://'));
  if (appPage) return appPage;
  const page = pages.find((t) => !isInternalPageUrl(t.url));
  if (!page) throw new CdpWsError('only internal page targets (devtools/chrome) — not attaching');
  return page;
}

interface Pending {
  resolve: (v: unknown) => void;
  reject: (e: Error) => void;
  timer: ReturnType<typeof setTimeout>;
}

export interface CdpSessionOptions {
  onEvent?: (method: string, params: Record<string, unknown>) => void;
  onLog?: (line: string) => void;
  evaluateTimeoutMs?: number; // 默认 8000
}

export class CdpSession {
  private socket: Socket | null = null;
  private parser = new WsFrameParser();
  private nextId = 1;
  private pending = new Map<number, Pending>();
  private readonly opts: CdpSessionOptions;
  closed = false;
  onClosedByPeer?: () => void; // 会话层重连钩子（页面导航/崩溃）
  onEvent?: (method: string, params: Record<string, unknown>) => void; // 实例级覆盖（优先于 opts）

  constructor(opts: CdpSessionOptions = {}) {
    this.opts = opts;
  }

  /** 连接 target 的 webSocketDebuggerUrl（ws://127.0.0.1:<port>/devtools/page/<id>）。 */
  connect(wsUrl: string): Promise<void> {
    const m = /^ws:\/\/127\.0\.0\.1:(\d+)(\/.*)$/.exec(wsUrl);
    if (!m) return Promise.reject(new CdpWsError('bad ws url: ' + wsUrl));
    const port = Number(m[1]);
    const path = m[2];
    return new Promise((resolve, reject) => {
      const key = newHandshakeKey();
      // 握手超时（审阅 P2：服务端不应答则 promise 永挂，attach 循环停摆）
      const handshakeTimer = setTimeout(() => {
        socket.destroy();
        reject(new CdpWsError('handshake timeout'));
      }, 5000);
      const handshakeDone = () => clearTimeout(handshakeTimer);
      const socket = netConnect(port, '127.0.0.1', () => {
        socket.write(
          `GET ${path} HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\n` +
            `Connection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\n` +
            `Sec-WebSocket-Version: 13\r\n\r\n`,
        );
      });
      this.socket = socket;
      let handshook = false;
      socket.on('data', (chunk: Buffer) => {
        if (handshook) {
          this.feedParser(chunk);
          return;
        }
        // 握手响应与帧数据可能同 chunk 到：校验后把剩余字节交给帧解析器
        let offset = 0;
        try {
          offset = parseHandshakeResponse(chunk, key);
        } catch (e) {
          socket.destroy();
          reject(e);
          return;
        }
        handshakeDone();
        handshook = true;
        resolve();
        if (chunk.length > offset) this.feedParser(chunk.subarray(offset));
      });
      socket.on('error', (e) => {
        handshakeDone();
        if (!handshook) reject(new CdpWsError('connect failed: ' + String(e)));
        else this.handleClose('socket error: ' + String(e));
      });
      socket.on('close', () => {
        if (!handshook) return; // connect 阶段的失败已 reject
        this.handleClose('socket closed');
      });
    });
  }

  private feedParser(chunk: Buffer): void {
    try {
      this.parser.feed(chunk);
      this.drainEvents();
    } catch (e) {
      this.log('ws parse error: ' + String(e));
      this.close();
    }
  }

  debugRaw = false;

  private drainEvents(): void {
    for (const ev of this.parser.takeEvents()) {
      if (this.debugRaw) this.log('ws event type=' + ev.type + ' payload=' + ev.payload.toString('utf8').slice(0, 120));
      if (ev.type === 'ping') {
        this.rawSend(encodePongFrame(ev.payload)); // RFC6455 §5.5.3
      } else if (ev.type === 'close') {
        // 走 handleClose 置 closed 并触发 onClosedByPeer（审阅 P2：this.close()
        // 先置 closed → 'close' 事件早退 → 重连死）
        this.handleClose('peer closed');
      } else if (ev.type === 'text') {
        let msg: { id?: number; method?: string; params?: Record<string, unknown> };
        try {
          msg = JSON.parse(ev.payload.toString('utf8'));
        } catch {
          this.log('bad cdp text frame');
          continue;
        }
        if (typeof msg.id === 'number') {
          const p = this.pending.get(msg.id);
          if (p) {
            this.pending.delete(msg.id);
            clearTimeout(p.timer);
            // 响应形态：{id, result} 顶层（无 params/method）——resolve 整条
            const resp = msg as { id: number; result?: Record<string, unknown>; error?: unknown };
            if (resp.error) {
              p.reject(new CdpWsError('cdp error: ' + JSON.stringify(resp.error).slice(0, 200)));
            } else {
              p.resolve(resp);
            }
          }
        } else if (msg.method) {
          (this.onEvent ?? this.opts.onEvent)?.(msg.method, msg.params ?? {});
        }
      }
    }
  }

  /** Runtime.evaluate（returnByValue）；返回 result.value。 */
  async evaluate<T = unknown>(expression: string, timeoutMs?: number): Promise<T> {
    // CDP 响应形态：{id, result: {result: {type, value}, exceptionDetails?}}
    const v = (await this.call('Runtime.evaluate', {
      expression,
      returnByValue: true,
      awaitPromise: true,
    }, timeoutMs)) as {
      result?: { result?: { value?: unknown }; exceptionDetails?: unknown };
    };
    if (v.result?.exceptionDetails) {
      throw new CdpWsError(
        'evaluate exception: ' + JSON.stringify(v.result.exceptionDetails).slice(0, 200),
      );
    }
    return (v.result?.result?.value ?? null) as T;
  }

  /** JSON-RPC 调用（含超时）。 */
  call(method: string, params: Record<string, unknown> = {}, timeoutMs?: number): Promise<unknown> {
    if (this.closed || !this.socket) return Promise.reject(new CdpWsError('session closed'));
    const id = this.nextId++;
    const t = timeoutMs ?? this.opts.evaluateTimeoutMs ?? 8000;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new CdpWsError(`cdp call timeout: ${method}`));
      }, t);
      this.pending.set(id, { resolve, reject, timer });
      this.rawSend(encodeTextFrame(JSON.stringify({ id, method, params })));
    });
  }

  close(): void {
    if (this.closed) return;
    this.closed = true;
    this.rawSend(encodeCloseFrame());
    for (const [, p] of this.pending) {
      clearTimeout(p.timer);
      p.reject(new CdpWsError('session closing'));
    }
    this.pending.clear();
    setTimeout(() => this.socket?.destroy(), 50); // 让 close 帧出去
  }

  private rawSend(buf: Buffer): void {
    try {
      this.socket?.write(buf);
    } catch {
      /* 断连由 close 事件收尾 */
    }
  }

  private handleClose(reason: string): void {
    if (this.closed) return;
    this.closed = true;
    this.log('session closed: ' + reason);
    this.onClosedByPeer?.();
    for (const [, p] of this.pending) {
      clearTimeout(p.timer);
      p.reject(new CdpWsError('session closed: ' + reason));
    }
    this.pending.clear();
  }

  private log(line: string): void {
    this.opts.onLog?.(line);
  }
}
