// SHA-256 sums 解析单测。跑法：node app/update_sums_test.ts
import assert from 'node:assert';
import { expectedHash, parseSums, sumsFromBody } from './update/sums.ts';

const A = 'a'.repeat(64);
const B = 'b'.repeat(64);
const NAME = 'xflow-1.0.0.0-win-x64.zip';

{
  const s = parseSums(`${A} *${NAME}\n${B}  other.zip\n`);
  assert.ok(s);
  assert.equal(s!.get(NAME), A);
  assert.equal(s!.get('other.zip'), B);
  assert.equal(expectedHash(s, NAME), A);
  assert.equal(expectedHash(s, 'missing.zip'), null);
  assert.equal(expectedHash(null, NAME), null);
}

{
  const s = parseSums(`${A.toUpperCase()} *${NAME}\r\n`);
  assert.equal(s?.get(NAME), A);
}

{
  // 同一文件同哈希：容忍；冲突：无效
  assert.ok(parseSums(`${A} *${NAME}\n${A} *${NAME}\n`));
  assert.equal(parseSums(`${A} *${NAME}\n${B} *${NAME}\n`), null);
}

{
  // 非空行必须符合契约
  assert.equal(parseSums('not a sums line\n'), null);
  assert.equal(parseSums(''), null);
  assert.equal(parseSums(`${A} *${NAME}\nbad line\n`), null);
}

{
  const body =
    'notes\n\n```changelog\n- not the sums\n```\n\n' +
    '```sha256\n' + `${A} *${NAME}\n` + '```\n';
  const s = sumsFromBody(body);
  assert.equal(s?.get(NAME), A);
}

{
  // 多个 sha256 围栏：取最后一个（契约说末尾）
  const body =
    '```sha256\n' + `${A} *old.zip\n` + '```\n\n' +
    '```sha256\n' + `${B} *${NAME}\n` + '```\n';
  const s = sumsFromBody(body);
  assert.equal(s?.get(NAME), B);
  assert.equal(s?.get('old.zip'), undefined);
}

{
  assert.equal(sumsFromBody(null), null);
  assert.equal(sumsFromBody(''), null);
  assert.equal(sumsFromBody('no fence'), null);
  assert.equal(sumsFromBody('```sha256\nnot a line\n```'), null);
}

console.log('update_sums_test: 全部通过');
