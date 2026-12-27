'use strict';
// npm runs this on install. The package carries prebuilt addons for the common platforms; when
// the one for this machine loads, there is nothing to do. Otherwise (another platform, or a
// libc it wasn't built for) it builds the addon from source with node-gyp, which needs a C++20
// compiler and Python. Bun and Deno don't run install scripts by default: they use the prebuilt
// addons.

const { spawnSync } = require('node:child_process');
const path = require('node:path');

const root = path.join(__dirname, '..');
const prebuilt = path.join(root, 'prebuilds', `${process.platform}-${process.arch}`, 'mapsql.node');

try {
  require(prebuilt);
  process.exit(0);
} catch {
  // No prebuilt addon fits: build one.
}

// npm says where its own node-gyp is; otherwise use the one on the PATH, or npx's.
const gyp = process.env.npm_config_node_gyp;
const [command, args] = gyp
  ? [process.execPath, [gyp, 'rebuild']]
  : [process.platform === 'win32' ? 'npx.cmd' : 'npx', ['--yes', 'node-gyp', 'rebuild']];
console.log(`mapsql: no prebuilt addon for ${process.platform}-${process.arch}; building it`);
const result = spawnSync(command, args, { cwd: root, stdio: 'inherit', shell: process.platform === 'win32' && !gyp });
process.exit(result.status ?? 1);
