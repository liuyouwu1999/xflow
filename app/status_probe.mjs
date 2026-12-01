import { findPageTarget, CdpSession } from './cdp_client.ts';
const t = await findPageTarget(9222);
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
