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

Not included: the interactive TUI, the JavaScript plugin runtime, sandboxing, sub-agents,
OAuth and managed accounts, cloud/browser tools, image/PDF/video input, compaction, PTC
(`run_code`), the advisor model and the LLM permission classifier. The ACP server exposes the
local subset: sessions, prompts, permission prompts and the advertised extension method names.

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

An ASK permission decision becomes a `session/request_permission` round trip; a client that
answers `allow_always` is remembered per Session. `mcode/session/steer` appends the text to the
streaming Turn as user input. The queue is persisted under `<dataDir>/acp/queues`, goals under
`<dataDir>/goals.json`, and `session/fork` copies the ledger into a `branch` Session.
`mcode/session/btw` seeds a hidden child Session from the parent history and answers from it.

Deviations: `mcode/session/queue/steer` only steers a Turn that is already streaming (the
reference can activate a new one); delegated agents cannot be started, so `delegation/message`
answers with the reference's "no running Turn" rejection and `delegation/get` lists only child
Sessions that exist; per-session `mcpServers` from `session/new` are accepted but not applied
(MCP servers come from `config.yaml`); the npm bootstrap, cache and `login` hand-off of the
`code-acp` launcher are launcher concerns and are not part of the binary.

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
ledger.jsonl    canonical model history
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

Differences from the reference: `grep`/`glob` are implemented with `std::regex` and a
directory walk rather than ripgrep, so `.gitignore` semantics are approximated by a fixed
skip list; binary/media/PDF/video handling is not ported; sensitive files (`.env`, keys,
`.ssh`, VCS metadata) are always excluded.

The `smart` permission policy is a deterministic local approximation of the reference's
auto classifier: workspace reads and writes are allowed, paths outside the workspace and
destructive shell commands are denied, and secrets are denied. `full` and `off` allow every
call. A denied call is returned to the model as a tool error instead of prompting, because a
headless host cannot ask.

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
  (one repeat with compaction forced, one-shot), `tool-output-budget` (64 KiB inline, 2 KiB
  fallback preview, `TOOL_RESULT_COMPACTION_DEFAULTS`).
- `context-manager`: the default checkpoint. Compaction triggers on the configured output
  budget; the dynamic budget is resolved per model call and never rewrites the configured
  one. Admission runs after compaction, so only a context that still does not fit is refused.
  A compaction rewrites the Session ledger; the previous ledger is archived under
  `<session>/compactions/`.
- `permission`, `runaway-guard` (one steering reminder per Turn), `source-reference` (file, web,
  mcp provenance; it does not change the model-visible text), `system-reminder` (workspace),
  `skills` (catalog in the system prompt and the `skill` loader), `session-report`.
- `plan-mode`: installed with entry disabled and no lifecycle actions. The headless host has no
  plan service, so guidance and the lifecycle tools stay hidden.

Present in the library but not mounted, because no local host installs them in the reference:

- `wrap-up`: a Host product module (the reference's `wrapUpExtension` is not in the repo's
  local runtime). Its eligibility and argument rules are ported and tested.
- `terminal-response-recovery`: no host in the repo mounts it.
- `miniapp`: needs a host lifecycle; the reference installs it only when one exists.

Text constants (plan-mode guidance and reminder, wrap-up guidance, summarization prompts,
output-limit hints, compaction summary envelope, skill notice) are verified byte-for-byte
against the TypeScript sources.

Known deviations (not fixed):

- Token counting is a byte/character heuristic, not the o200k BPE tokenizer, so the
  compaction trigger can differ from the reference by a few percent.
- The reference's segment compaction profile (per-Session opt-in: background rebuild, hard
  line, emergency rebuild) is not ported; only the default checkpoint is.
- The compaction archive is a copy of the replaced ledger file, not the reference's canonical
  history generations; no replacement metadata is recorded.
- The dynamic output budget clamps `max_tokens` only. The reference also disables reasoning
  and sets thinking budgets per request.
- Skill ordering has no usage history, builtin tier or new-skill protection; the skill-match
  reminder is not wired.
- `tool-output-budget` has no `web_search` content budget, per-tool limits or sensitive-tool
  list, and omits the artifact format instruction.
- `source-reference`: the web adapter is a URL scanner, not the reference's web module; the file
  adapter has no path resolver, diff-result or generated-file tracking; the citation-alias
  protocol is absent.
- `miniapp-diagnostics` is not ported.
- Token-based catalog budget uses the character heuristic.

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

- 188 GoogleTest cases cover the protocol/config layers, both stream parsers, the SSE
  decoder, the turn runner (tool calls, permission denial, retries, step limit,
  cancellation, deadline, loop guard), all six tools, the permission gate, hooks, the
  session store, the turn service and the exec contract; the agent modules; the ACP server
  (initialize, session creation, listing, mode changes, prompt refusal without a key); and
  the C++ SDK against a stub CLI. The ACP suite also covers the extension surface: the
  advertised method list with and without goals, queue round trips with persistence, goal
  status transitions, delegation snapshots, fork ledger copies, side-question preconditions
  and the launcher flags.
- Verified end to end against a local stand-in server: tool call, tool result, final
  answer, session resume, `--continue`, text/json/stream-json output, structured-output
  failure (exit 4), auth failure (exit 4) and timeout (exit 6).
- A successful run against the real MiniMax API has not been exercised in this environment.
# minimax-code-cpp
