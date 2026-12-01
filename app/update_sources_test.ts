// 下载源级联单测。跑法：node app/update_sources_test.ts
import assert from 'node:assert';
import {
  DEFAULT_SOURCES,
  attemptFileName,
  cascadeFor,
  isMirrorable,
  normalizeSource,
  urlFor,
} from './update/sources.ts';

const OFFICIAL = 'https://github.com/o/r/releases/download/v1/x.zip';
const OTHER = 'https://example.com/x.zip';

{
  assert.deepEqual(DEFAULT_SOURCES, ['https://gh-proxy.com', 'https://ghfast.top', '']);
  assert.equal(normalizeSource('https://gh-proxy.com/'), 'https://gh-proxy.com/');
  assert.equal(normalizeSource('https://gh-proxy.com//'), 'https://gh-proxy.com/');
  assert.equal(normalizeSource(''), '');
  assert.equal(normalizeSource('  '), '');
}

{
  assert.equal(isMirrorable(OFFICIAL), true);
  assert.equal(isMirrorable(OTHER), false);
  assert.equal(urlFor('https://gh-proxy.com', OFFICIAL), 'https://gh-proxy.com/' + OFFICIAL);
  assert.equal(urlFor('https://ghfast.top/', OFFICIAL), 'https://ghfast.top/' + OFFICIAL);
  assert.equal(urlFor('', OFFICIAL), OFFICIAL);
  assert.equal(urlFor('https://gh-proxy.com', OTHER), OTHER);
}

{
  assert.deepEqual(cascadeFor(OFFICIAL), DEFAULT_SOURCES);
  assert.deepEqual(cascadeFor(OTHER), ['']);
  assert.deepEqual(cascadeFor(OFFICIAL, []), ['']);
}

{
  assert.equal(attemptFileName('x.zip', 0), 'x.zip.s0.part');
  assert.equal(attemptFileName('x.zip', 2), 'x.zip.s2.part');
}

console.log('update_sources_test: 全部通过');
