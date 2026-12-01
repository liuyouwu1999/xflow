// GitHub Release JSON 解析与资产选择。
//
// 契约：标准包名 xflow-<version>-win-<arch>.zip；
// 完整包 ...-full.zip 只用于首次安装/手动下载，自动更新永远不选它。
// 字段来自 GitHub /releases/latest: tag_name/html_url/body/assets[].name/browser_download_url。

export interface ReleaseAsset {
  name: string;
  url: string;
}

export interface Release {
  tagName: string;
  htmlUrl: string;
  body: string | null;
  assets: ReleaseAsset[];
}

export type Arch = 'x64' | 'arm64';

function asString(v: unknown): string {
  return typeof v === 'string' ? v : '';
}

export function parseRelease(input: string | unknown): Release | null {
  let obj: unknown = input;
  if (typeof input === 'string') {
    try {
      obj = JSON.parse(input);
    } catch {
      return null;
    }
  }
  if (!obj || typeof obj !== 'object') return null;
  const o = obj as Record<string, unknown>;
  const tag = asString(o.tag_name).trim();
  if (!tag) return null;
  const rawAssets = Array.isArray(o.assets) ? o.assets : [];
  const assets: ReleaseAsset[] = [];
  for (const item of rawAssets) {
    if (!item || typeof item !== 'object') continue;
    const a = item as Record<string, unknown>;
    const name = asString(a.name);
    const url = asString(a.browser_download_url);
    if (name && url) assets.push({ name, url });
  }
  return {
    tagName: tag,
    htmlUrl: asString(o.html_url),
    body: typeof o.body === 'string' ? o.body : null,
    assets,
  };
}

export function standardAssetName(version: string, arch: Arch): string {
  return `xflow-${version}-win-${arch}.zip`;
}

export function fullAssetName(version: string, arch: Arch): string {
  return `xflow-${version}-win-${arch}-full.zip`;
}

export function isSumsAsset(name: string): boolean {
  return name === 'SHA256SUMS.txt' ||
    (name.startsWith('SHA256SUMS-') && name.endsWith('.txt'));
}

/** 只精确匹配标准包；-full.zip / 其它架构 / sums 都不选。 */
export function pickStandardAsset(release: Release, version: string, arch: Arch): ReleaseAsset | null {
  const want = standardAssetName(version, arch);
  return release.assets.find((a) => a.name === want) ?? null;
}

/** 校验和资产：带版本号优先，固定名回退。 */
export function pickSumsAsset(release: Release, version: string): ReleaseAsset | null {
  const versioned = `SHA256SUMS-${version}.txt`;
  for (const want of [versioned, 'SHA256SUMS.txt']) {
    const hit = release.assets.find((a) => a.name === want);
    if (hit) return hit;
  }
  return null;
}
