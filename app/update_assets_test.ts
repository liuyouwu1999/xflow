// Release JSON / 资产选择单测。跑法：node app/update_assets_test.ts
import assert from 'node:assert';
import {
  isSumsAsset,
  parseRelease,
  pickStandardAsset,
  pickSumsAsset,
  standardAssetName,
  fullAssetName,
} from './update/assets.ts';

const json = JSON.stringify({
  tag_name: 'v1.0.0.1',
  html_url: 'https://github.com/x/y/releases/tag/v1.0.0.1',
  body: 'notes',
  assets: [
    { name: 'xflow-1.0.0.1-win-x64.zip', browser_download_url: 'https://github.com/x/y/releases/download/v1.0.0.1/std.zip' },
    { name: 'xflow-1.0.0.1-win-x64-full.zip', browser_download_url: 'https://github.com/x/y/releases/download/v1.0.0.1/full.zip' },
    { name: 'SHA256SUMS-1.0.0.1.txt', browser_download_url: 'https://github.com/x/y/releases/download/v1.0.0.1/sums1.txt' },
    { name: 'SHA256SUMS.txt', browser_download_url: 'https://github.com/x/y/releases/download/v1.0.0.1/sums.txt' },
  ],
});

{
  const r = parseRelease(json);
  assert.ok(r);
  assert.equal(r?.tagName, 'v1.0.0.1');
  assert.equal(r?.assets.length, 4);
  const std = pickStandardAsset(r!, '1.0.0.1', 'x64');
  assert.equal(std?.name, 'xflow-1.0.0.1-win-x64.zip');
  assert.equal(pickStandardAsset(r!, '1.0.0.1', 'arm64'), null);
  assert.equal(pickSumsAsset(r!, '1.0.0.1')?.name, 'SHA256SUMS-1.0.0.1.txt');
}

{
  const r = parseRelease('{"tag_name":"v1.0.0.0","assets":[]}');
  assert.ok(r);
  assert.equal(r?.body, null);
  assert.equal(pickSumsAsset(r!, '1.0.0.0'), null);
}

{
  assert.equal(parseRelease('not json'), null);
  assert.equal(parseRelease('{"assets":[]}'), null);
  assert.equal(parseRelease('{"tag_name":"","assets":[]}'), null);
  assert.equal(parseRelease('null'), null);
}

{
  assert.equal(standardAssetName('1.0.0.0', 'x64'), 'xflow-1.0.0.0-win-x64.zip');
  assert.equal(fullAssetName('1.0.0.0', 'x64'), 'xflow-1.0.0.0-win-x64-full.zip');
  assert.equal(isSumsAsset('SHA256SUMS.txt'), true);
  assert.equal(isSumsAsset('SHA256SUMS-1.0.0.0.txt'), true);
  assert.equal(isSumsAsset('SHA256SUMS-1.0.0.0.zip'), false);
  assert.equal(isSumsAsset('xflow-1.0.0.0-win-x64.zip'), false);
}

console.log('update_assets_test: 全部通过');
