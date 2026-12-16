// Builds the PairDesk service (native/service, Windows): needs CMake and the
// Visual Studio C++ build tools.
//   npm run build:service  →  native/bin/win32-x64/PairDeskService.exe
// (packaged into resources/service by electron-builder). Without it PairDesk
// cannot control windows run as administrator nor the secure desktop.

import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
if (process.platform !== 'win32') {
  console.log('The PairDesk service is for Windows: nothing to build here.');
  process.exit(0);
}
const build = path.join(root, 'out', 'service');
const run = (args) => execFileSync('cmake', args, { cwd: root, stdio: 'inherit' });
run(['-S', path.join(root, 'native', 'service'), '-B', build, '-A', 'x64']);
run(['--build', build, '--config', 'Release', '--parallel']);
const exe = path.join(build, 'Release', 'PairDeskService.exe');
const dest = path.join(root, 'native', 'bin', 'win32-x64');
fs.mkdirSync(dest, { recursive: true });
fs.copyFileSync(exe, path.join(dest, 'PairDeskService.exe'));
console.log(`PairDesk service → ${path.join(dest, 'PairDeskService.exe')} (${fs.statSync(exe).size} bytes)`);
