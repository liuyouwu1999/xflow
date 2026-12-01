// Release 文案提取单测。跑法：node app/update_changelog_test.ts
import assert from 'node:assert';
import { extractChangelog } from './update/changelog.ts';

{
  const body = [
    '# v1.0.0.1',
    '',
    '## 修复',
    '- 修复 **闪屏** 问题',
    '- 链接 [说明](https://example.com) 保留文字',
    '1. 第一项',
    '2、第二项',
    '',
    '| 表头 | 表头 |',
    '|---|---|',
    '| a | b |',
    '',
    '```changelog',
    '- 围栏里的内容不要',
    '```',
    '',
    '```sha256',
    'a'.repeat(64) + ' *x.zip',
    '```',
    '',
    '> 引用块不要',
    '',
    '`inline` 代码',
    '',
    '---',
  ].join('\n');
  const items = extractChangelog(body);
  assert.deepEqual(items, [
    '修复 闪屏 问题',
    '链接 说明 保留文字',
    '第一项',
    '第二项',
    'inline 代码',
  ]);
}

{
  const body = Array.from({ length: 20 }, (_, i) => `- 第 ${i + 1} 条`).join('\n');
  assert.equal(extractChangelog(body).length, 12);
  assert.equal(extractChangelog(body, 3).length, 3);
}

{
  assert.deepEqual(extractChangelog('- 重复\n- 重复\n- 唯一'), ['重复', '唯一']);
  assert.deepEqual(extractChangelog(null), []);
  assert.deepEqual(extractChangelog(''), []);
  assert.deepEqual(extractChangelog('## 只有标题'), []);
}

{
  // 1.5 倍不能被当成有序列表剥掉
  assert.deepEqual(extractChangelog('- 1.5 倍速优化'), ['1.5 倍速优化']);
  assert.deepEqual(extractChangelog('1. 正常列表'), ['正常列表']);
  assert.deepEqual(extractChangelog('1、中文列表'), ['中文列表']);
}

console.log('update_changelog_test: 全部通过');
