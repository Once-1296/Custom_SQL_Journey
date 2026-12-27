'use strict';
// Where the addon is: one built here (CMake stages mapsql.node beside index.js; node-gyp writes
// build/Release/mapsql.node), else the prebuilt one for this platform that the npm package
// carries (prebuilds/<platform>-<arch>/mapsql.node). MAPSQL_NODE_ADDON overrides both.

const fs = require('node:fs');
const path = require('node:path');

function candidates() {
  return [
    path.join(__dirname, 'mapsql.node'),
    path.join(__dirname, 'build', 'Release', 'mapsql.node'),
    path.join(__dirname, 'prebuilds', `${process.platform}-${process.arch}`, 'mapsql.node'),
  ];
}

function addonPath() {
  if (process.env.MAPSQL_NODE_ADDON) return process.env.MAPSQL_NODE_ADDON;
  const found = candidates().find((file) => fs.existsSync(file));
  if (found) return found;
  throw new Error(`MapSQL has no prebuilt addon for ${process.platform}-${process.arch}. Build ` +
    'one (with a C++20 compiler and Python): let npm run the package\'s install script ' +
    '(npm install-scripts approve @once-1296/mapsql), or run `npx node-gyp rebuild` in its folder');
}

module.exports = { addonPath, candidates };
