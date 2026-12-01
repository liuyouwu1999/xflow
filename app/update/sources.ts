// 下载源级联：gh-proxy.com → ghfast.top → 官方直连。
// 只把 https://github.com/ 开头的官方资产地址交给镜像；其他地址一律直连。
// 每个源用互异的临时文件名，避免上一源的收尾清理误删新文件。

export const DEFAULT_SOURCES = ['https://gh-proxy.com', 'https://ghfast.top', ''];
export const GITHUB_PREFIX = 'https://github.com/';

export function normalizeSource(source: string): string {
  const s = (source ?? '').trim();
  if (!s) return '';
  return s.replace(/\/+$/, '') + '/';
}

export function isMirrorable(officialUrl: string): boolean {
  return typeof officialUrl === 'string' && officialUrl.startsWith(GITHUB_PREFIX);
}

export function urlFor(source: string, officialUrl: string): string {
  if (!isMirrorable(officialUrl)) return officialUrl;
  const s = normalizeSource(source);
  return s ? s + officialUrl : officialUrl;
}

export function cascadeFor(officialUrl: string, sources: string[] = DEFAULT_SOURCES): string[] {
  if (!isMirrorable(officialUrl)) return [''];
  return sources.length ? sources : [''];
}

export function attemptFileName(assetName: string, sourceIndex: number): string {
  return `${assetName}.s${sourceIndex}.part`;
}
