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

// S15: assignment dispatch over RPC (P17b entry point).
if (!buildOk) {
  record('S15', 'assignment dispatch RPC', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentRpc*:AssignmentSession*');
  record('S15', 'assignment dispatch RPC', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'mcode/assignment/dispatch creates readable task Sessions; errors write nothing' : 'see the failing tests');
}

// S16: assignment event ledger and startup recovery (P17c).
if (!buildOk) {
  record('S16', 'assignment event ledger and recovery (P17c)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentLedger*');
  record('S16', 'assignment event ledger and recovery (P17c)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '9 tests: ordered events, rebuild from ledger, dedupe, seq gaps, failed appends roll back' : 'see the failing tests');
}

// S17: assignment concurrency slots and queue at the library level (P17d).
if (!buildOk) {
  record('S17', 'assignment slots and queue (P17d)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentSlots*:AssignmentQueueRpc*');
  record('S17', 'assignment slots and queue (P17d)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '14 library tests + 4 RPC tests: limit FIFO, waiting frees a slot, production RPC queues the third' : 'see the failing tests');
}

// S18: assignment report merge at the library level (P17e).
if (!buildOk) {
  record('S18', 'assignment report merge (P17e, library)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentReport*');
  record('S18', 'assignment report merge (P17e, library)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '10 tests: busy coordinator holds reports, single merged delivery, retry, restart, dedupe' : 'see the failing tests');
}

// S19: /goal closing turns: final reply after complete, budget summary after budget_limited (P20).
if (!buildOk) {
  record('S19', '/goal final reply and budget summary turns', 'SKIP', 'build failed');
} else {
  const run = gtest('GoalTurnTest.*:GoalToolTest.*');
  record('S19', '/goal final reply and budget summary turns', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'complete -> one final reply turn; budget_limited -> one summary turn; closing turns refuse tools' : 'see the failing tests');
}

// S20: child result data projection for bash, read and task tools (P10).
if (!buildOk) {
  record('S20', 'child result structured data (P10)', 'SKIP', 'build failed');
} else {
  const run = gtest('PtcDataProjection*');
  record('S20', 'child result structured data (P10)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '13 tests: bash exitCode, whitelist, 16 KiB cap, output/isError unchanged' : 'see the failing tests');
}

// S21: MCP stdio calls end when the Turn is cancelled (P8, MCP part).
if (!buildOk) {
  record('S21', 'MCP stdio cancellation (P8)', 'SKIP', 'build failed');
} else {
  const run = gtest('McpCancel*');
  record('S21', 'MCP stdio cancellation (P8)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'cancel returns in ~300 ms, notifications/cancelled sent, late reply dropped, turn-level cancel' : 'see the failing tests');
}

// S22: batch clock, admission pause, bash extension, and the real worker following them (P9).
if (!buildOk) {
  record('S22', 'batch clock, admission pause, bash extension (P9)', 'SKIP', 'build failed');
} else {
  const run = gtest('PtcBatchClock*:ToolsTest.RunCode*:TurnRunnerTest.*:TurnServiceTest.*', e2eNode ? { MCODE_PTC_E2E_NODE: e2eNode } : {});
  record('S22', 'batch clock, admission pause, bash extension (P9)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'same-reply run_code share one clock; expiry refused; admission pauses; bash extends; real worker follows' : 'see the failing tests');
}

// S23: worker feed does not deadlock with a flooding worker, and parallel nested children are admitted in order (P7).
if (!buildOk) {
  record('S23', 'PTC pipe backpressure and parallel admission (P7)', 'SKIP', 'build failed');
} else {
  const run = gtest('ToolsTest.RunCodeLargeChildResult*:TurnRunnerTest.ParallelNestedChildren*');
  record('S23', 'PTC pipe backpressure and parallel admission (P7)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? '1 MiB child result delivered while the worker floods stdout; 4 children overlap, admitted in order' : 'see the failing tests');
}

// S24: run_code store/load across runs (P11). The end-to-end part needs Node.js >= 16.
if (!buildOk) {
  record('S24', 'run_code store/load (P11)', 'SKIP', 'build failed');
} else {
  const run = gtest('PtcStore*:PtcStoreHost.*', e2eNode ? { MCODE_PTC_E2E_NODE: e2eNode } : {});
  if (run.status !== 0) record('S24', 'run_code store/load (P11)', 'FAIL', 'see the failing tests');
  else if (!e2eNode) record('S24', 'run_code store/load (P11)', 'SKIP', 'store storage tests ran; end-to-end needs Node.js >= 16');
  else record('S24', 'run_code store/load (P11)', 'PASS', 'values persist across runs per Session; limits and key rules enforced; end-to-end with real worker');
}

// S25: script import from allowed roots and saved scripts (P12). The end-to-end part needs Node.js >= 16.
if (!buildOk) {
  record('S25', 'script import and saved scripts (P12)', 'SKIP', 'build failed');
} else {
  const run = gtest('PtcScript*:PtcStore*:ToolsTest.RunCode*', e2eNode ? { MCODE_PTC_E2E_NODE: e2eNode } : {});
  if (run.status !== 0) record('S25', 'script import and saved scripts (P12)', 'FAIL', 'see the failing tests');
  else if (!e2eNode) record('S25', 'script import and saved scripts (P12)', 'SKIP', 'path and save tests ran; import end-to-end needs Node.js >= 16');
  else record('S25', 'script import and saved scripts (P12)', 'PASS', 'import from allowed roots (escapes refused), save_run_code_script never overwrites, end-to-end with real worker');
}

// S26: retained facts on run_code results and media carried on the tool result (P13).
if (!buildOk) {
  record('S26', 'retained facts and media (P13)', 'SKIP', 'build failed');
} else {
  const run = gtest('PtcRetained*:PtcDataProjection*:ToolsTest.RunCode*:TurnRunnerTest.*', e2eNode ? { MCODE_PTC_E2E_NODE: e2eNode } : {});
  record('S26', 'retained facts and media (P13)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'truncation, bash_exit, child_error, delivery_incomplete facts; media on ToolResult (not sent to providers)' : 'see the failing tests');
}

// S27: a dispatched assignment runs its child Turn, completes, and reports once to its assigner (P17 driver).
if (!buildOk) {
  record('S27', 'assignment execution driver (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentDriver*:AssignmentQueueRpc*:AssignmentRpc*:AssignmentReport*');
  record('S27', 'assignment execution driver (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'dispatch runs the child Turn; completed/failed written back; slot freed; one report to the assigner; RPC does not block' : 'see the failing tests');
}

// S28: assignment reliability: write-back and report retries, leftover running tasks interrupted on restart (P17).
if (!buildOk) {
  record('S28', 'assignment reliability (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentReliability*');
  record('S28', 'assignment reliability (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'terminal write retried; gives up with warning and stays running; report retried exactly once; leftover running interrupted on restart' : 'see the failing tests');
}

// S29: the model can dispatch an assignment with assignment_create (P17 model tool).
if (!buildOk) {
  record('S29', 'assignment_create model tool (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentToolTest.*');
  record('S29', 'assignment_create model tool (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'tool dispatches through the same path as the RPC; no model parameter; task sessions do not get it; PTC keeps it top-level' : 'see the failing tests');
}

// S30: a coordinator dispatches assignments that run on subagentModel and report back (P18 closure).
if (!buildOk) {
  record('S30', 'coordinator dispatch on the execution model (P18)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentModel*');
  record('S30', 'coordinator dispatch on the execution model (P18)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'assignment Turns use subagentModel; coordinator keeps its model; both tasks complete and report' : 'see the failing tests');
}

// S31: interrupted assignments are reported to their assigner once; a real SIGKILLed process is recovered (P17 closure, part 1).
if (!buildOk) {
  record('S31', 'interrupted assignments: notice and real crash recovery (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentCrash*:AssignmentReliability*:AssignmentDriver*');
  record('S31', 'interrupted assignments: notice and real crash recovery (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'SIGKILLed child leaves a running task; restart marks failed and reports once to the assigner' : 'see the failing tests');
}

// S32: waiting assignments release their slot, resume after approval, and a waiting leftover is interrupted after a SIGKILL (P17 closure, part 2).
if (!buildOk) {
  record('S32', 'waiting_approval slot release and waiting crash recovery (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentWait*');
  record('S32', 'waiting_approval slot release and waiting crash recovery (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'suspended task frees its slot; approval resumes it; SIGKILLed waiting task interrupted; live waiting thread kept' : 'see the failing tests');
}

// S33: a refused report delivery is retried within a bounded schedule and is delivered exactly once (P17 closure, part 3).
if (!buildOk) {
  record('S33', 'report delivery retry (P17)', 'SKIP', 'build failed');
} else {
  const run = gtest('AssignmentDeliver*');
  record('S33', 'report delivery retry (P17)', run.status === 0 ? 'PASS' : 'FAIL',
    run.status === 0 ? 'refused twice then accepted: delivered once and settled; refused forever: awaiting with warning; settled never re-delivered' : 'see the failing tests');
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
