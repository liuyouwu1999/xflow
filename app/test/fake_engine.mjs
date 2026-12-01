// 假引擎（心跳监督测试用）：每 100ms 发一条 telemetry，1.2s 后静默（触发监督）。
let n = 0;
const timer = setInterval(() => {
  console.log(JSON.stringify({ type: 'telemetry', t: n++ }));
}, 100);
setTimeout(() => {
  clearInterval(timer);
}, 1200);
setInterval(() => {}, 1 << 30); // 保活
