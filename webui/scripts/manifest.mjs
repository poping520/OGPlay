import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { copyFileSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { targetPlatform, webuiApps, webuiOutDir } from './platform.mjs';
for (const app of webuiApps) {
const root = resolve(webuiOutDir(app));
copyFileSync(`apps/${app}/index.html`, resolve(root, 'index.html'));
writeFileSync(resolve(root, 'THIRD-PARTY-LICENSES.txt'),
  'Preact\n\n' + readFileSync('node_modules/preact/LICENSE', 'utf8') +
  (app === 'gui' ? (['Android','iOS'].includes(targetPlatform) ? '' : '\n\nwebview\n\n' + readFileSync('../third_party/webview/LICENSE', 'utf8')) +
    '\n\nthree.js (cart3d.js)\n\n' + readFileSync('node_modules/three/LICENSE', 'utf8') +
    '\n\nDraco decoder (cart3d.js, three/examples/jsm/libs/draco/gltf/draco_decoder.js)\n\n' +
    'Copyright Google LLC. Licensed under the Apache License, Version 2.0: https://www.apache.org/licenses/LICENSE-2.0\n' :
   app === 'dashboard' ? '\n\nuPlot\n\n' + readFileSync('node_modules/uplot/LICENSE', 'utf8') : ''));
const files = readdirSync(root).filter(name => name !== 'manifest.json').sort().map(path => {
  const bytes = readFileSync(resolve(root, path));
  return { path, size: bytes.length, sha256: createHash('sha256').update(bytes).digest('hex') };
});
const manifest = {
  ...(app === 'gui' ? { platform: targetPlatform } : {}),
  schema: 1, source_commit: execFileSync('git', ['rev-parse', 'HEAD'], { encoding: 'utf8' }).trim(),
  source_dirty: execFileSync('git', ['status', '--porcelain', '--', '.'], { encoding: 'utf8' }).trim().length > 0,
  node: process.version, npm: process.env.npm_config_user_agent ?? 'unknown', files,
};
writeFileSync(resolve(root, 'manifest.json'), JSON.stringify(manifest, null, 2) + '\n');
}
