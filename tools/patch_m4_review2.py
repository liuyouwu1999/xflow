# -*- coding: utf-8 -*-
# m4_session_test：导航重注入 / target 关闭重连 / 真 Edge Page.navigate 回归
import io

p = 'app/m4_session_test.ts'
s = io.open(p, encoding='utf-8').read()

def rep(old, new, tag=''):
    global s
    assert s.count(old) == 1, 'anchor: ' + tag
    s = s.replace(old, new)

# 1) fake server：抽屉注入计数 + socket 句柄 + 可注入 context 事件
rep('''interface FakeState {
  sawDrawerEval: boolean;
  sawTelemetryEval: number;
  configLines: Record<string, unknown>[];
}''',
'''interface FakeState {
  sawDrawerEval: boolean;
  sawTelemetryEval: number;
  configLines: Record<string, unknown>[];
  drawerEvals: number;
  lastSocket: import('node:net').Socket | null;
}''')

rep('''  const state: FakeState = { sawDrawerEval: false, sawTelemetryEval: 0, configLines: [] };''',
'''  const state: FakeState = {
    sawDrawerEval: false,
    sawTelemetryEval: 0,
    configLines: [],
    drawerEvals: 0,
    lastSocket: null,
  };''')

rep('''    socket.setNoDelay(true);
    const parser = new WsFrameParser();''',
'''    socket.setNoDelay(true);
    state.lastSocket = socket;
    const parser = new WsFrameParser();''')

rep('''          if (expr.includes('__xsDrawer')) state.sawDrawerEval = true;''',
'''          if (expr.includes('__xsDrawer')) {
            state.sawDrawerEval = true;
            state.drawerEvals += 1;
          }''')

# 2) fake 流程尾部加两用例
rep('''  assert.ok(state.sawTelemetryEval > 0, '遥测已推送抽屉（4Hz 节流）');
  assert.ok(state.configLines.every((c) => !('_audioDelayMs' in c)), '应用层键不下发引擎');
  console.log('pass fake-cdp full flow (attach/inject/binding/telemetry)');''',
'''  assert.ok(state.sawTelemetryEval > 0, '遥测已推送抽屉（4Hz 节流）');
  assert.ok(state.configLines.every((c) => !('_audioDelayMs' in c)), '应用层键不下发引擎');

  // ---- 审阅复验用例 A：target 关闭（裸 TCP close）→ 重连重注入 ----
  state.lastSocket?.destroy();
  const d1 = state.drawerEvals;
  const dl1 = Date.now() + 8000;
  while (Date.now() < dl1 && state.drawerEvals <= d1) await delay(100);
  assert.ok(state.drawerEvals > d1, 'target 关闭后重连并重注入');

  // ---- 审阅复验用例 B：整页导航（executionContextCreated）→ 幂等重注入 ----
  // 重连后的连接上发 context 事件（真 Edge 探针实测：WS 不断、DOM 全灭）
  state.lastSocket?.write(
    encodeTextFrame(JSON.stringify({ method: 'Runtime.executionContextCreated', params: {} })),
  );
  const d2 = state.drawerEvals;
  const dl2 = Date.now() + 8000;
  while (Date.now() < dl2 && state.drawerEvals <= d2) await delay(100);
  assert.ok(state.drawerEvals > d2, '导航 context 事件触发重注入');
  console.log('pass fake-cdp full flow (attach/inject/binding/telemetry/reconnect/reinject)');''')

# 3) 真 Edge：Page.navigate 回归
rep('''    assert.ok(got.includes('hi'), 'binding 事件往返');
    cdp.close();
    console.log('pass real-edge E2E (evaluate/inject/delay/binding)');''',
'''    assert.ok(got.includes('hi'), 'binding 事件往返');
    // ---- 审阅复验：整页导航 → context 事件 → 幂等重注入 ----
    await cdp.call('Page.enable');
    await cdp.call('Page.navigate', { url: 'data:text/html,<title>nav</title>' });
    let alive = 'dead';
    for (let i = 0; i < 40; ++i) {
      await delay(250);
      try {
        alive = await cdp.evaluate<string>(
          "window.__xsDrawer ? (document.getElementById('xs-drawer') ? 'alive' : 'reinjecting') : 'dead'",
        );
        if (alive === 'alive') break;
      } catch {
        /* 导航窗口期 evaluate 失败可容忍 */
      }
    }
    assert.ok(alive === 'alive', '导航后抽屉存活（重注入生效），got=' + alive);
    cdp.close();
    console.log('pass real-edge E2E (evaluate/inject/delay/binding/navigation)');''')

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('m4_session_test extended')
