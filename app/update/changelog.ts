// Release 文案提取：跳过所有围栏、丢弃标题行、剥离 Markdown、最多 12 条。
// 只做展示，不执行任何内容；sha256 围栏里的哈希不会透出到面板。

const MAX_ITEMS = 12;

function stripInline(s: string): string {
  let t = s;
  t = t.replace(/!\[([^\]]*)]\([^)]*\)/g, '$1');
  t = t.replace(/\[([^\]]*)]\([^)]*\)/g, '$1');
  t = t.replace(/<[^>]+>/g, '');
  t = t.replace(/`+/g, '');
  t = t.replace(/\*\*|__/g, '');
  t = t.replace(/(^|[\s(])\*([^*]+)\*(?=[\s).,，。]|$)/g, '$1$2');
  t = t.replace(/(^|[\s(])_([^_]+)_(?=[\s).,，。]|$)/g, '$1$2');
  return t.trim();
}

function stripListPrefix(s: string): string {
  let t = s;
  t = t.replace(/^[-*+]\s+/, '');
  t = t.replace(/^\d{1,2}\.\s+/, '');
  t = t.replace(/^\d{1,2}[、)]\s*/, '');
  return t.trim();
}

export function extractChangelog(body: string | null | undefined, limit = MAX_ITEMS): string[] {
  if (!body) return [];
  const out: string[] = [];
  const seen = new Set<string>();
  let fence: string | null = null;

  for (const raw of body.replace(/\r\n/g, '\n').split('\n')) {
    const line = raw.trim();
    const fenceMark = line.startsWith('```') ? '```' : line.startsWith('~~~') ? '~~~' : null;
    if (fence) {
      if (fenceMark === fence) fence = null;
      continue;
    }
    if (fenceMark) {
      fence = fenceMark;
      continue;
    }
    if (!line) continue;
    if (/^#{1,6}\s/.test(line)) continue; // 标题行
    if (line.startsWith('|')) continue; // 表格
    if (/^(-{3,}|\*{3,}|_{3,})$/.test(line)) continue; // 水平线
    if (/^>\s?/.test(line)) continue; // 引用块噪音
    let t = stripInline(line);
    t = stripListPrefix(t);
    t = t.replace(/\s+/g, ' ').trim();
    if (!t) continue;
    if (seen.has(t)) continue;
    seen.add(t);
    out.push(t);
    if (out.length >= limit) break;
  }
  return out;
}
