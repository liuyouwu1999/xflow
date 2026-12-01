// 版本比较：4 段数字（major.minor.patch.build）+ 可选预发布后缀。
//
// 项目当前版本是 v1.0.0.0；也接受 1.0.0 这种 3 段老格式（第 4 段按 0）。
// 预发布按 SemVer 规则：1.0.0.0-rc1 < 1.0.0.0；非法输入一律按“无更新”处理。
// build metadata（+xxx）忽略。

export interface ParsedVersion {
  nums: [number, number, number, number];
  pre: string[];
}

const VERSION_RE =
  /^[vV]?(\d{1,10})\.(\d{1,10})\.(\d{1,10})(?:\.(\d{1,10}))?(?:-([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?$/;

function validNumeric(s: string): boolean {
  return s.length > 0 && s.length <= 10 && !(s.length > 1 && s[0] === '0');
}

export function parseVersion(input: string): ParsedVersion | null {
  if (typeof input !== 'string') return null;
  const s = input.trim();
  if (!s || s.length > 64) return null;
  const m = VERSION_RE.exec(s);
  if (!m) return null;
  const raw = [m[1], m[2], m[3], m[4] ?? '0'];
  for (const seg of raw) if (!validNumeric(seg)) return null;
  const nums: [number, number, number, number] = [
    Number(raw[0]),
    Number(raw[1]),
    Number(raw[2]),
    Number(raw[3]),
  ];
  const pre: string[] = [];
  if (m[5] !== undefined) {
    for (const id of m[5].split('.')) {
      if (!id || !/^[0-9A-Za-z-]+$/.test(id)) return null;
      if (/^\d+$/.test(id) && id.length > 1 && id[0] === '0') return null;
      pre.push(id);
    }
  }
  return { nums, pre };
}

function comparePre(a: string[], b: string[]): number {
  if (a.length === 0 && b.length === 0) return 0;
  if (a.length === 0) return 1; // 有预发布 < 无预发布
  if (b.length === 0) return -1;
  const n = Math.min(a.length, b.length);
  for (let i = 0; i < n; i++) {
    const x = a[i];
    const y = b[i];
    const xn = /^\d+$/.test(x);
    const yn = /^\d+$/.test(y);
    if (xn && yn) {
      const dx = Number(x);
      const dy = Number(y);
      if (dx !== dy) return dx < dy ? -1 : 1;
    } else if (xn !== yn) {
      return xn ? -1 : 1; // 数字标识符 < 字母标识符
    } else if (x !== y) {
      return x < y ? -1 : 1;
    }
  }
  if (a.length === b.length) return 0;
  return a.length < b.length ? -1 : 1;
}

/** >0 = a 新；<0 = b 新；0 = 相等或任一非法。 */
export function compareVersions(a: string, b: string): number {
  const pa = parseVersion(a);
  const pb = parseVersion(b);
  if (!pa || !pb) return 0;
  for (let i = 0; i < 4; i++) {
    if (pa.nums[i] !== pb.nums[i]) return pa.nums[i] > pb.nums[i] ? 1 : -1;
  }
  return comparePre(pa.pre, pb.pre);
}

export function isUpdateAvailable(localVersion: string, remoteTag: string | null | undefined): boolean {
  if (!remoteTag) return false;
  const remote = remoteTag.trim();
  if (!parseVersion(remote)) return false;
  if (!parseVersion(localVersion)) return false;
  return compareVersions(localVersion, remote) < 0;
}
