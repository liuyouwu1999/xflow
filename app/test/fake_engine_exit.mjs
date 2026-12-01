// 假引擎（进程自行退出的恢复测试用）：每 100ms 发一行 telemetry，第 3 行后以退出码 3 自行退出。
let n = 0;
const timer = setInterval(() => {
  console.log(JSON.stringify({ type: 'telemetry', t: n++ }));
  if (n >= 3) {
    clearInterval(timer);
    setTimeout(() => process.exit(3), 50);
  }
}, 100);
