// SHA-256 校验和解析：资产文件或 Release body 末尾的 ```sha256 围栏。
// 行格式 `<64hex> *<文件名>`（也容忍两个空格、无星号）；文件名必须与资产逐字一致。

export type Sums = Map<string, string>;

const LINE_RE = /^([0-9a-fA-F]{64})\s+\*?(.+)$/;

export function parseSums(text: string): Sums | null {
  if (typeof text !== 'string') return null;
  const out: Sums = new Map();
  let any = false;
  for (const raw of text.replace(/\r\n/g, '\n').split('\n')) {
    const line = raw.trim();
    if (!line) continue;
    const m = LINE_RE.exec(line);
    if (!m) return null; // 非空行必须符合契约；宁可不装
    const hash = m[1].toLowerCase();
    const name = m[2].trim();
    if (!name) continue;
    any = true;
    const prev = out.get(name);
    if (prev !== undefined && prev !== hash) return null; // 同一文件名两个哈希：无效
    out.set(name, hash);
  }
  return any ? out : null;
}

/** 取 Release body 里最后一个 ```sha256 围栏；没有/解析失败返回 null。 */
export function sumsFromBody(body: string | null | undefined): Sums | null {
  if (!body) return null;
  const re = /```sha256[^\n]*\n([\s\S]*?)```/g;
  let last: string | null = null;
  let m: RegExpExecArray | null;
  while ((m = re.exec(body)) !== null) last = m[1];
  return last === null ? null : parseSums(last);
}

export function expectedHash(sums: Sums | null, assetName: string): string | null {
  if (!sums) return null;
  return sums.get(assetName) ?? null;
}
