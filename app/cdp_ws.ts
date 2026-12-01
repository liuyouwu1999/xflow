// CDP WebSocket 传输（M4.2）：RFC6455 客户端帧编解码 + 握手，零第三方依赖。
//
// 用途：应用以 --remote-debugging-port 启动后，EnhanceHost 经
// GET http://127.0.0.1:<port>/json 拿到 page target 的 webSocketDebuggerUrl，
// 经本模块建立 WebSocket，注入抽屉 UI / WebAudio 延迟 / 全屏（M4.3+）。
//
// 客户端帧必须带 MASK（RFC6455 §5.3）；服务端帧不带。支持：FIN 文本帧、
// 分片续帧、ping/pong、close。协议错误 → 抛 CdpWsError（上层断连重连）。
// 帧编解码为纯函数（Buffer 进出）——CI 可测。
import { createHash, randomBytes } from 'node:crypto';

export const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

export class CdpWsError extends Error {
  constructor(msg: string) {
    super(msg);
    this.name = 'CdpWsError';
  }
}

/** Sec-WebSocket-Accept 期望值（RFC6455 §4.2.1 握手校验）。 */
export function acceptKey(clientKey: string): string {
  return createHash('sha1').update(clientKey + WS_GUID).digest('base64');
}

/** 新客户端握手 key（16 随机字节 base64）。 */
export function newHandshakeKey(): string {
  return randomBytes(16).toString('base64');
}

/** 升级请求行（不含 host/port——调用侧拼）。 */
export function handshakeRequest(path: string, key: string): string {
  return (
    `GET ${path} HTTP/1.1\r\n` +
    `Host: 127.0.0.1\r\n` +
    `Upgrade: websocket\r\n` +
    `Connection: Upgrade\r\n` +
    `Sec-WebSocket-Key: ${key}\r\n` +
    `Sec-WebSocket-Version: 13\r\n\r\n`
  );
}

/** 解析 101 响应：校验状态行与 Accept；返回剩余字节偏移（帧数据起点）。 */
export function parseHandshakeResponse(buf: Buffer, clientKey: string): number {
  const end = buf.indexOf('\r\n\r\n');
  if (end < 0) throw new CdpWsError('handshake incomplete');
  const head = buf.subarray(0, end).toString('latin1');
  const lines = head.split('\r\n');
  if (!lines[0].startsWith('HTTP/1.1 101')) {
    throw new CdpWsError('handshake rejected: ' + lines[0]);
  }
  let accept = '';
  for (const line of lines.slice(1)) {
    const [k, v] = line.split(': ');
    if (k.toLowerCase() === 'sec-websocket-accept') accept = v.trim();
  }
  if (accept !== acceptKey(clientKey)) {
    throw new CdpWsError('handshake accept mismatch');
  }
  return end + 4;
}

export type WsFrameType = 'text' | 'binary' | 'ping' | 'pong' | 'close';

export interface DecodedFrame {
  type: WsFrameType;
  payload: Buffer; // text 帧为 UTF-8 字节（上层 toString）
}

/** 编码客户端文本帧（masked，RFC6455 §5.3）。分片由调用侧决定（本实现单帧）。 */
export function encodeTextFrame(payload: string): Buffer {
  return encodeFrame(0x1, Buffer.from(payload, 'utf8'));
}

export function encodePongFrame(payload: Buffer = Buffer.alloc(0)): Buffer {
  return encodeFrame(0xA, payload);
}

export function encodeCloseFrame(): Buffer {
  return encodeFrame(0x8, Buffer.from([0x03, 0xE8])); // 1000 normal
}

export function encodeFrame(opcode: number, payload: Buffer): Buffer {
  const len = payload.length;
  const mask = randomBytes(4);
  let header: Buffer;
  if (len < 126) {
    header = Buffer.alloc(2);
    header[1] = 0x80 | len; // FIN + masked + 7 位长度
  } else if (len < 65536) {
    header = Buffer.alloc(4);
    header[1] = 0x80 | 126;
    header.writeUInt16BE(len, 2);
  } else {
    header = Buffer.alloc(10);
    header[1] = 0x80 | 127;
    header.writeBigUInt64BE(BigInt(len), 2);
  }
  header[0] = 0x80 | opcode; // FIN + opcode
  const masked = Buffer.alloc(len);
  for (let i = 0; i < len; ++i) masked[i] = payload[i] ^ mask[i % 4];
  return Buffer.concat([header, mask, masked]);
}

/**
 * 帧流解析器（增量喂入；分片重组文本帧）。
 * 用法：feed(chunk) → drained 时取出 events。
 */
export class WsFrameParser {
  private buf: Buffer = Buffer.alloc(0);
  private fragments: Buffer[] = [];
  private fragmentOpcode = 0;
  readonly events: { type: WsFrameType; payload: Buffer }[] = [];

  feed(chunk: Buffer): void {
    this.buf = this.buf.length ? Buffer.concat([this.buf, chunk]) : chunk;
    for (;;) {
      const frame = this.tryReadFrame();
      if (!frame) break;
      this.dispatch(frame);
    }
  }

  /** 取走并清空已解析事件（消费者侧调用；不清会重复派发）。 */
  takeEvents(): { type: WsFrameType; payload: Buffer }[] {
    return this.events.splice(0);
  }

  private tryReadFrame(): { opcode: number; payload: Buffer } | null {
    const buf = this.buf;
    if (buf.length < 2) return null;
    const fin = (buf[0] & 0x80) !== 0;
    const opcode = buf[0] & 0x0f;
    const masked = (buf[1] & 0x80) !== 0;
    let len = buf[1] & 0x7f;
    let offset = 2;
    if (len === 126) {
      if (buf.length < 4) return null;
      len = buf.readUInt16BE(2);
      offset = 4;
    } else if (len === 127) {
      if (buf.length < 10) return null;
      const big = buf.readBigUInt64BE(2);
      if (big > 64n * 1024n * 1024n) throw new CdpWsError('frame too large'); // 64MB 显式上限
      len = Number(big);
      offset = 10;
    }
    const maskLen = masked ? 4 : 0;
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
    return { opcode: opcode === 0 ? fullOpcode : opcode, payload: payloadOut };
  }

  private dispatch(frame: { opcode: number; payload: Buffer }): void {
    switch (frame.opcode) {
      case 0x1:
        this.events.push({ type: 'text', payload: frame.payload });
        break;
      case 0x2:
        this.events.push({ type: 'binary', payload: frame.payload });
        break;
      case 0x9:
        this.events.push({ type: 'ping', payload: frame.payload });
        break;
      case 0xA:
        this.events.push({ type: 'pong', payload: frame.payload });
        break;
      case 0x8:
        this.events.push({ type: 'close', payload: frame.payload });
        break;
      default:
        throw new CdpWsError('unknown opcode ' + frame.opcode);
    }
  }
}
