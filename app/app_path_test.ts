// Windows 反斜杠路径回归：启动器用的应用名/工作目录。跑法：node app/app_path_test.ts
import assert from 'node:assert';
import { appProcessName, appWorkingDir } from './app_path.ts';

{
  const bs = String.fromCharCode(92);
  const p = ['C:', 'path', 'to', 'XStreaming.exe'].join(bs);
  assert.equal(appProcessName(p), 'XStreaming');
  assert.equal(appWorkingDir(p), ['C:', 'path', 'to'].join(bs));
}

{
  const p = 'C:/path/to/XStreaming.exe';
  assert.equal(appProcessName(p), 'XStreaming');
  assert.equal(appWorkingDir(p), ['C:', 'path', 'to'].join(String.fromCharCode(92)));
}

{
  assert.equal(appProcessName('XStreaming.exe'), 'XStreaming');
  assert.equal(appWorkingDir('XStreaming.exe'), '.');
}

{
  const bs = String.fromCharCode(92);
  const p = ['C:', 'path', 'to dir', 'XStreaming.EXE'].join(bs);
  assert.equal(appProcessName(p), 'XStreaming');
  assert.equal(appWorkingDir(p), ['C:', 'path', 'to dir'].join(bs));
}

console.log('app_path_test: 全部通过');
