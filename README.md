# minimax-code-cpp

A C++17 port of the headless core of [MiniMax Code](https://github.com/MiniMax-AI/minimax-code):

- the `exec` command and its versioned `ExecResult` contract (text / json / stream-json),
- the agent turn runner with retries, timeouts, step limits and the reply loop guard,
- the OpenAI-compatible and Anthropic-compatible model clients,
- the six core tools (`read`, `write`, `edit`, `bash`, `grep`, `glob`) and the permission gate,
- `agent-modules`: permission rules, plugin hooks, runaway guard, system reminders, context
  admission, skills, background tasks, MCP, session reports, cron and thread goals,
- `agent-extension`: the extension SPI and the adapters that install those modules into a Turn,
- `mcode acp`: the Agent Client Protocol server over stdio,
- `code-sdk`: a C++ client for the `mcode exec` stream contract,
- config.yaml, command hooks and the V2 session layout.

The source tree follows the package boundaries of the TypeScript repository; no file is a
mechanical translation of a TS module, but each directory has the same owner and contract.
See [NOTICE](NOTICE) for the exact upstream files that were ported.

Not included: the interactive TUI, the JavaScript plugin runtime, process sandboxing, OAuth
and managed accounts, cloud/browser tools, image/PDF/video prompt input, the advisor model and
the LLM permission classifier. An opt-in experimental PTC (`run_code`) path executes JavaScript
in an isolated QuickJS-WASM worker; it is not yet feature-equivalent to the TypeScript runtime.
The headless port also includes local sub-agents, default checkpoint compaction and an opt-in
reduced segment-compaction profile; these do not make the full desktop/runtime feature set
equivalent. Remaining differences are listed below.

## Layout

| C++ directory | TypeScript package | Responsibility |
| --- | --- | --- |
| `src/protocol/` | `@mavis/protocol` (`local.ts`, `runtime.ts`) | session/run enums, permission and hook enums, protocol error codes |
| `src/shared/` | `@mavis/shared` | strings, JSONL, UUIDs, the shared error model |
| `src/config/` | `@mavis/config` | data dir, `config.yaml` (subset), model roster, provider defaults |
| `src/agent-runtime/` | `@earendil-works/pi-ai` providers | SSE, HTTP transport, OpenAI and Anthropic clients, model resolution |
| `src/agent-core/` | `@mavis/agent-core` | turn runner, retry policy, reply loop guard, hooks, system prompt, tool contract |
| `src/agent-tools/` | `@mavis/agent-tools` | the six core tools, permission gate, sensitive-path rules, fs helpers |
| `src/local-runtime-v2/` | `@mavis/local-runtime-v2` | session store and the turn service behind one exec Run |
| `src/agent-modules/` | `@mavis/agent-modules` | permission, hooks, guard, reminders, context, skills, background tasks, MCP, reports, cron, goals |
| `src/agent-extension/` | `@mavis/agent-extension` | extension SPI (tool, step, turn, LLM-call hooks, reminders, prompt contributions) and the adapters |
| `src/acp/` | `@minimax-ai/code-acp` + `packages/tui/src/acp` | JSON-RPC framing, ACP vocabulary and the stdio agent server |
| `src/code-sdk/` | `@minimax-ai/code-sdk` | C++ client: argv builder, JSONL parser, process driver, Thread/Turn |
| `code-sdk-python/` | `@minimax-ai/code-sdk-python` | the reference Python client, shipped unchanged |
| `src/tui/` | `@minimax-ai/tui` | the exec CLI contract, invocation resolution, output encoders, exit codes |
| `tests/` | package tests | GoogleTest suites for each layer |

## Requirements

- CMake 3.16+ and a C++17 compiler with `<filesystem>` (GCC 9+ or Clang with libstdc++ 9+).
- OpenSSL 1.1 or newer (headers and `libssl`/`libcrypto`). cpp-httplib 0.18 needs `TLS_client_method`.
- Network access during configure: dependencies are downloaded with FetchContent
  (nlohmann/json, cpp-httplib, GoogleTest). Proxies from `https_proxy` are honored.
- For PTC (`run_code`): Node.js 16 or newer and `npm ci` at the repository root to install the
  pinned `quickjs-emscripten` worker dependency. The worker executable can be selected with
  `MINIMAX_NODE`; `MINIMAX_PTC_WORKER_SCRIPT` can override the worker script path.

## Build

Point the OpenSSL variables at a directory that contains `openssl/` headers only. Do not
pass a prefix such as `/usr/local` as the include directory if it contains another
C++ standard library tree.

```sh
cmake -S . -B build \
  -DOPENSSL_INCLUDE_DIR=/path/to/openssl/include \
  -DOPENSSL_SSL_LIBRARY=/path/to/libssl.so \
  -DOPENSSL_CRYPTO_LIBRARY=/path/to/libcrypto.so
cmake --build build -j
./build/mcode_tests
```

Two identical entry points are built: `minimax-code-cpp` and `mcode`.

## Usage

```sh
export MINIMAX_API_KEY=...
./build/mcode exec "list the Python files and summarize the entry point"
./build/mcode exec --cwd ./repo --model minimax/MiniMax-M4 --effort high "fix the build"
./build/mcode exec --session <id> "continue from before"
./build/mcode exec --continue --output-format json "add tests"
./build/mcode acp                    # Agent Client Protocol over stdio
```

`acp` speaks newline-delimited JSON-RPC 2.0 on stdio for one client connection. The surface
follows `packages/code-acp` and `packages/tui/src/acp`:

- Core: `initialize`, `authenticate`, `session/new|load|resume|fork|list|close`,
  `session/set_mode`, `session/set_model`, `session/set_config_option`, `session/prompt`,
  `session/cancel`.
- Updates: `agent_message_chunk`, `agent_thought_chunk`, `tool_call`, `tool_call_update`,
  `current_mode_update`, `current_model_update`, plus `user_message_chunk` when a Session is
  loaded.
- Extensions advertised in `initialize._meta["minimax-code/extensions"]`:
  `session/activate`, `mcode/session/activate`, `mcode/session/steer`, `mcode/session/btw`,
  `mcode/session/queue/{list,enqueue,update,delete,steer}`,
  `mcode/session/goal/{get,create,patch,clear}`, and
  `mcode/session/delegation/{get,stop,message,transcript}`. Goal methods are omitted when
  `config.yaml` sets `threadGoal: false`.
- Extension notifications (`mcode/session/current_session_update`, `queue_update`,
  `goal_update`, `delegation_update`) are sent only to a client that opts in through
  `_meta["minimax-code/extensions"]` in `initialize`, as in the reference.
- Thread Goal inside a Run (`src/local-runtime-v2/goal_turn.h`): while `threadGoal` is on, or the
  Session already has a goal, the model is offered `create_goal`, `get_goal` and `update_goal`
  (`status`: `complete` or `blocked`, optional `reason`). Every Turn's tokens (input, cache writes,
  cache reads, output) are charged to the Session's goal. An active goal that is not over its
  token budget starts another Turn of the same Run, with a hidden continuation message, until the
  goal is complete, blocked, paused, budget_limited or usage_limited. A Run stops after 10 goal
  Turns in total, the first one included (`TurnRequest::goal_turn_limit`); it then reports the
  limit as a warning and the goal stays active.

An ASK permission decision becomes a `session/request_permission` round trip. The current ACP
server does not advertise or persist `allow_always`; `allow-once` is supported. `mcode/session/steer`
appends the text to the streaming Turn as user input. The queue is persisted under
`<dataDir>/acp/queues`, goals under `<dataDir>/goals.json`, and `session/fork` copies the ledger
into a `branch` Session.
`mcode/session/btw` seeds a hidden child Session from the parent history and answers from it.

`mcode/session/queue/steer` steers an active Turn or activates a queued item into a new Turn
when the Session is idle. Delegation can start child Sessions and Turns, steer a running child,
return snapshots and transcripts, and stop nested work. Turns with a delegation runtime expose
the local `task`, `task_query`, `task_output`, `task_stop`, and `task_append` tools; this includes
ACP parent Sessions as well as delegated child Turns. Per-session
`mcpServers` from `session/new`/`session/fork` overlay `config.yaml` servers; stdio servers are
started, while HTTP/SSE servers are unsupported and produce a warning. The npm bootstrap, cache
and `login` hand-off of the `code-acp` launcher are launcher concerns and are not part of the
binary.

`exec` implements the CLI contract of the reference:

| Option | Meaning |
| --- | --- |
| `[prompt]` / `--input -` | the prompt, or stdin |
| `--input-format text\|json` | `json` accepts a JSON string or `{"prompt": "..."}` |
| `--cwd <path>` | workspace root |
| `--file <path>` | attach a text file (repeatable) |
| `--model <provider/model[#variant]>` | one-Run model override |
| `--effort <level>` | `default`, `low`, `medium`, `high`, `xhigh`, `max`; validated against the model |
| `--mode standard\|lightweight` | context mode; `lightweight` requires a new Session |
| `--prompt-mode tui\|coding\|work` | identity prompt |
| `--session <id>` / `--continue` | resume a Session, or the latest one in `--cwd` |
| `--ptc` / `--no-ptc` | enable or disable experimental PTC for this Run |
| `--config <path>` | explicit `config.yaml` (JSON is accepted too) |
| `--permission smart\|full\|off` | permission policy |
| `--timeout <duration>` | `30s`, `2m`, `1h` |
| `--max-steps <count>` | assistant step limit (default 50) |
| `--output-format text\|json\|stream-json` | output encoding |
| `--output-schema <file\|json>` | validate the final answer against a JSON Schema subset |
| `-o, --output-last-message <path>` | write the final message to a file |
| `--diagnostics-dir <path>` | append the projected execution events |
| `--profile <name>` | use `~/.minimax-<name>` as the data directory |
| `--system-prompt[-file]`, `--append-system-prompt[-file]` | identity prompt overrides |

Exit codes match `packages/tui/src/headless/exit-policy.ts`:

| Code | Meaning |
| --- | --- |
| 0 | succeeded |
| 2 | invocation error |
| 3 | config error |
| 4 | runtime error |
| 6 | timeout |
| 7 | step limit exceeded |
| 70 | internal error |
| 130 | cancelled |
| 141 | broken pipe |

Environment: `MINIMAX_API_KEY`, `MINIMAX_DATA_DIR`, `SSL_CERT_FILE`, and
`HTTPS_PROXY`/`HTTP_PROXY`/`NO_PROXY` (loopback hosts bypass the proxy). Use `--profile`
instead of an environment variable for a named profile.

## config.yaml

`<dataDir>/config.yaml` (default `~/.minimax/config.yaml`) or `--config`:

```yaml
model: minimax/MiniMax-M3.1-Flash

providers:
  minimax:
    baseUrl: https://api.minimax.io/v1
    apiKeyEnv: MINIMAX_API_KEY
    # apiKey: plain-text alternative
  minimax-anthropic:
    baseUrl: https://api.minimax.io/anthropic

permission:
  mode: smart

beta:
  ptc: false

hooks:
  - event: PreToolUse
    match: bash
    command: ./scripts/check-bash.sh
    timeout: 5
```

Built-in providers: `minimax` (OpenAI-compatible), `minimax-anthropic`, `anthropic`, `openai`.
Built-in models: `MiniMax-M4`, `MiniMax-M3`, `MiniMax-M3.1-Flash`. The parser accepts nested
maps, scalars and lists; anchors, multi-document files and block scalars are rejected.

## Sessions

Each Run writes the V2 layout under `<dataDir>/v2/sessions/YYYY/MM/DD/<sessionId>/`:

```
manifest.json   artifact index (schemaVersion 1, layout "v2-final-dated-session")
snapshot.json   session metadata (status, model, context/prompt mode)
ledger.jsonl    model-history messages in JSONL form
display.jsonl   user-facing transcript
reports/        Run artifacts
```

The ledger is loaded before a resumed Run and appended after each turn, so `--session` and
`--continue` keep the full tool-call history.

## Tools

| Tool | Notes |
| --- | --- |
| `read` | `path`, `offset`, `limit`; 2000 lines / 50KB, six-wide `N→line` numbering, empty-file reminder, continuation notices |
| `write` | `path`, `content`; creates parents, reports bytes and whether the file was created |
| `edit` | `file_path`, `old_string`, `new_string`, `replace_all`; unique match unless `replace_all`, line-numbered `old_string` retry |
| `bash` | `command`, `description`, `timeout_ms` (default 120s, max 300s); `/bin/sh -c`, own process group; `run_in_background` starts a `background-task` job and returns its id |
| `grep` | `pattern`, `path`, `glob`, `output_mode` (`files_with_matches`/`content`/`count`), `ignoreCase`, `literal`, `context`, `limit`, `offset`; in-process `std::regex` |
| `glob` | `pattern`, `path`, `include_ignored`, `limit` (200), `offset`, `sort` (`none`/`modified`) |
| `run_code` | Experimental, opt-in JavaScript execution in an isolated QuickJS-WASM worker; requires Node.js 16+ and the pinned npm dependency. Child calls are subject to normal host authorization, but full TypeScript PTC parity is not implemented. |

Turns with a delegation runtime additionally expose `task`, `task_query`, `task_output`,
`task_stop`, and `task_append` for local sub-agent runs. Differences from the reference: `grep`/`glob` use
`std::regex` and a directory walk rather than ripgrep, so ignore behavior is approximated by a
fixed skip list; binary/media/PDF/video handling is not ported; sensitive files (`.env`, keys,
`.ssh`, VCS metadata) are always excluded.

The `smart` policy is a deterministic local approximation: workspace reads and writes are
allowed, external paths produce an ASK decision, sensitive paths and destructive shell
patterns are denied. Since headless execution cannot prompt, ASK fails closed as a tool error.
`full` bypasses ordinary ASK decisions but not explicit deny rules or hard safety denials;
`off` skips checker decisions after explicit deny rules.

Hooks are command hooks: the payload arrives as JSON on stdin, and a JSON answer may return
`{"decision":"block","reason":"..."}`, `systemMessage` or
`hookSpecificOutput.permissionDecision: "deny"`. Supported events: `SessionStart`,
`UserPromptSubmit`, `PreToolUse`, `PostToolUse`, `MessageComplete`, `SessionEnd`.

## Extensions

`src/agent-extension/` mirrors `packages/agent-extension`. `ExtensionSet` holds the initialized
extensions and runs them in registration order. The mounted set follows the reference hosts:
the three engine defaults (`packages/harness/src/engine/kernel/default-extensions.ts`) and the
extensions `packages/local-runtime-v2/src/services.ts` installs for a local Turn.

Mounted:

- Engine defaults: `output-limit-recovery` (continue / retry / exhausted), `request-media`
  (one repeat with compaction forced, one-shot), and `tool-output-budget` (64 KiB inline,
  2 KiB fallback preview, `TOOL_RESULT_COMPACTION_DEFAULTS`). A separate web-search content
  budget is installed, but is inert because the local core does not register `web_search`.
- `context-manager`: the default checkpoint plus an opt-in reduced segment-compaction profile.
  Compaction triggers on the configured output budget; the dynamic budget is resolved per model
  call and never rewrites the configured one. Admission runs after compaction, so only a context
  that still does not fit is refused. History generations and replacement metadata are stored
  under `<session>/compactions/`.
- `permission`, `runaway-guard` (one steering reminder per Turn), `system-reminder` (workspace),
  `skills` (catalog in the system prompt and the `skill` loader), and `session-report`.
- `plan-mode`: installed with entry disabled and no lifecycle actions. The headless host has no
  plan service, so guidance and the lifecycle tools stay hidden.

Present in the library but not mounted:

- `source-reference`: local source provenance is disabled by the reference host; the C++ host
  therefore does not mount it.
- `wrap-up`: a Host product module (the reference's `wrapUpExtension` is not in the repo's
  local runtime). Its eligibility and argument rules are ported and tested.
- `terminal-response-recovery`: no host in the repo mounts it.
- `miniapp`: needs a host lifecycle; the reference installs it only when one exists.

Text constants (plan-mode guidance and reminder, wrap-up guidance, summarization prompts,
output-limit hints, compaction summary envelope, skill notice) are verified byte-for-byte
against the TypeScript sources.

Known reduced behavior:

- Token counting uses o200k BPE for bounded text; oversized symbol runs or tokenizer failures
  fall back to byte length and can skew token-based budgets.
- Segment compaction includes background rebuild, hard-line handling, emergency rebuild,
  reset, manual compaction, and idle tracing. State/results are process-memory only and are
  dropped when the process ends. Emergency rebuild lacks per-level fitting and durable
  provider-session rotation; idle tracing is host-polled, not timer-driven.
- C++ archives record history generations, revisions, and replacement metadata, but their JSON
  records are not the TypeScript canonical-history envelope format and segment-specific source
  indexes/identity metadata are not stored.
- OpenAI-compatible requests default to `max_completion_tokens`, with legacy provider defaults
  and `providers.<id>.compat` overrides for the token field, streaming usage, and `reasoning_effort`.
  Per-model compatibility overrides and provider-specific thinking request formats are not
  implemented. The dynamic output budget reserves Anthropic thinking tokens and can disable
  reasoning on overflow.
- Skill ordering supports decayed usage, new-skill protection and built-in tiers; the local
  host supplies no usage history, and does not provide a skill-match reminder matcher.
- Tool-output budgeting supports per-tool/sensitive options, but the local host uses its global
  64 KiB inline limit and 2 KiB fallback preview. The web-search budget is currently inert.
- PTC is experimental and runs the QuickJS worker (`scripts/ptc/worker.mjs`, Node.js 16+ with the
  locked `quickjs-emscripten` 0.31.0). Aligned with upstream: the guest sandbox and bridge,
  direct-only stubs, the tool-call limit refusal, the console and dropped-field notes, the
  `<ptc_error>` failure lines with the wall-clock hint, the 64 KiB outer limit with structural
  shortening of an oversized return value (the whole value saved as an artifact in
  `reports/tool-output`), the direct-call reminder for children the model calls by name, and the
  `# Tool calls in this turn (PTC)` system-prompt section after the identity. Sub-calls are
  scheduled like upstream's: at most 16 parallel at once, a sequential sub-call runs alone, and a
  sequential sub-call at the head of the queue holds back the calls behind it. Children run on
  their own threads; `read`, `grep` and `glob` are parallel and `bash`, writes, MCP and ACP tools
  are sequential. A Turn cancel stops the running `bash` command, and a program that returns
  before its sub-calls settle gets `PTC_INCOMPLETE`.

  Differences that remain: the before/after-tool hooks, permission checks and events run on the
  host thread in call order, so only the child's own `Execute` overlaps (upstream runs the whole
  per-call pipeline concurrently); a running MCP tool or a running `read` is not interrupted, and
  cancel and deadlines wait for it to return; the Turn deadline caps the program but not a batch
  clock or admission pauses; in the system prompt `r.output` replaces `r.data.content` (C++ read
  results have empty `data`) and the `bash` clause says `timeout_ms` is at most 300,000 ms without
  the batch-clock extension; the `store`/`load`, script import, saved scripts, retained facts and
  media projection are absent.

MCP Tool Search (`mcpToolSearch` in `config.yaml`) keeps large MCP toolsets out of the model's tool
list: when a Turn has more than 64 MCP tools, or their definitions exceed 15% of the context window
(a fixed 27,500-token budget applies while no ratio is configured), the tools are deferred. The model
finds them with `tool_search` (BM25 over name, description and schema, Chinese included) and calls
them with `mcp_invoke`; the call is authorized and hooked under the target's own name, and a direct
call of a deferred tool is refused. Not aligned: PTC Turns keep the full list; there is no
prefix-window freeze, `namespace`, `select:`, paging or `directCall`; the search result format is the
C++ one.

PTC alignment status, the remaining work order and the automated check live in `parity/`:
`node parity/check.mjs` (or `--strict`) runs the build, the upstream golden cases, the PTC tests,
the real QuickJS worker and the full suite against a recorded baseline. See `parity/PLAN.md`.

## SDK

`src/code-sdk/` mirrors `@minimax-ai/code-sdk` without its Node-only parts:

```cpp
mcode::sdk::MCode client({.bin = "./build/mcode", .data_dir = "/tmp/data"});
mcode::sdk::Thread thread = client.NewThread({.cwd = "/tmp/work"});
mcode::sdk::Turn turn = thread.Run("summarize the README");
```

`Run` blocks and returns a `Turn`; `RunWithAbort` takes an `std::atomic<bool>` cancellation
flag. Failures raise `sdk::Error` with a kind (`kInvocation`, `kRun`, `kAbort`, `kProtocol`,
`kNotFound`), the child's exit code, its stderr tail and, for a Run error, the parsed
`ExecResult` and merged items. `code-sdk-python/tests/conformance_cpp.py` drives the built
binary through the Python SDK and needs Python 3.10+.

## Status

- 448 GoogleTest cases cover the protocol/config layers, both stream parsers, the SSE
  decoder, the turn runner (tool calls, permission denial, retries, step limit,
  cancellation, deadline, loop guard), all six core tools, the permission gate, hooks, the
  session store, the turn service and the exec contract; the agent modules; the ACP server;
  and the C++ SDK against a stub CLI. ACP coverage includes queue persistence and activation,
  delegation runs and stops, per-session MCP settings, goals, fork ledger copies,
  side-question preconditions and launcher flags.
- Verified end to end against a local stand-in server: tool call, tool result, final
  answer, session resume, `--continue`, text/json/stream-json output, structured-output
  failure (exit 4), auth failure (exit 4) and timeout (exit 6).
- A successful run against the real MiniMax API has not been exercised in this environment.
# minimax-code-cpp
