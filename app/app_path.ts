// Windows 应用路径的小工具：统一用 path.win32，避免反斜杠/正斜杠两种写法各写一套正则。
import { win32 } from 'node:path';

export function appProcessName(appPath: string): string {
  return win32.basename(appPath).replace(/\.exe$/i, '');
}

export function appWorkingDir(appPath: string): string {
  return win32.normalize(win32.dirname(appPath));
}
