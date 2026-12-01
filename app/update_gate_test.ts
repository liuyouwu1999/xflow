// 自动检查门单测。跑法：node app/update_gate_test.ts
import assert from 'node:assert';
import { AUTO_CHECK_THRESHOLD_MS, isIgnoredTag, shouldAutoCheck } from './update/gate.ts';

const base = {
  now: 10 * 24 * 60 * 60 * 1000,
  lastAutoCheckAt: 0,
  autoEnabled: true,
  consent: true,
  online: true,
};

{
  assert.equal(shouldAutoCheck(base), true);
  assert.equal(shouldAutoCheck({ ...base, autoEnabled: false }), false);
  assert.equal(shouldAutoCheck({ ...base, consent: false }), false);
  assert.equal(shouldAutoCheck({ ...base, online: false }), false);
}

{
  const now = 100 * AUTO_CHECK_THRESHOLD_MS;
  assert.equal(shouldAutoCheck({ ...base, now, lastAutoCheckAt: now - AUTO_CHECK_THRESHOLD_MS + 1 }), false);
  assert.equal(shouldAutoCheck({ ...base, now, lastAutoCheckAt: now - AUTO_CHECK_THRESHOLD_MS }), true);
  assert.equal(shouldAutoCheck({ ...base, now, lastAutoCheckAt: now + 1 }), false);
}

{
  assert.equal(shouldAutoCheck({ ...base, now: NaN }), false);
  assert.equal(shouldAutoCheck({ ...base, lastAutoCheckAt: NaN }), false);
}

{
  assert.equal(isIgnoredTag('v1.0.0.1', 'v1.0.0.1'), true);
  assert.equal(isIgnoredTag('v1.0.0.2', 'v1.0.0.1'), false);
  assert.equal(isIgnoredTag('v1.0.0.1', null), false);
  assert.equal(isIgnoredTag('v1.0.0.1', ''), false);
}

console.log('update_gate_test: 全部通过');
