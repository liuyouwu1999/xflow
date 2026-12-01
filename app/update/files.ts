// 更新器文件工具：流式 SHA-256、大小、清理。
import { createHash } from 'node:crypto';
import { createReadStream, existsSync, readdirSync, statSync, unlinkSync } from 'node:fs';
import { join } from 'node:path';

export function sha256File(path: string): Promise<string> {
  return new Promise((resolve, reject) => {
    const h = createHash('sha256');
    const s = createReadStream(path);
    s.on('data', (chunk) => h.update(chunk));
    s.on('error', reject);
    s.on('end', () => resolve(h.digest('hex')));
  });
}

export function fileSize(path: string): number {
  try {
    return statSync(path).size;
  } catch {
    return 0;
  }
}

export function safeUnlink(path: string): void {
  try {
    unlinkSync(path);
  } catch {
    /* 不存在/被占用：忽略 */
  }
}

/** 只保留 keep 里的文件名；返回删掉的文件。 */
export function cleanupDir(dir: string, keep: Set<string>): string[] {
  const deleted: string[] = [];
  if (!existsSync(dir)) return deleted;
  for (const name of readdirSync(dir)) {
    if (keep.has(name)) continue;
    const p = join(dir, name);
    try {
      if (!statSync(p).isFile()) continue;
      unlinkSync(p);
      deleted.push(name);
    } catch {
      /* 删不掉就留给下次 */
    }
  }
  return deleted;
}
