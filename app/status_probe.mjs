import { findPageTarget, CdpSession } from './cdp_client.ts';
// 端口从 --port 读（默认 9222 只是老习惯兜底）：启动器现在动态分配端口，
// 实际端口看 %AppData%\xflow\cdp-port.json 或启动器日志。
const argPort = process.argv.indexOf('--port');
const port = argPort >= 0 ? Number(process.argv[argPort + 1]) : 9222;
const t = await findPageTarget(port);
const cdp = new CdpSession();
await cdp.connect(t.webSocketDebuggerUrl);
await cdp.call('Runtime.enable');
const r = await cdp.evaluate(`JSON.stringify({
  drawer: !!window.__xsDrawer,
  visible: document.getElementById('xs-drawer') ? getComputedStyle(document.getElementById('xs-drawer')).display : 'none',
  fps: document.getElementById('xs-v-fps')?.textContent,
  lat: document.getElementById('xs-v-lat')?.textContent,
  cnt: document.getElementById('xs-v-cnt')?.textContent,
  mode: document.getElementById('xs-v-mode')?.textContent,
  state: window.__xsDrawer ? window.__xsDrawer.state : null
})`);
console.log(r);
cdp.close(); process.exit(0);
