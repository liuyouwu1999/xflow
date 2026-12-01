// 版本比较单测。跑法：node app/update_version_test.ts
import assert from 'node:assert';
import { compareVersions, isUpdateAvailable, parseVersion } from './update/version.ts';

// 4 段是当前项目格式
{
  const p = parseVersion('v1.0.0.0');
  assert.deepEqual(p?.nums, [1, 0, 0, 0]);
  assert.deepEqual(p?.pre, []);
  assert.deepEqual(parseVersion('1.0.0')?.nums, [1, 0, 0, 0]);
  assert.deepEqual(parseVersion('1.0.0.0+build.7')?.nums, [1, 0, 0, 0]);
  assert.deepEqual(parseVersion('1.0.0.0-rc.1')?.pre, ['rc', '1']);
}

// 顺序
{
  assert.ok(compareVersions('1.0.0.0', '1.0.0.1') < 0);
  assert.ok(compareVersions('1.0.0.1', '1.0.0.0') > 0);
  assert.ok(compareVersions('1.0.0.0', '1.0.0') === 0);
  assert.ok(compareVersions('1.0.0', '1.0.0.0') === 0);
  assert.ok(compareVersions('1.0.1.0', '1.0.0.9') > 0);
  assert.ok(compareVersions('2.0.0.0', '1.99.99.99') > 0);
  assert.ok(compareVersions('1.0.0.0', '1.0.0.0') === 0);
}

// 预发布：0.1.0-m0 < 0.1.0（兼容任务书样例）
{
  assert.ok(compareVersions('0.1.0-m0', '0.1.0') < 0);
  assert.ok(compareVersions('1.0.0.0-rc1', '1.0.0.0') < 0);
  assert.ok(compareVersions('1.0.0.0-alpha', '1.0.0.0-alpha.1') < 0);
  assert.ok(compareVersions('1.0.0.0-alpha.1', '1.0.0.0-alpha.beta') < 0);
  assert.ok(compareVersions('1.0.0.0-alpha.beta', '1.0.0.0-beta') < 0);
  assert.ok(compareVersions('1.0.0.0-beta', '1.0.0.0-rc.1') < 0);
}

// 非法输入：安全侧
{
  for (const bad of ['', 'v', '1', '1.0', '1.0.0.0.0', '01.0.0.0', '1.0.0.0-01', '1.0.0.0-', '1.0.0.0+']) {
    assert.equal(parseVersion(bad), null, bad);
  }
  assert.equal(compareVersions('bad', '1.0.0.0'), 0);
  assert.equal(compareVersions('1.0.0.0', 'bad'), 0);
}

// 是否有更新
{
  assert.equal(isUpdateAvailable('1.0.0.0', 'v1.0.0.1'), true);
  assert.equal(isUpdateAvailable('1.0.0.0', 'v1.0.0.0'), false);
  assert.equal(isUpdateAvailable('1.0.0.1', 'v1.0.0.0'), false);
  assert.equal(isUpdateAvailable('1.0.0.0', 'v0.9.9.9'), false);
  assert.equal(isUpdateAvailable('1.0.0.0', null), false);
  assert.equal(isUpdateAvailable('1.0.0.0', 'not-a-tag'), false);
  assert.equal(isUpdateAvailable('bad', 'v1.0.0.1'), false);
  assert.equal(isUpdateAvailable('1.0.0.0-rc1', 'v1.0.0.0'), true);
}

console.log('update_version_test: 全部通过');
