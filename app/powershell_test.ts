// 统一 PowerShell 路径：不依赖 PATH。跑法：node app/powershell_test.ts
import assert from 'node:assert';
import { powershellPath } from './powershell.ts';

const p = powershellPath();
assert.ok(/powershell\.exe$/i.test(p), p);
assert.ok(/WindowsPowerShell/i.test(p), p);
assert.ok(p.includes(':') || p.startsWith('\\\\'), p);

console.log('powershell_test: 全部通过');
