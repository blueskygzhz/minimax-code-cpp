#!/usr/bin/env node
// Regenerates parity/golden/structured-return.json from the upstream TypeScript module
// packages/harness/src/agent-host/execution/ptc/structured-return.ts.
//
//   MCODE_UPSTREAM=/path/to/minimax-code/packages/harness/src/agent-host/execution/ptc \
//   MCODE_TSC=/path/to/tsc  (typescript 5.x)  \
//   node parity/gen-structured-return-golden.mjs
//
// Production runs Node 22.17, where JSON.parse exposes source text, so the upstream
// SOURCE_TEXT_SUPPORTED flag is true there. The compiled copy below forces that flag: the
// golden records production behaviour even when this script runs on an older Node.
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync } = require('child_process');

const upstream = process.env.MCODE_UPSTREAM;
const tsc = process.env.MCODE_TSC;
if (!upstream || !tsc) {
  console.error('Set MCODE_UPSTREAM (upstream execution/ptc directory) and MCODE_TSC (tsc binary).');
  process.exit(2);
}

const cases = [];
const add = (name, value, budget) =>
  cases.push({ name, input: typeof value === 'string' ? value : JSON.stringify(value), budget });
const words = (n) => 'word '.repeat(n);
add('long_string', { a: 'x'.repeat(300) + 'END', b: 1 }, 120);
add('array', Array.from({ length: 50 }, (_, i) => ({ id: i, text: words(20) })), 600);
add('object_keys', Object.fromEntries(Array.from({ length: 40 }, (_, i) => ['k' + i, i])), 200);
add('depth', { a: { b: { c: { d: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10] } } } }, 40);
add('embedded_nested', { output: JSON.stringify({ files: Array.from({ length: 30 }, (_, i) => ({ path: 'src/f' + i + '.ts', size: i * 10 })) }) }, 300);
add('embedded_rows', { rows: Array.from({ length: 6 }, (_, i) => ({ output: JSON.stringify({ hits: Array.from({ length: 12 }, (_, k) => ({ url: 'https://x.example/p/' + i + '/' + k, title: 'title '.repeat(6) })) }) })) }, 800);
add('bad_json', 'not json '.repeat(20), 50);
add('fits', { small: [1, 2, 3] }, 1000);
add('unicode_keys', { '中文键': 'é'.repeat(200), 'a-b': ['x'.repeat(80), 'y'.repeat(80), 'z'.repeat(80)], 'k k': { '1x': 'ok' } }, 260);
add('reserved_marker_key', { '…': 1, a: 'q'.repeat(400), b: 'r'.repeat(400), c: 2, d: 3, e: 4, f: 5, g: 6, h: 7, i: 8, j: 9 }, 250);
add('mixed_types', { n: 12345678901, f: 1.5, t: true, z: null, arr: [null, false, 0.25, 'w'.repeat(120)] }, 150);
add('whitespace_string', { s: words(70), u: 'ab'.repeat(200) }, 300);
add('tiny_budget', { a: [1, 2, 3, 4, 5, 6, 7, 8] }, 5);
let chain = 'leaf';
for (let i = 0; i < 40; i++) chain = { n: chain, p: [i, 'q'.repeat(20)] };
add('deep_chain', chain, 300);
let deep = 1;
for (let i = 0; i < 600; i++) deep = [deep];
add('too_deep', deep, 100);
add('empty_containers', { e: {}, a: [], big: 'z'.repeat(400) }, 200);
add('astral_string', { emoji: '😀'.repeat(100) + 'end' }, 150);
add('embed_trailing', { t: '{"k":' + JSON.stringify('v'.repeat(260)) + ',"list":[' + Array.from({ length: 30 }, (_, i) => i + 1).join(',') + ']} trailing text ' + 'end'.repeat(40) }, 260);

const work = fs.mkdtempSync(path.join(os.tmpdir(), 'ptc-golden-'));
fs.mkdirSync(path.join(work, 'src'));
fs.copyFileSync(path.join(upstream, 'structured-return.ts'), path.join(work, 'src', 'structured-return.ts'));
fs.writeFileSync(path.join(work, 'src', 'contracts.ts'),
  'export const PTC_LIMITS = { maxBridgeMessageBytes: 16 * 1024 * 1024, maxOuterResultBytes: 64 * 1024 } as const;\n');
fs.writeFileSync(path.join(work, 'tsconfig.json'), JSON.stringify({
  compilerOptions: { target: 'ES2021', module: 'commonjs', outDir: 'dist', strict: true, skipLibCheck: true, lib: ['ES2021', 'DOM'], types: [] },
  include: ['src/*.ts'],
}));
execFileSync(tsc, ['-p', work], { stdio: 'inherit' });
const dist = path.join(work, 'dist', 'structured-return.js');
const forced = fs.readFileSync(dist, 'utf8').replace(
  /const SOURCE_TEXT_SUPPORTED = \(\(\) => \{/,
  'const SOURCE_TEXT_SUPPORTED = true; const SOURCE_TEXT_SUPPORTED_UNUSED = (() => {');
if (forced === fs.readFileSync(dist, 'utf8')) throw new Error('SOURCE_TEXT_SUPPORTED not found in compiled upstream');
fs.writeFileSync(dist, forced);

const { shortenPtcReturnValue } = require(dist);
const paths = (list) => list.map((entry) => ({ path: entry.path, count: entry.count }));
const orNull = (value) => (value === undefined ? null : value);
const golden = cases.map(({ name, input, budget }) => {
  const result = shortenPtcReturnValue(input, budget);
  const report = result.report;
  return {
    name,
    input,
    budget,
    expect: {
      mode: report.mode,
      phase: orNull(report.phase),
      headReason: orNull(report.headReason),
      stringLimitBytes: orNull(report.stringLimitBytes),
      arrayItemLimit: orNull(report.arrayItemLimit),
      objectKeyLimit: orNull(report.objectKeyLimit),
      depthLimit: orNull(report.depthLimit),
      cutStrings: report.cutStrings,
      cutChars: report.cutChars,
      omittedItems: report.omittedItems,
      omittedKeys: report.omittedKeys,
      collapsedValues: report.collapsedValues,
      embeddedJson: report.embeddedJson,
      cutStringPaths: paths(report.cutStringPaths),
      omittedItemPaths: paths(report.omittedItemPaths),
      omittedKeyPaths: paths(report.omittedKeyPaths),
      collapsedPaths: paths(report.collapsedPaths),
      text: result.text,
    },
  };
});

const out = path.join(__dirname, 'golden', 'structured-return.json');
fs.mkdirSync(path.dirname(out), { recursive: true });
fs.writeFileSync(out, JSON.stringify({ source: 'packages/harness/src/agent-host/execution/ptc/structured-return.ts', cases: golden }, null, 2) + '\n');
console.log(`wrote ${golden.length} cases to ${out}`);
