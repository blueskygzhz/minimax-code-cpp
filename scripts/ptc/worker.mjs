import { createInterface } from 'node:readline';
import { Worker, isMainThread, parentPort, workerData } from 'node:worker_threads';
import { fileURLToPath } from 'node:url';

const nodeMajor = Number(process.versions.node.split('.')[0]);
if (!Number.isInteger(nodeMajor) || nodeMajor < 16) {
  process.stderr.write('PTC requires Node.js 16 or newer.\n');
  process.exit(78);
}

if (isMainThread) {
  const worker = new Worker(new URL(import.meta.url), { workerData: { ptcGuest: true } });
  let finished = false;
  worker.on('message', (message) => {
    process.stdout.write(`${JSON.stringify(message)}\n`);
    if (message.type === 'completed' || message.type === 'failed') {
      finished = true;
      worker.terminate();
    }
  });
  worker.on('error', (error) => {
    if (!finished) {
      process.stdout.write(`${JSON.stringify({
        type: 'failed',
        error: { code: 'worker_error', message: error.message },
      })}\n`);
    }
  });
  worker.on('exit', (code) => {
    if (!finished && code !== 0) {
      process.stdout.write(`${JSON.stringify({
        type: 'failed',
        error: { code: 'worker_exit', message: `PTC worker exited with code ${code}.` },
      })}\n`);
    }
    process.exitCode = finished ? 0 : (code || 1);
  });

  const input = createInterface({ input: process.stdin, crlfDelay: Infinity });
  input.on('line', (line) => {
    try {
      worker.postMessage(JSON.parse(line));
    } catch (error) {
      process.stderr.write(`Invalid PTC host message: ${error.message}\n`);
    }
  });
  input.on('close', () => {
    if (!finished) worker.postMessage({ type: 'stop' });
  });
} else if (workerData?.ptcGuest && parentPort) {
  parentPort.postMessage({ type: 'ready' });
  parentPort.on('message', (message) => {
    if (message.type === 'start' && !activeProgram) {
      activeProgram = runProgram(message);
      return;
    }
    if (message.type === 'tool_result') {
      settleToolResult(message);
      return;
    }
    if (message.type === 'stop') stopProgram(message.reason || 'cancelled');
  });
}

let activeProgram;
let activeContext;
let activeRuntime;
let activeStopped = false;
let activeStopReason;
let activeComputeMs = 0;
let activeComputeStartedAt;
let activeDeadline = 0;
let activeMaxComputeMs = 1_000;
let activeMaxToolCalls = 100;
let nextCallId = 0;
const pendingCalls = new Map();
let wallTimer;
let consoleBytes = 0;
let consoleStopped = false;

async function runProgram(message) {
  activeStopped = false;
  activeStopReason = undefined;
  activeComputeMs = 0;
  activeDeadline = Date.now() + boundedNumber(message.limits?.maxWallClockMs, 120_000, 3_600_000);
  activeMaxComputeMs = boundedNumber(message.limits?.maxComputeMs, 1_000, 60_000);
  activeMaxToolCalls = boundedNumber(message.limits?.maxToolCalls, 100, 10_000);
  nextCallId = 0;
  pendingCalls.clear();
  consoleBytes = 0;
  consoleStopped = false;
  wallTimer = setTimeout(() => stopProgram('wall_clock_exceeded'), Math.max(1, activeDeadline - Date.now()));

  try {
    const { getQuickJS } = await import('quickjs-emscripten');
    const quickJs = await getQuickJS();
    activeRuntime = quickJs.newRuntime();
    activeContext = activeRuntime.newContext();
    activeRuntime.setMemoryLimit(boundedNumber(message.limits?.maxHeapBytes, 64 * 1024 * 1024, 64 * 1024 * 1024));
    activeRuntime.setInterruptHandler(() =>
      activeStopped || Date.now() >= activeDeadline || currentComputeMs() >= activeMaxComputeMs,
    );

    const callback = activeContext.newFunction('__ptcCall', (nameHandle, argsHandle) => {
      const name = activeContext.getString(nameHandle);
      const argsJson = activeContext.getString(argsHandle);
      if (!message.toolNames.includes(name)) throw new Error(`Tool is not available to PTC: ${name}`);
      if (activeStopped) throw new Error('PTC execution stopped.');
      const requestId = `ptc-${++nextCallId}`;
      const deferred = activeContext.newPromise();
      pendingCalls.set(requestId, deferred);
      if (nextCallId > activeMaxToolCalls) {
        queueMicrotask(() => settleToolResult({
          type: 'tool_result',
          requestId,
          resultJson: JSON.stringify({
            status: 'failed',
            isError: true,
            data: {},
            truncation: { truncated: 'unknown' },
            error: {
              code: 'PTC_TOOL_CALL_LIMIT_EXCEEDED',
              message: `PTC refused this call after reaching the ${activeMaxToolCalls}-call limit; it was not executed.`,
              toolCallId: requestId,
            },
          }),
        }));
      } else {
        parentPort.postMessage({ type: 'tool_call', requestId, name, argsJson });
      }
      return deferred.handle;
    });
    activeContext.setProp(activeContext.global, '__ptcCall', callback);
    callback.dispose();

    const consoleCallback = activeContext.newFunction('__ptcConsole', (lineHandle) => {
      if (consoleStopped || activeStopped) return;
      const line = activeContext.typeof(lineHandle) === 'string'
        ? activeContext.getString(lineHandle)
        : '[PTC dropped a console line that was not a string]';
      const bytes = Buffer.byteLength(`${line}\n`, 'utf8');
      if (consoleBytes + bytes > 16 * 1024) {
        consoleStopped = true;
        const remaining = Math.max(0, 16 * 1024 - consoleBytes);
        const clipped = Buffer.from(`${line}\n`).subarray(0, remaining).toString('utf8');
        parentPort.postMessage({ type: 'console', text: clipped, truncated: true });
        return;
      }
      consoleBytes += bytes;
      parentPort.postMessage({ type: 'console', text: `${line}\n` });
    });
    activeContext.setProp(activeContext.global, '__ptcConsole', consoleCallback);
    consoleCallback.dispose();

    const setup = `
const __ptcJsonStringify = JSON.stringify;
const __ptcJsonParse = JSON.parse;
const __ptcTools = Object.create(null);
const __ptcUnsafeKeys = new Set(['__proto__', 'constructor', 'prototype']);
const __ptcUndefined = Symbol('undefined');
const __ptcSkipped = Symbol('skipped');
const __ptcIdentifier = /^[A-Za-z_$][A-Za-z0-9_$]*$/;
const __ptcMaxDepth = 100;
const __ptcMaxReportedDrops = 5;
const __ptcChildPath = (path, key) => typeof key === 'number'
  ? path + '[' + key + ']'
  : __ptcIdentifier.test(key) ? path + '.' + key : path + '[' + __ptcJsonStringify(key) + ']';
const __ptcUnsupported = (value) => {
  if (value instanceof Map) return 'Map is not JSON data; convert it with Object.fromEntries(map)';
  if (value instanceof Set) return 'Set is not JSON data; convert it with Array.from(set)';
  if (value instanceof Promise) return 'a Promise is not JSON data; await it first';
  let name = 'Object';
  try {
    const candidate = Object.getPrototypeOf(value)?.constructor?.name;
    if (typeof candidate === 'string' && candidate) name = candidate;
  } catch {}
  return name + ' instance is not JSON data; use plain objects and arrays';
};
const __ptcToJsonData = (root, label) => {
  const seen = new Set();
  const dropped = [];
  let droppedCount = 0;
  const fail = (path, reason) => {
    throw new TypeError(label + ' not JSON-serializable at ' + path + ': ' + reason);
  };
  const visit = (key, input, path, depth) => {
    let value = input;
    if ((typeof value === 'object' && value !== null) || typeof value === 'bigint') {
      const toJSON = value.toJSON;
      if (typeof toJSON === 'function') value = toJSON.call(value, String(key));
    }
    if (value === null || typeof value === 'string' || typeof value === 'boolean') return value;
    if (typeof value === 'number') return Number.isFinite(value) ? value : null;
    if (value === undefined) return __ptcUndefined;
    if (typeof value === 'function' || typeof value === 'symbol') return __ptcSkipped;
    if (typeof value === 'bigint') fail(path, 'BigInt is not JSON data; convert it with String() or Number()');
    if (value instanceof Number) return visit(key, Number(value), path, depth);
    if (value instanceof String) return String(value);
    if (value instanceof Boolean) return value.valueOf();
    if (depth >= __ptcMaxDepth) fail(path, 'nesting is deeper than ' + __ptcMaxDepth + ' levels');
    if (seen.has(value)) fail(path, 'circular reference');
    seen.add(value);
    let output;
    if (Array.isArray(value)) {
      output = [];
      for (let index = 0; index < value.length; index += 1) {
        const item = visit(index, value[index], __ptcChildPath(path, index), depth + 1);
        output.push(typeof item === 'symbol' ? null : item);
      }
    } else {
      const prototype = Object.getPrototypeOf(value);
      if (prototype !== Object.prototype && prototype !== null) fail(path, __ptcUnsupported(value));
      output = {};
      for (const name of Object.keys(value)) {
        const childPath = __ptcChildPath(path, name);
        if (__ptcUnsafeKeys.has(name)) fail(childPath, 'unsafe property name');
        const item = visit(name, value[name], childPath, depth + 1);
        if (item === __ptcUndefined) {
          droppedCount += 1;
          if (dropped.length < __ptcMaxReportedDrops) dropped.push(childPath);
          continue;
        }
        if (item === __ptcSkipped) continue;
        output[name] = item;
      }
    }
    seen.delete(value);
    return output;
  };
  return { value: visit('', root, '$', 0), dropped, droppedCount };
};
const __ptcEncodeArgs = (args = {}) => {
  if (args === null || typeof args !== 'object' || Array.isArray(args)) {
    throw new TypeError('PTC tool arguments must be an object.');
  }
  const encoded = __ptcToJsonData(args, 'PTC tool arguments are');
  if (encoded.value === null || typeof encoded.value !== 'object' || Array.isArray(encoded.value)) {
    throw new TypeError('PTC tool arguments must be an object.');
  }
  return __ptcJsonStringify(encoded.value);
};
const __ptcEncodeResult = (value) => {
  if (value === undefined) return { json: undefined, dropped: [], droppedCount: 0 };
  const encoded = __ptcToJsonData(value, 'PTC return value is');
  if (encoded.value === __ptcUndefined) return { json: undefined, dropped: [], droppedCount: 0 };
  if (encoded.value === __ptcSkipped) {
    throw new TypeError('PTC return value is not JSON-serializable at $: a function is not JSON data');
  }
  return {
    json: __ptcJsonStringify(encoded.value),
    dropped: encoded.dropped,
    droppedCount: encoded.droppedCount,
  };
};
const __ptcConsoleSink = globalThis.__ptcConsole;
const __ptcFormat = (value) => {
  if (typeof value === 'string') return value;
  if (value instanceof Error) return value.name + ': ' + value.message;
  try { const json = __ptcJsonStringify(value); if (json !== undefined) return json; } catch {}
  try { return String(value); } catch { return '[unprintable]'; }
};
const __ptcLog = (...args) => __ptcConsoleSink(args.map(__ptcFormat).join(' '));
${message.toolNames.map((name) => `Object.defineProperty(__ptcTools, ${JSON.stringify(name)}, { enumerable: true, value: (args = {}) => __ptcCall(${JSON.stringify(name)}, __ptcEncodeArgs(args)) });`).join('\n')}
${(message.directOnlyToolNames ?? []).map((name) => `Object.defineProperty(__ptcTools, ${JSON.stringify(name)}, { enumerable: false, value: () => { throw new TypeError(${JSON.stringify(directOnlyToolMessage(name))}); } });`).join('\n')}
Object.freeze(__ptcTools);
globalThis.tools = __ptcTools;
globalThis.console = Object.freeze({ log: __ptcLog, info: __ptcLog, warn: __ptcLog, error: __ptcLog, debug: __ptcLog });
globalThis.text = __ptcLog;
globalThis.image = (value) => value;
delete globalThis.__ptcConsole;
delete globalThis.process;
delete globalThis.require;
delete globalThis.fetch;
delete globalThis.setTimeout;
delete globalThis.setInterval;
`;
    const setupHandle = evaluate(activeContext, setup, 'ptc_runtime.js');
    setupHandle.dispose();
    const programSource = '(async () => {\n' + message.code +
      '\n})().then((value) => __ptcEncodeResult(value))';
    const rootHandle = measureCompute(() => evaluate(activeContext, programSource, 'run_code.js'));
    const rootResult = activeContext.resolvePromise(rootHandle);
    rootHandle.dispose();
    pumpJobs();
    const settled = await rootResult;
    if ('error' in settled) {
      const error = describeGuestError(settled.error);
      settled.error.dispose();
      parentPort.postMessage({ type: 'failed', error: { code: failureCode(), message: failureMessage(error) } });
      return;
    }
    const jsonHandle = activeContext.getProp(settled.value, 'json');
    const valueJson = activeContext.dump(jsonHandle);
    jsonHandle.dispose();
    const droppedPathsHandle = activeContext.getProp(settled.value, 'dropped');
    const droppedPathsValue = activeContext.dump(droppedPathsHandle);
    droppedPathsHandle.dispose();
    const droppedCountHandle = activeContext.getProp(settled.value, 'droppedCount');
    const droppedCountValue = activeContext.dump(droppedCountHandle);
    droppedCountHandle.dispose();
    settled.value.dispose();
    if (typeof valueJson !== 'string' && valueJson !== undefined) {
      throw new Error('PTC returned a value that is not JSON text.');
    }
    const droppedUndefinedPaths = Array.isArray(droppedPathsValue)
      ? droppedPathsValue.filter((path) => typeof path === 'string').slice(0, 5)
      : [];
    const droppedUndefinedCount = Number.isSafeInteger(droppedCountValue) && droppedCountValue >= 0
      ? Math.max(droppedCountValue, droppedUndefinedPaths.length)
      : droppedUndefinedPaths.length;
    parentPort.postMessage({
      type: 'completed',
      ...(valueJson === undefined ? {} : { valueJson }),
      droppedUndefinedPaths,
      droppedUndefinedCount,
    });
  } catch (error) {
    parentPort.postMessage({
      type: 'failed',
      error: {
        code: failureCode(),
        message: failureMessage(scrubError(error instanceof Error ? error.message : String(error))),
      },
    });
  } finally {
    clearTimeout(wallTimer);
    for (const deferred of pendingCalls.values()) {
      try { if (deferred.alive) deferred.dispose(); } catch {}
    }
    pendingCalls.clear();
    try { activeContext?.dispose(); } catch {}
    try { activeRuntime?.dispose(); } catch {}
    activeContext = undefined;
    activeRuntime = undefined;
    activeProgram = undefined;
  }
}

function settleToolResult(message) {
  if (!activeContext || activeStopped) return;
  const deferred = pendingCalls.get(message.requestId);
  if (!deferred) return;
  pendingCalls.delete(message.requestId);
  if (typeof message.resultJson !== 'string') {
    const error = activeContext.newError(message.error?.message || 'PTC child tool failed.');
    deferred.reject(error);
    error.dispose();
    deferred.dispose();
    pumpJobs();
    return;
  }
  const text = activeContext.newString(message.resultJson);
  const parse = evaluate(activeContext, '__ptcJsonParse', 'ptc_runtime.js');
  const decoded = activeContext.callFunction(parse, activeContext.undefined, text);
  text.dispose();
  parse.dispose();
  if ('error' in decoded) {
    deferred.reject(decoded.error);
    decoded.error.dispose();
  } else {
    deferred.resolve(decoded.value);
    decoded.value.dispose();
  }
  deferred.dispose();
  pumpJobs();
}

function pumpJobs() {
  if (!activeRuntime || activeStopped) return;
  measureCompute(() => {
    const result = activeRuntime.executePendingJobs();
    if ('error' in result && result.error) result.error.dispose();
  });
}

function stopProgram(reason) {
  if (activeStopped) return;
  activeStopped = true;
  activeStopReason = reason === 'wall_clock_exceeded' ? reason : 'cancelled';
  const message = activeStopReason === 'wall_clock_exceeded'
    ? 'PTC stopped: wall_clock_exceeded.'
    : 'PTC execution was cancelled.';
  parentPort.postMessage({ type: 'failed', error: { code: activeStopReason, message } });
}

function failureCode() {
  if (activeStopReason) return activeStopReason;
  if (Date.now() >= activeDeadline) return 'wall_clock_exceeded';
  if (currentComputeMs() >= activeMaxComputeMs) return 'compute_budget_exceeded';
  return 'guest_error';
}

// Upstream guestFailure: a compute-budget stop has its own fixed message.
function failureMessage(text) {
  return failureCode() === 'compute_budget_exceeded'
    ? 'PTC exceeded its JavaScript compute budget.'
    : text;
}

// Upstream run-code-tool.ts: a direct-only tool is a stub that names the reason.
function directOnlyToolMessage(name) {
  return `${name} 只能直接调用，不能在 run_code 里调用。Call ${name} as a top-level tool call outside run_code.`;
}

function evaluate(context, source, fileName) {
  const result = context.evalCode(source, fileName);
  if ('value' in result) return result.value;
  const message = describeGuestError(result.error);
  result.error.dispose();
  throw new Error(message);
}

function describeGuestError(handle) {
  try {
    const value = activeContext.dump(handle);
    if (value && typeof value === 'object' && typeof value.message === 'string') return value.message;
    return typeof value === 'string' ? value : JSON.stringify(value);
  } catch {
    return 'PTC guest execution failed.';
  }
}

function measureCompute(operation) {
  if (activeComputeStartedAt !== undefined) return operation();
  activeComputeStartedAt = performance.now();
  try {
    return operation();
  } finally {
    activeComputeMs += performance.now() - activeComputeStartedAt;
    activeComputeStartedAt = undefined;
  }
}

function currentComputeMs() {
  return activeComputeMs + (activeComputeStartedAt === undefined ? 0 : performance.now() - activeComputeStartedAt);
}

function boundedNumber(value, fallback, maximum) {
  return Number.isFinite(value) && value > 0 ? Math.min(Math.floor(value), maximum) : fallback;
}

function scrubError(message) {
  return message
    .replace(/file:\/\/[^\s)]+/g, 'run_code.js')
    .split('\n')
    .filter((line) => !line.includes('ptc_runtime.js') && !line.includes('__ptcEncodeResult'))
    .join('\n');
}
