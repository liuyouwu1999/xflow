// 本地版本读取：发布包读 VERSION.txt；开发树解析 engine/src/version.h；可用 XS_VERSION 覆盖（测试）。
import { existsSync, readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = join(HERE, '..');
const DEFAULT_VERSION = '1.0.0.0';

export function readLocalVersion(): string {
  const env = (process.env.XS_VERSION ?? '').trim();
  if (env) return env;
  for (const name of ['VERSION.txt', 'VERSION']) {
    const p = join(ROOT, name);
    if (existsSync(p)) {
      const v = readFileSync(p, 'utf8').trim();
      if (v) return v;
    }
  }
  const header = join(ROOT, 'engine', 'src', 'version.h');
  if (existsSync(header)) {
    const m = /#define\s+XS_VERSION\s+"([^"]+)"/.exec(readFileSync(header, 'utf8'));
    if (m) return m[1];
  }
  return DEFAULT_VERSION;
}
