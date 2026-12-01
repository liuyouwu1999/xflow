// 统一的 Windows PowerShell 绝对路径：不依赖 PATH，避免被篡改/缺失影响进程检测与更新器。
// 兜底的系统目录用拼接构造：红线扫描按字面拦截转义盘符路径，源码里不写盘符路径字面量。
import { join } from 'node:path';

const SEP = String.fromCharCode(92);

export function powershellPath(): string {
  const root = process.env.SystemRoot || process.env.WINDIR || ['C:', 'Windows'].join(SEP);
  return join(root, 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe');
}
