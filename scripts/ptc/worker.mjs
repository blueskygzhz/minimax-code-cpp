import { createInterface } from 'node:readline';
import { dirname, extname, isAbsolute, resolve, sep } from 'node:path';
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
  // Loads the Worker is parked on, by request id, until the host answers them.
  const pendingLoads = new Map();
  worker.on('message', (message) => {
    if (message.type === 'store_load') {
      pendingLoads.set(message.requestId, message.buffer);
      process.stdout.write(`${JSON.stringify({ type: 'store_load', requestId: message.requestId, key: message.key })}\n`);
      return;
    }
    // A module the program imports: the host checks the real path and reads the file (requestFromHost).
    if (message.type === 'script_load') {
      pendingLoads.set(message.requestId, message.buffer);
      process.stdout.write(`${JSON.stringify({ type: 'script_load', requestId: message.requestId, path: message.path })}\n`);
      return;
    }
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
      const message = JSON.parse(line);
      // The answer goes into the memory the parked Worker waits on; the Worker cannot receive it.
      if (message.type === 'store_answer') {
        answerStoreLoad(pendingLoads, message);
        return;
      }
      if (message.type === 'script_answer') {
        answerScriptRequest(pendingLoads, message);
        return;
      }
      if (message.type === 'stop') releaseStoreLoads(pendingLoads, STORE_LOAD_STOPPED);
      worker.postMessage(message);
    } catch (error) {
      process.stderr.write(`Invalid PTC host message: ${error.message}\n`);
    }
  });
  input.on('close', () => {
    releaseStoreLoads(pendingLoads, STORE_LOAD_STOPPED);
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
    if (message.type === 'wall_clock') {
      setWallClock(message);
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
// The Session's store as this program sees it; undefined when the program has no store.
let activeStore;
// The directories `import()` may read (canonical, from the host) and where a relative specifier
// from run_code starts; the last specifier the program wrote, named when a retried import is refused.
let activeScriptRoots = [];
let activeScriptWorkspace = resolve('.');
let activeLastRequested = '';
let activeRefusal;
let scriptRequestSeq = 0;

// Shared memory of one blocked `load` (upstream PTC_STORE_LOAD): two Int32 control words, the
// state and the bytes written, then the value's UTF-8 bytes from byte 8.
const STORE_LOAD_PENDING = 0;
const STORE_LOAD_READY = 1;
const STORE_LOAD_STOPPED = 2;
const STORE_LOAD_HEADER_BYTES = 8;
const STORE_LOAD_MISSING = -1;
const STORE_LOAD_CHANGED = -2;

// Shared memory of one host request for a module (upstream loadPtcScript): three Int32 control words,
// the state (as a store load), the bytes written and whether the answer is the module (1) or a
// refusal (0); then the UTF-8 answer from byte 12. A module's size is bounded by the host, so the
// buffer is allocated once for the largest answer.
const SCRIPT_ANSWER_HEADER_BYTES = 12;
const SCRIPT_MAX_BYTES = 256 * 1024;
const SCRIPT_REFUSAL_BYTES = 4 * 1024;

async function runProgram(message) {
  activeStopped = false;
  activeStopReason = undefined;
  activeComputeMs = 0;
  activeScriptRoots = Array.isArray(message.scriptRoots)
    ? message.scriptRoots.filter((root) => typeof root === 'string' && isAbsolute(root))
    : [];
  activeScriptWorkspace = typeof message.scriptWorkspace === 'string' && isAbsolute(message.scriptWorkspace)
    ? message.scriptWorkspace
    : resolve('.');
  activeLastRequested = '';
  activeRefusal = undefined;
  activeStore = message.storeIndex === undefined ? undefined : createStoreState(message);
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
    activeRuntime.setModuleLoader(loadScriptModule, normalizeScriptModule);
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
    if (activeStore) bindStore(activeContext, activeStore);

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
${activeStore ? storeSetup(activeStore.limits) : ''}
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
    activeStore = undefined;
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

// The Session's keys and sizes, plus what this program already wrote. Sizes track the store as it
// will be once the program's writes commit, so a `store` refused here is refused the same way on
// the host.
function createStoreState(message) {
  const limits = {
    maxKeyLength: 256,
    maxValueBytes: 1024 * 1024,
    maxKeys: 200,
    maxTotalBytes: 16 * 1024 * 1024,
    ...(message.storeLimits ?? {}),
  };
  const sizes = new Map();
  let totalBytes = 0;
  for (const entry of message.storeIndex) {
    sizes.set(entry.key, entry.bytes);
    totalBytes += entry.bytes;
  }
  return { limits, sizes, totalBytes, staged: new Map(), loads: 0, rejected: 0, requestSeq: 0 };
}

// The host side of `store` and `load`: each callback is one guest call into this program's state.
// A callback that throws becomes a catchable guest error, the same as a refused tool call.
function bindStore(context, state) {
  const setGlobal = (name, fn) => {
    context.setProp(context.global, name, fn);
    fn.dispose();
  };
  setGlobal('__ptcCountLoad', context.newFunction('__ptcCountLoad', () => {
    state.loads += 1;
    reportStoreCounts(state);
  }));
  setGlobal('__ptcCountRejected', context.newFunction('__ptcCountRejected', () => {
    state.rejected += 1;
    reportStoreCounts(state);
  }));
  setGlobal('__ptcStoreWrite', context.newFunction('__ptcStoreWrite', (keyHandle, valueHandle, descHandle) => {
    if (context.typeof(keyHandle) !== 'string' || context.typeof(valueHandle) !== 'string') {
      throw new Error('PTC store key and value must be strings.');
    }
    const desc = context.typeof(descHandle) === 'string' ? context.getString(descHandle) : undefined;
    storeWrite(state, context.getString(keyHandle), context.getString(valueHandle), desc);
  }));
  setGlobal('__ptcLoadValue', context.newFunction('__ptcLoadValue', (keyHandle) => {
    if (context.typeof(keyHandle) !== 'string') throw new Error('PTC load key must be a string.');
    const json = loadValue(state, context.getString(keyHandle));
    return json === undefined ? context.undefined : context.newString(json);
  }));
}

// Upstream storeCounts: absolute numbers, sent as the calls happen, so a stopped program still
// reports what it did.
function reportStoreCounts(state) {
  parentPort.postMessage({ type: 'store_count', loads: state.loads, rejected: state.rejected });
}

// One `store` that passed the guest's own checks. Refusals are thrown here; the limit texts match
// the host's, so a refused write reads the same wherever it is refused.
function storeWrite(state, key, valueJson, desc) {
  const { limits } = state;
  const bytes = Buffer.byteLength(valueJson, 'utf8');
  if (bytes > limits.maxValueBytes) {
    throw new Error(`PTC stored value is ${bytes} bytes, over the ${limits.maxValueBytes}-byte limit; store a smaller value.`);
  }
  const previous = state.sizes.get(key);
  if (previous === undefined && state.sizes.size >= limits.maxKeys) {
    throw new Error(`PTC store holds at most ${limits.maxKeys} keys; overwrite a key that is already stored instead.`);
  }
  const totalBytes = state.totalBytes - (previous ?? 0) + bytes;
  if (totalBytes > limits.maxTotalBytes) {
    throw new Error(`PTC store would hold more than ${limits.maxTotalBytes} bytes; store a smaller value or overwrite a key that is already stored.`);
  }
  state.sizes.set(key, bytes);
  state.totalBytes = totalBytes;
  state.staged.set(key, valueJson);
  parentPort.postMessage({
    type: 'store_write',
    key,
    valueJson,
    ...(desc === undefined ? {} : { desc }),
  });
}

// Upstream loadValue: what this program wrote is read back first; a key the Session never stored
// is undefined without a host call; any other key is fetched from the host.
function loadValue(state, key) {
  const staged = state.staged.get(key);
  if (staged !== undefined) return staged;
  const bytes = state.sizes.get(key);
  if (bytes === undefined) return undefined;
  const buffer = new SharedArrayBuffer(STORE_LOAD_HEADER_BYTES + bytes);
  const control = new Int32Array(buffer, 0, 2);
  state.requestSeq += 1;
  const parkedAt = performance.now();
  parentPort.postMessage({ type: 'store_load', requestId: `store-${state.requestSeq}`, key, buffer });
  // The guest is blocked here until the host writes the answer. The wait wakes every 50 ms.
  while (Atomics.load(control, 0) === STORE_LOAD_PENDING) {
    Atomics.wait(control, 0, STORE_LOAD_PENDING, 50);
  }
  // The time spent waiting for the host is not guest compute.
  if (activeComputeStartedAt !== undefined) activeComputeStartedAt += performance.now() - parkedAt;
  if (Atomics.load(control, 0) === STORE_LOAD_STOPPED) {
    throw new Error('PTC execution stopped while loading a stored value.');
  }
  const written = Atomics.load(control, 1);
  if (written === STORE_LOAD_MISSING) return undefined;
  if (written < 0) throw new Error('PTC stored value changed while loading; run the program again.');
  return Buffer.from(buffer, STORE_LOAD_HEADER_BYTES, written).toString('utf8');
}

// The guest-visible `store` and `load` (upstream STORE_SETUP). Both are synchronous; `store` encodes
// with the same rule as a return value, and a refusal is counted once, by the guest's own catch.
function storeSetup(limits) {
  const keyMessage = (fn) =>
    `PTC ${fn} key must be a string of 1 to ${limits.maxKeyLength} characters.`;
  return `
const __ptcStoreSink = globalThis.__ptcStoreWrite;
const __ptcLoadSink = globalThis.__ptcLoadValue;
const __ptcCountLoadSink = globalThis.__ptcCountLoad;
const __ptcCountRejectedSink = globalThis.__ptcCountRejected;
const __ptcStoreKey = (key, fn) => {
  if (typeof key !== "string" || key.length === 0 || key.length > ${limits.maxKeyLength}) {
    throw new TypeError(fn === "load" ? ${JSON.stringify(keyMessage('load'))} : ${JSON.stringify(keyMessage('store'))});
  }
  return key;
};
globalThis.store = (key, value, desc) => {
  try {
    __ptcStoreKey(key, "store");
    if (value === undefined) {
      throw new TypeError("PTC store cannot delete a key: store(key, undefined) is not supported.");
    }
    if (desc !== undefined && typeof desc !== "string") {
      throw new TypeError("PTC store desc must be a string.");
    }
    const encoded = __ptcToJsonData(value, "PTC stored value is");
    if (encoded.value === __ptcSkipped) {
      throw new TypeError("PTC stored value is not JSON-serializable at $: a function is not JSON data");
    }
    if (encoded.value === __ptcUndefined) {
      throw new TypeError("PTC store cannot delete a key: this value encodes to undefined, e.g. its toJSON returned undefined.");
    }
    __ptcStoreSink(key, __ptcJsonStringify(encoded.value), desc);
  } catch (error) {
    __ptcCountRejectedSink();
    throw error;
  }
};
globalThis.load = (key) => {
  __ptcCountLoadSink();
  try {
    __ptcStoreKey(key, "load");
    const json = __ptcLoadSink(key);
    return json === undefined ? undefined : __ptcJsonParse(json);
  } catch (error) {
    __ptcCountRejectedSink();
    throw error;
  }
};
delete globalThis.__ptcStoreWrite;
delete globalThis.__ptcLoadValue;
delete globalThis.__ptcCountLoad;
delete globalThis.__ptcCountRejected;
`;
}

// The host answered one blocked load: its value (or the missing marker) goes into the shared memory
// the Worker waits on, and the wait is released.
function answerStoreLoad(pending, message) {
  const buffer = pending.get(message.requestId);
  if (!buffer) return;
  pending.delete(message.requestId);
  const control = new Int32Array(buffer, 0, 2);
  let written = STORE_LOAD_MISSING;
  if (message.found === true && typeof message.valueJson === 'string') {
    const encoded = Buffer.from(message.valueJson, 'utf8');
    if (encoded.byteLength <= buffer.byteLength - STORE_LOAD_HEADER_BYTES) {
      new Uint8Array(buffer, STORE_LOAD_HEADER_BYTES, encoded.byteLength).set(encoded);
      written = encoded.byteLength;
    } else {
      written = STORE_LOAD_CHANGED;
    }
  }
  Atomics.store(control, 1, written);
  Atomics.store(control, 0, STORE_LOAD_READY);
  Atomics.notify(control, 0);
}

// Releases every parked load with `state` (a stop), so no Worker thread waits on an answer that
// will not come.
function releaseStoreLoads(pending, state) {
  for (const buffer of pending.values()) {
    const control = new Int32Array(buffer, 0, 2);
    Atomics.store(control, 0, state);
    Atomics.notify(control, 0);
  }
  pending.clear();
}

// The host's answer to one module request: the source, or a refusal, goes into the memory the parked
// Worker waits on.
function answerScriptRequest(pending, message) {
  const buffer = pending.get(message.requestId);
  if (!buffer) return;
  pending.delete(message.requestId);
  const control = new Int32Array(buffer, 0, 3);
  const capacity = buffer.byteLength - SCRIPT_ANSWER_HEADER_BYTES;
  let ok = message.ok === true;
  let encoded = Buffer.from(typeof message.text === 'string' ? message.text : '', 'utf8');
  if (encoded.byteLength > capacity) {
    ok = false;
    encoded = Buffer.from('PTC script answer is larger than the module limit.', 'utf8');
  }
  new Uint8Array(buffer, SCRIPT_ANSWER_HEADER_BYTES, encoded.byteLength).set(encoded);
  Atomics.store(control, 1, encoded.byteLength);
  Atomics.store(control, 2, ok ? 1 : 0);
  Atomics.store(control, 0, STORE_LOAD_READY);
  Atomics.notify(control, 0);
}

// Module loading (upstream installPtcScriptModuleLoader). QuickJS asks the normalizer for the name of
// each import, then the loader for its source. The normalizer resolves the specifier lexically and
// refuses what the host would always refuse; the host then follows symlinks, checks the real path
// against the allowed directories and reads the file. Both run inside the compute budget.
const SCRIPT_EXTENSIONS = new Set(['.mjs', '.js']);

function normalizeScriptModule(base, requested) {
  try {
    activeRefusal = undefined;
    return measureCompute(() => normalizeScriptSpecifier(base, requested));
  } catch (error) {
    // QuickJS retries the load with an empty name, and its error would replace this one.
    activeRefusal = error;
    throw error;
  }
}

function normalizeScriptSpecifier(base, requested) {
  const specifier = String(requested).trim();
  if (!specifier) throw scriptRefusal('run_code script specifier is empty.');
  activeLastRequested = specifier;
  if (/^(?:\\\\|\/\/)/.test(specifier)) {
    throw scriptRefusal(`run_code scripts cannot import the UNC path ${specifier}; only local file paths are supported.`);
  }
  if (/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(specifier)) {
    throw scriptRefusal(`run_code scripts cannot import ${specifier}; only file paths are supported.`);
  }
  const pathLike = isAbsolute(specifier) || specifier.includes('/') || specifier.includes('\\') ||
    SCRIPT_EXTENSIONS.has(extname(specifier).toLowerCase());
  if (!pathLike) {
    throw scriptRefusal(`run_code scripts cannot import the bare module name ${specifier}; use a file path.`);
  }
  // A module's own name is its absolute path; the program's is run_code.js, so it starts at the workspace.
  const baseDirectory = isAbsolute(base) ? dirname(base) : activeScriptWorkspace;
  const resolved = resolve(baseDirectory, specifier);
  if (!activeScriptRoots.some((root) => isWithinDirectory(root, resolved))) {
    throw scriptRefusal(`run_code script is outside the allowed directories: ${resolved}.`);
  }
  return resolved;
}

function loadScriptModule(moduleName) {
  return measureCompute(() => {
    // QuickJS asks again with an empty name after a refused import; that is the same attempt, so it
    // gets the refusal the normalizer gave, or else one that names what the program wrote.
    if (!moduleName.trim()) {
      throw activeRefusal ?? scriptRefusal(`run_code script import was refused: ${activeLastRequested || 'an unnamed module'}.`);
    }
    return requestFromHost('script_load', { path: moduleName }, SCRIPT_MAX_BYTES + SCRIPT_REFUSAL_BYTES);
  });
}

// Parks the Worker until the host answers, the same wait a store load uses. Unlike a store load the
// wait is not subtracted from the compute clock: an import costs its host read too.
function requestFromHost(type, fields, capacity) {
  scriptRequestSeq += 1;
  const requestId = `script-${scriptRequestSeq}`;
  const buffer = new SharedArrayBuffer(SCRIPT_ANSWER_HEADER_BYTES + capacity);
  const control = new Int32Array(buffer, 0, 3);
  parentPort.postMessage({ type, requestId, buffer, ...fields });
  while (Atomics.load(control, 0) === STORE_LOAD_PENDING) {
    Atomics.wait(control, 0, STORE_LOAD_PENDING, 50);
  }
  if (Atomics.load(control, 0) === STORE_LOAD_STOPPED) {
    throw new Error('PTC execution stopped while loading a script.');
  }
  const written = Atomics.load(control, 1);
  const text = Buffer.from(buffer, SCRIPT_ANSWER_HEADER_BYTES, written).toString('utf8');
  if (Atomics.load(control, 2) !== 1) throw new Error(text);
  return text;
}

// Every refusal the worker raises names the allowed directories, as the host's refusals do.
function scriptRefusal(reason) {
  return new Error(activeScriptRoots.length > 0
    ? `${reason} Allowed directories: ${activeScriptRoots.join(', ')}.`
    : reason);
}

function isWithinDirectory(directory, candidate) {
  const prefix = directory.endsWith(sep) ? directory : directory + sep;
  return candidate === directory || candidate.startsWith(prefix);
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

// The host moved the program clock (a bash child extended it, or an admission holds it still).
// `paused` stops the clock until the next message; otherwise `remainingMs` is the time left.
function setWallClock(message) {
  if (!activeProgram || activeStopped) return;
  clearTimeout(wallTimer);
  if (message.paused === true) {
    activeDeadline = Number.POSITIVE_INFINITY;
    return;
  }
  const remainingMs = Number.isFinite(message.remainingMs) ? Math.max(0, message.remainingMs) : 0;
  activeDeadline = Date.now() + remainingMs;
  wallTimer = setTimeout(() => stopProgram('wall_clock_exceeded'), Math.max(1, remainingMs));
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
