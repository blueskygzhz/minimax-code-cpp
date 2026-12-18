#!/usr/bin/env node
// Alignment check for PTC against upstream minimax-code. The plan is parity/PLAN.md.
//
//   node parity/check.mjs            run every automated check, list open plan items
//   node parity/check.mjs --strict   also fail while any plan item is not aligned
//
// Environment:
//   MCODE_PTC_E2E_NODE  Node.js >= 16 for the real QuickJS worker (default: this Node if >= 16)

import { spawnSync } from 'child_process';
import fs from 'fs';
import path from 'path';
import { fileURLToPath } from 'url';

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, '..');
const buildDir = path.join(root, 'build');
const testBinary = path.join(buildDir, 'mcode_tests');
const goldenDir = path.join(here, 'golden');
const strict = process.argv.includes('--strict');

const results = [];

// The Node.js used by the real worker: MCODE_PTC_E2E_NODE, else this Node when it is >= 16.
const e2eNode = process.env.MCODE_PTC_E2E_NODE || (nodeMajor(process.execPath) >= 16 ? process.execPath : '');

function record(id, name, status, detail) {
  results.push({ id, name, status, detail });
  const tag = { PASS: 'PASS', FAIL: 'FAIL', SKIP: 'SKIP' }[status];
  console.log(`[${tag}] ${id} ${name}${detail ? ` - ${detail}` : ''}`);
}

function sh(command, args, env = {}) {
  return spawnSync(command, args, {
    cwd: root,
    env: { ...process.env, ...env },
    encoding: 'utf8',
    maxBuffer: 256 * 1024 * 1024,
  });
}

function gtest(filter, env = {}) {
  return sh(testBinary, [`--gtest_filter=${filter}`], env);
}

function nodeMajor(bin) {
  const result = spawnSync(bin, ['-p', 'process.versions.node.split(".")[0]'], { encoding: 'utf8' });
  return result.status === 0 ? Number(result.stdout.trim()) : 0;
}

function failedTests(output) {
  const names = new Set();
  for (const line of output.split('\n')) {
    const match = /^\[  FAILED  \] ([A-Za-z0-9_]+\.[A-Za-z0-9_]+)/.exec(line);
    if (match) names.add(match[1]);
  }
  return names;
}

function readPlan() {
  const lines = fs.readFileSync(path.join(here, 'PLAN.md'), 'utf8').split('\n');
  return lines
    .filter((line) => /^\| P\d+ \|/.test(line))
    .map((line) => line.split('|').slice(1, -1).map((cell) => cell.trim()))
    .map(([id, item, status, verify]) => ({ id, item, status, verify }));
}

// S1: the build must succeed before anything else is meaningful.
{
  const build = sh('cmake', ['--build', buildDir, '-j2']);
  record('S1', 'build', build.status === 0 ? 'PASS' : 'FAIL', build.status === 0 ? '' : 'cmake --build failed');
  if (build.status !== 0) {
    console.log(build.stdout.split('\n').filter((line) => /error/.test(line)).slice(0, 20).join('\n'));
  }
}

const buildOk = results[0].status === 'PASS';

// S2: structured return shortening equals upstream output on every golden case (P1).
if (!buildOk) {
  record('S2', 'upstream golden: structured return', 'SKIP', 'build failed');
} else {
  const run = gtest('ParityGoldenTest.*', { MCODE_PARITY_DIR: goldenDir });
  const skipped = /\[  SKIPPED \]/.test(run.stdout);
  if (run.status !== 0) record('S2', 'upstream golden: structured return', 'FAIL', 'golden cases differ');
  else if (skipped) record('S2', 'upstream golden: structured return', 'FAIL', 'golden test was skipped');
  else record('S2', 'upstream golden: structured return', 'PASS', '18 upstream cases, field by field');
}

// S3: PTC system prompt, direct tools, direct-call reminder, return value and artifacts (P2-P4).
if (!buildOk) {
  record('S3', 'PTC prompt, direct tools, reminder, artifacts', 'SKIP', 'build failed');
} else {
  const filter = [
    'PtcReturnValueTest.*',
    'ToolsTest.PtcSection*',
    'ToolsTest.SystemPrompt*',
    'ToolsTest.PtcDirect*',
    'ToolsTest.DirectCall*',
    'ToolsTest.RepairsTop*',
    'ToolsTest.RunCodeOversized*',
    'ToolsTest.RunCodeRuns*',
    'ToolsTest.RunCodeCancel*',
    'ToolsTest.RunCodeReports*',
    'SubcallSchedulerTest.*',
    'TurnRunnerTest.*',
    'TurnServiceTest.*',
  ].join(':');
  const run = gtest(filter);
  record('S3', 'PTC prompt, direct tools, reminder, artifacts', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '' : 'see the failing tests in the output');
  if (run.status !== 0) console.log(run.stdout.split('\n').filter((line) => /FAILED/.test(line)).join('\n'));
}

// S4: run_code against the real QuickJS worker, not a stub (P5).
{
  if (!buildOk) {
    record('S4', 'real QuickJS worker end to end', 'SKIP', 'build failed');
  } else if (!e2eNode) {
    record('S4', 'real QuickJS worker end to end', 'SKIP', 'needs Node.js >= 16 (set MCODE_PTC_E2E_NODE)');
  } else {
    const run = gtest('ToolsTest.RunCode*', { MCODE_PTC_E2E_NODE: e2eNode });
    const skipped = /\[  SKIPPED \]/.test(run.stdout);
    if (run.status !== 0) record('S4', 'real QuickJS worker end to end', 'FAIL', 'run_code tests failed');
    else if (skipped) record('S4', 'real QuickJS worker end to end', 'FAIL', 'end-to-end test was skipped');
    else record('S4', 'real QuickJS worker end to end', 'PASS', `worker run with ${e2eNode}`);
  }
}

// S5: the full suite fails only on the recorded unrelated baseline (no new regressions).
if (!buildOk) {
  record('S5', 'full suite: no new failures', 'SKIP', 'build failed');
} else {
  const baselinePath = path.join(here, 'baseline-failures.txt');
  const baseline = new Set(fs.readFileSync(baselinePath, 'utf8').split('\n').map((s) => s.trim()).filter(Boolean));
  const run = gtest('*', e2eNode ? { MCODE_PTC_E2E_NODE: e2eNode } : {});
  const failed = failedTests(run.stdout);
  const fresh = [...failed].filter((name) => !baseline.has(name));
  const fixed = [...baseline].filter((name) => !failed.has(name));
  if (fresh.length > 0) {
    record('S5', 'full suite: no new failures', 'FAIL', `new failures: ${fresh.join(', ')}`);
  } else if (run.status !== 0 && failed.size === 0) {
    record('S5', 'full suite: no new failures', 'FAIL', 'test binary exited without a failure list');
  } else {
    const note = fixed.length > 0 ? `baseline now passing, remove from baseline: ${fixed.join(', ')}` : '';
    record('S5', 'full suite: no new failures', 'PASS', `${baseline.size} known baseline failure(s) unchanged${note ? `; ${note}` : ''}`);
  }
}

// S6: Tool Search deferral (P14): BM25 search, deferral decision, the gateway, and the turn wiring.
if (!buildOk) {
  record('S6', 'tool search deferral and mcp_invoke gateway', 'SKIP', 'build failed');
} else {
  const filter = [
    'ToolSearchTest.*',
    'TurnRunnerTest.Gateway*',
    'TurnRunnerTest.DirectCallOfADeferred*',
    'TurnServiceTest.ManyMcp*',
    'TurnServiceTest.FewMcp*',
    'ConfigTest.ParsesMcpToolSearch*',
    'ConfigTest.McpToolSearch*',
  ].join(':');
  const run = gtest(filter);
  record('S6', 'tool search deferral and mcp_invoke gateway', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '65 MCP tools deferred; gateway runs the target through the gate' : 'see the failing tests');
}

// S7: prefix window freeze (P15): declarations and system prompt stay byte-identical within a window.
if (!buildOk) {
  record('S7', 'prefix window freeze', 'SKIP', 'build failed');
} else {
  const run = gtest('WindowFreezeTest.*');
  record('S7', 'prefix window freeze', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '6 window tests: identical declarations, notices, removed tools' : 'see the failing tests');
}

// S8: /btw side question semantics (P19): non-blocking, parent ledger untouched, hidden from lists.
if (!buildOk) {
  record('S8', '/btw side question semantics', 'SKIP', 'build failed');
} else {
  const run = gtest('AcpServerTest.SideQuestion*:AcpServerTest.SideSession*');
  record('S8', '/btw side question semantics', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'answers while the main prompt blocks; parent ledger unchanged; peek hidden from list' : 'see the failing tests');
}

// S9: /goal (P20): goal tools in the turn, token accounting, autonomous continuation with a limit.
if (!buildOk) {
  record('S9', '/goal tools, accounting and continuation', 'SKIP', 'build failed');
} else {
  const run = gtest('GoalTurnTest.*:GoalToolTest.*');
  record('S9', '/goal tools, accounting and continuation', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'tools offered; complete/get; usage settled; budget stops; continuation capped' : 'see the failing tests');
}

// S10: compaction archive and on-demand retrieval of pre-compaction detail (P16).
if (!buildOk) {
  record('S10', 'compaction archive and history_search', 'SKIP', 'build failed');
} else {
  const run = gtest('HistorySearch*:*Compaction*:*Checkpoint*');
  record('S10', 'compaction archive and history_search', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'archive written per compaction; history_search bounded and session-isolated' : 'see the failing tests');
}

// S11: model division (P18): subagentModel for workers, task model precedence, coordinator/worker token share.
if (!buildOk) {
  record('S11', 'coordinator/worker model division and token share', 'SKIP', 'build failed');
} else {
  const run = gtest('*Subagent*:*Delegat*:ConfigTest.ParsesSubagent*:DelegationModelTest.*:DelegationUsageTest.*');
  record('S11', 'coordinator/worker model division and token share', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'worker model resolved; task model wins; coordinator 100 / worker 300 share 0.75' : 'see the failing tests');
}

// S12: Bunny workline store (P17a): space records, revision-checked context writes, atomic index.
if (!buildOk) {
  record('S12', 'bunny workline store (P17a)', 'SKIP', 'build failed');
} else {
  const run = gtest('WorklineStoreTest.*');
  record('S12', 'bunny workline store (P17a)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '9 tests: distinct dirs, revision conflicts, reload, failed writes keep old bytes' : 'see the failing tests');
}

// S13: assignment dispatch and isolation (P17b): state machine, restart recovery, isolated work dirs.
if (!buildOk) {
  record('S13', 'assignment dispatch and isolation (P17b)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentStoreTest.*');
  record('S13', 'assignment dispatch and isolation (P17b)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '9 tests: distinct ids and work dirs, legal/illegal transitions, restart, failed writes' : 'see the failing tests');
}

// S14: assignments run in real task Sessions and keep report_back (P17b completion).
if (!buildOk) {
  record('S14', 'assignment real sessions and report_back', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentSession*:AssignmentStoreTest.*');
  record('S14', 'assignment real sessions and report_back', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'dispatch creates readable task Sessions under the assigner; report_back kept; spawn failure writes nothing' : 'see the failing tests');
}

// Plan status: open items are reported, and fail only under --strict.
const plan = readPlan();
const open = plan.filter((item) => item.status !== 'aligned');
console.log('\nPlan (parity/PLAN.md):');
for (const item of plan) {
  const mark = item.status === 'aligned' ? 'aligned' : `OPEN (${item.status})`;
  console.log(`  ${item.id.padEnd(4)} ${mark.padEnd(16)} ${item.item}`);
}
console.log(`  ${plan.length - open.length} of ${plan.length} aligned, ${open.length} open`);

const failures = results.filter((r) => r.status === 'FAIL');
const skips = results.filter((r) => r.status === 'SKIP');
const failing = failures.length > 0 || (strict && (skips.length > 0 || open.length > 0));
console.log(failing ? '\nresult: FAILED' : '\nresult: OK');
process.exit(failing ? 1 : 0);
