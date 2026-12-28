// Runs the dashboard's calcs (index.html's dash.calc functions) on its data files, as the
// dashboard would, and prints what they give: a check before writing the page.
//
//     npm install --prefix /tmp/d3 d3@7 && NODE_PATH=/tmp/d3/node_modules \
//         node tools/perf/dashboard/test_calcs.mjs tools/perf/dashboard/index.html OUT_DIR [STAGE]
import * as d3 from 'd3';
import fs from 'node:fs';

const [page, dir] = process.argv.slice(2);
const html = fs.readFileSync(page, 'utf8');
const js = html.slice(html.indexOf('<script>') + 8, html.lastIndexOf('</script>'));
const calcs = {};
const drawings = {};
const dash = {
  calc: (id, spec) => { calcs[id] = spec; },
  draw: (name, fn) => { drawings[name] = fn; },
  onData: () => {}, params: () => ({}), setParams: () => {},
  data: () => ({status: 'loading', data: []}),
};
const doc = {createElement: () => ({getContext: () => ({})}), querySelectorAll: () => [], querySelector: () => null};
const win = {matchMedia: () => ({addEventListener: () => {}})};
new Function('dash', 'd3', 'document', 'window', js)(dash, d3, doc, win);

const values = {};
for (const f of fs.readdirSync(dir)) values[f.replace('.json', '')] = JSON.parse(fs.readFileSync(`${dir}/${f}`)).rows;
const pending = Object.keys(calcs);
while (pending.length) {
  const id = pending.find((c) => calcs[c].inputs.every((i) => i in values));
  values[id] = calcs[id].fn(...calcs[id].inputs.map((i) => values[i]));
  pending.splice(pending.indexOf(id), 1);
  console.log(id, `${values[id].length} rows`);
}
console.log(values.headline);
const stage = process.argv[4] ?? 'p6';
console.log(`\nmain, fastest layout, ${stage}:`);
for (const r of values.speedup.filter((r) => r.suite === 'main' && r.layout === 'best' && r.stage === stage)) {
  console.log(`  ${r.label.padEnd(30)} ${r.best_of}/${r.base_best_of} ${r.speedup.toFixed(2)}`);
}
console.log('\naggregate by group against SQLite:');
for (const r of values.vs_sqlite.filter((r) => r.suite === 'main' && r.workload === 'aggregate by group')) {
  console.log(`  ${r.engine.padEnd(28)} ${r.ratio?.toFixed(2)}`);
}
console.log('\n', values.footprint_change.map((r) => `${r.item}/${r.variant} ${(r.change * 100).toFixed(1)}%`).join(', '));
console.log('instr p6fix row/window', values.instr_change.find((r) => r.workload === 'row/window' && r.stage === 'p6fix'));
console.log('drawings:', Object.keys(drawings).join(', '));
