cmake_minimum_required(VERSION 3.16)

project(minimax-code-cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# --- nlohmann/json (single header) -------------------------------------------
FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.tar.gz
  URL_HASH SHA256=0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406
)
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(JSON_Install OFF CACHE INTERNAL "")
FetchContent_MakeAvailable(nlohmann_json)

# --- cpp-httplib (header-only HTTP/HTTPS client) -----------------------------
FetchContent_Declare(
  cpp_httplib
  URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.18.3.tar.gz
  URL_HASH SHA256=a0567bcd6c3fe5cef1b329b96245119047f876b49e06cc129a36a7a8dffe173e
)
FetchContent_Populate(cpp_httplib)
add_library(httplib INTERFACE)
target_include_directories(httplib SYSTEM INTERFACE ${cpp_httplib_SOURCE_DIR})

# --- OpenSSL 1.1+ (required by cpp-httplib 0.18) -----------------------------
# Point these at a 1.1+/3.x install, e.g.:
#   cmake -DOPENSSL_ROOT_DIR=... or
#   cmake -DOPENSSL_INCLUDE_DIR=... -DOPENSSL_SSL_LIBRARY=... -DOPENSSL_CRYPTO_LIBRARY=...
find_package(OpenSSL 1.1.0 REQUIRED)
add_library(openssl_tls INTERFACE)
target_link_libraries(openssl_tls INTERFACE OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(openssl_tls INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)

# --- GoogleTest --------------------------------------------------------------
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
  URL_HASH SHA256=8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7
)
set(INSTALL_GTEST OFF CACHE INTERNAL "")
set(gtest_force_shared_crt ON CACHE INTERNAL "")
FetchContent_MakeAvailable(googletest)

find_package(Threads REQUIRED)

# --- Project -----------------------------------------------------------------
# One source tree per minimax-code package boundary:
#   protocol/          @mavis/protocol
#   shared/            @mavis/shared
#   config/            @mavis/config
#   agent-runtime/     pi-ai providers (@earendil-works/pi-ai)
#   agent-core/        @mavis/agent-core (turn runner, hooks, tools contract)
#   agent-tools/       @mavis/agent-tools (core tools, permission gate)
#   local-runtime-v2/  @mavis/local-runtime-v2 application services
#   tui/               @minimax-ai/tui (headless exec adapter)
add_library(mcode_core STATIC
  src/version.cc
  src/protocol/local.cc
  src/protocol/runtime.cc
  src/shared/error.cc
  src/shared/jsonl.cc
  src/shared/strings.cc
  src/shared/uuid.cc
  src/config/config.cc
  src/config/data_dir.cc
  src/config/model_catalog.cc
  src/config/yaml_subset.cc
  src/agent-runtime/anthropic_messages.cc
  src/agent-runtime/http.cc
  src/agent-runtime/model_resolver.cc
  src/agent-runtime/openai_completions.cc
  src/agent-runtime/provider.cc
  src/agent-runtime/sse.cc
  src/agent-runtime/types.cc
  src/agent-core/loop_guard.cc
  src/agent-core/retry.cc
  src/agent-core/system_prompt.cc
  src/agent-core/tools.cc
  src/agent-core/turn_runner.cc
  src/agent-core/llm_error_classifier.cc
  src/agent-tools/bash_tool.cc
  src/agent-tools/builtin_tools.cc
  src/agent-tools/fs_util.cc
  src/agent-tools/permission.cc
  src/agent-tools/ptc_sdk.cc
  src/agent-tools/ptc_tool.cc
  src/agent-tools/ptc_return_value.cc
  src/agent-tools/ptc_scheduler.cc
  src/agent-tools/ptc_batch_clock.cc
  src/agent-tools/ptc_store.cc
  src/agent-tools/ptc_script.cc
  src/agent-tools/tool_search.cc
  src/agent-tools/read_tool.cc
  src/agent-tools/search_tools.cc
  src/agent-tools/write_edit_tools.cc
  src/agent-modules/permission/types.cc
  src/agent-modules/permission/rule_model.cc
  src/agent-modules/permission/rule_store.cc
  src/agent-modules/permission/bash_safety.cc
  src/agent-modules/permission/engine.cc
  src/agent-modules/plugin-hooks/contracts.cc
  src/agent-modules/plugin-hooks/parser.cc
  src/agent-modules/plugin-hooks/runner.cc
  src/agent-modules/plugin-hooks/coordinator.cc
  src/agent-modules/runaway-guard/contracts.cc
  src/agent-modules/runaway-guard/fingerprint.cc
  src/agent-modules/runaway-guard/state.cc
  src/agent-modules/runaway-guard/guard.cc
  src/agent-modules/system-reminder/envelope.cc
  src/agent-modules/system-reminder/registry.cc
  src/agent-modules/system-reminder/providers.cc
  src/agent-modules/system-reminder/service.cc
  src/agent-modules/context-manager/settings.cc
  src/agent-modules/context-manager/token_estimator.cc
  src/agent-modules/context-manager/unicode_classes.cc
  src/agent-modules/context-manager/o200k_bpe.cc
  src/agent-modules/context-manager/provider_budget.cc
  src/agent-modules/context-manager/manager.cc
  src/agent-modules/context-manager/compaction.cc
  src/agent-modules/context-manager/history_reduction.cc
  src/agent-modules/segment-compaction/budget.cc
  src/agent-modules/segment-compaction/protocol.cc
  src/agent-modules/segment-compaction/rebuild.cc
  src/agent-modules/segment-compaction/coordinator.cc
  src/agent-modules/subagent/types.cc
  src/agent-modules/subagent/runtime.cc
  src/agent-modules/subagent/task_tool.cc
  src/agent-modules/subagent/task_description.cc
  src/agent-modules/acp-tool/runtime.cc
  src/agent-modules/acp-tool/acp_tool.cc
  src/agent-modules/context-manager/checkpoint_protocol.cc
  src/agent-modules/context-manager/summarizer.cc
  src/agent-modules/conversation-contract/conversation.cc
  src/agent-modules/skills/registry.cc
  src/agent-modules/background-task/types.cc
  src/agent-modules/background-task/status.cc
  src/agent-modules/background-task/manager.cc
  src/agent-modules/session-report/contracts.cc
  src/agent-modules/session-report/llm_call_report_store.cc
  src/agent-modules/mcp/tool_name.cc
  src/agent-modules/mcp/client.cc
  src/agent-modules/mcp/tool.cc
  src/agent-modules/cron/schedule.cc
  src/agent-modules/cron/registry.cc
  src/agent-modules/goal/goal.cc
  src/agent-modules/goal/store.cc
  src/agent-modules/bunny/workline_store.cc
  src/agent-modules/bunny/assignment_store.cc
  src/agent-modules/bunny/assignment_queue.cc
  src/agent-modules/bunny/assignment_tool.cc
  src/agent-modules/bunny/assignment_report.cc
  src/acp/json_rpc.cc
  src/acp/client.cc
  src/acp/protocol.cc
  src/acp/server.cc
  src/tui/cli/acp_command.cc
  src/code-sdk/types.cc
  src/code-sdk/args.cc
  src/code-sdk/errors.h
  src/code-sdk/protocol.cc
  src/code-sdk/exec_process.cc
  src/code-sdk/thread.cc
  src/code-sdk/client.cc
  src/agent-extension/api.cc
  src/agent-extension/permission.cc
  src/agent-extension/session_report.cc
  src/agent-extension/system_reminder.cc
  src/agent-extension/context_manager.cc
  src/agent-extension/skills.cc
  src/agent-extension/text_utf8.cc
  src/agent-extension/runaway_guard.cc
  src/agent-extension/terminal_response_recovery.cc
  src/agent-extension/output_limit_recovery.cc
  src/agent-extension/tool_output_budget.cc
  src/agent-extension/request_media.cc
  src/agent-extension/plan_mode.cc
  src/agent-extension/plan_mode_text.cc
  src/agent-extension/wrap_up.cc
  src/agent-extension/wrap_up_text.cc
  src/agent-extension/source_reference_utils.cc
  src/agent-extension/source_reference.cc
  src/agent-extension/miniapp.cc
  src/agent-extension/miniapp_diagnostics.cc
  src/local-runtime-v2/session_store.cc
  src/local-runtime-v2/prefix_window.cc
  src/local-runtime-v2/goal_turn.cc
  src/local-runtime-v2/history_search.cc
  src/local-runtime-v2/turn_service.cc
  src/tui/cli/exec_command.cc
  src/tui/cli/program.cc
  src/tui/headless/events.cc
  src/tui/headless/exit_policy.cc
  src/tui/headless/invocation.cc
  src/tui/headless/output.cc
)
target_include_directories(mcode_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(mcode_core PRIVATE
  MCODE_PTC_WORKER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/scripts/ptc/worker.mjs")
target_compile_options(mcode_core PRIVATE -Wall -Wextra)
target_link_libraries(mcode_core PUBLIC
  nlohmann_json::nlohmann_json
  httplib
  openssl_tls
  Threads::Threads
)

add_executable(minimax-code-cpp src/main.cc)
target_link_libraries(minimax-code-cpp PRIVATE mcode_core)

# `mcode` is the command name used by the reference CLI.
add_executable(mcode src/main.cc)
target_link_libraries(mcode PRIVATE mcode_core)

# --- Tests -------------------------------------------------------------------
enable_testing()
include(GoogleTest)

file(GLOB MCODE_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cc)
if(MCODE_TEST_SOURCES)
  add_executable(mcode_tests ${MCODE_TEST_SOURCES})
  target_link_libraries(mcode_tests PRIVATE mcode_core gtest_main gtest)
  gtest_discover_tests(mcode_tests)
endif()
