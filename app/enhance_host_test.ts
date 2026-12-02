// M1.8 心跳监督测试：node 原生跑 TS（v24），零依赖。
//   ①HeartbeatMonitor 纯逻辑（注入时钟）
//   ②假引擎集成：心跳停 → 杀+重启一次 → 再停 → onGone
// 跑法：node app/enhance_host_test.ts
import assert from 'node:assert';
import { spawn } from 'node:child_process';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { EnhanceHost, HeartbeatMonitor } from './enhance_host.ts';

// ---- ① 纯逻辑 ----
{
  let t = 0;
  const m = new HeartbeatMonitor(2000, () => t);
  assert.ok(!m.timedOut());
  t += 1500;
  assert.ok(!m.timedOut());
  m.beat();
  t += 1500;
  assert.ok(!m.timedOut(), 'beat 后重置');
  t += 2100;
  assert.ok(m.timedOut(), '超 2s 判超时');
  assert.ok(m.msSinceBeat() > 2000);
  console.log('pass HeartbeatMonitor 纯逻辑');
}

// ---- ② 集成：假引擎（test/fake_engine.mjs 每 100ms 发一行心跳，1.2s 后静默）----
const events: string[] = [];
const host = new EnhanceHost({
  exePath: process.execPath,
  args: [new URL('./test/fake_engine.mjs', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')],
  heartbeatTimeoutMs: 800,
  restartDelayMs: 100,
  onLog: (l) => events.push(`log:${l}`),
  onGone: (r) => events.push(`gone:${r}`),
  onMessage: (m) => events.push(`msg:${m.type}`),
});
host.start();

const wait = (ms: number) => new Promise((r) => setTimeout(r, ms));

// M4 审阅后 HeartbeatMonitor 带 5s 冷启动宽限：实测时间线 ≈5.0s 宽限满才首启
// 重启 → 第二引擎再静默 1.2s → ~7.3s onGone。等待窗 10s（验证代理实测校准）。
await wait(10000);

const goneCount = events.filter((e) => e.startsWith('gone:')).length;
const msgCount = events.filter((e) => e === 'msg:telemetry').length;
assert.ok(msgCount >= 10, `应收到多条遥测（实际 ${msgCount}）`);
assert.ok(goneCount === 1, `应恰好一次 onGone（实际 ${goneCount}）；events=${JSON.stringify(events.slice(0, 12))}`);
assert.ok(
  events.some((e) => e.includes('restarting (attempt 1)')),
  '应有一次重启记录',
);
host.stop();
console.log(`pass 集成：遥测 ${msgCount} 条、重启一次、onGone 一次`);

// ---- ③ 引擎进程自己退出（崩溃）→ 重启一次 → 再退 → onGone ----
// 2026-11-29 真机：引擎在驱动里崩溃退出后，旧实现只把 child 置空、再也不拉起，界面一直「没响应」。
{
  const evs: string[] = [];
  const h = new EnhanceHost({
    exePath: process.execPath,
    args: [new URL('./test/fake_engine_exit.mjs', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')],
    heartbeatTimeoutMs: 800,
    restartDelayMs: 100,
    onLog: (l) => evs.push(`log:${l}`),
    onGone: (r) => evs.push(`gone:${r}`),
    onMessage: (m) => evs.push(`msg:${m.type}`),
  });
  h.start();
  const until = Date.now() + 8000;
  while (Date.now() < until && !evs.some((e) => e.startsWith('gone:'))) await wait(50);
  h.stop();
  assert.equal(evs.filter((e) => e.startsWith('log:engine spawned')).length, 2, `应恰好拉起两个引擎实例：${JSON.stringify(evs)}`);
  assert.ok(evs.some((e) => e.startsWith('log:engine exited code=3, restarting (attempt 1)')), '自行退出触发重启');
  assert.ok(evs.some((e) => e.startsWith('gone:engine exited code=3')), '第二次退出 → onGone：' + JSON.stringify(evs));
  assert.equal(evs.filter((e) => e === 'msg:telemetry').length, 6, '两个实例各 3 条遥测');
  console.log('pass 引擎自行退出 → 重启一次 → 再退 → onGone');
}

// ---- ④ spawn 异步失败（ENOENT）→ 走恢复路径 → onGone，绝不裸崩 ----
// 引擎被杀软误隔离/误删时 spawn 只发 'error' 事件（无 'exit'），不接线就是
// 未捕获事件把整个启动器带崩（v1.0.0.2 终审 P1）。
{
  const evs: string[] = [];
  const h = new EnhanceHost({
    exePath: join(tmpdir(), `xs-no-such-engine-${process.pid}.exe`),
    heartbeatTimeoutMs: 400,
    restartDelayMs: 100,
    onLog: (l) => evs.push(`log:${l}`),
    onGone: (r) => evs.push(`gone:${r}`),
  });
  h.start();
  const until = Date.now() + 6000;
  while (Date.now() < until && !evs.some((e) => e.startsWith('gone:'))) await wait(50);
  h.stop();
  assert.ok(evs.some((e) => e.startsWith('log:engine spawn failed: ENOENT')), `应记录 spawn 失败原因：${JSON.stringify(evs)}`);
  assert.ok(evs.some((e) => e.startsWith('log:engine spawn failed (ENOENT), restarting')), '应走恢复路径重启一轮');
  assert.equal(evs.filter((e) => e.startsWith('gone:engine spawn failed')).length, 1, `第二次失败 → onGone：${JSON.stringify(evs)}`);
  console.log('pass spawn ENOENT → 恢复路径 → onGone（不裸崩）');
}
console.log('enhance_host_test: 全部通过');
process.exit(0);
