#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ext/stdio_sync_filebuf.h>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "shared/error.h"
#include "tui/cli/acp_command.h"
#include "tui/cli/exec_command.h"
#include "tui/cli/program.h"
#include "tui/headless/exit_policy.h"
#include "tui/headless/invocation.h"
#include "tui/headless/output.h"

namespace mcode::tui {
namespace fs = std::filesystem;
namespace {

class ScopedEnvironmentVariable {
 public:
  explicit ScopedEnvironmentVariable(std::string name) : name_(std::move(name)) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) previous_ = value;
  }
  ~ScopedEnvironmentVariable() {
    if (previous_) {
      setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void Set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }
  void Unset() { unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

class CliTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-cli-" + std::to_string(getpid()));
    fs::create_directories(root_);
    setenv("MINIMAX_DATA_DIR", root_.c_str(), 1);
  }
  void TearDown() override {
    unsetenv("MINIMAX_DATA_DIR");
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  RawExecOptions Parse(const std::vector<std::string>& args, bool& ok) {
    RawExecOptions raw;
    shared::Error error;
    ok = ParseExecArgs(args, raw, error);
    return raw;
  }

  fs::path root_;
};

TEST_F(CliTest, ProgramDispatchesVersionHelpAndUnknownCommands) {
  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;

  EXPECT_EQ(RunProgram({"--version"}, in, out, err), 0);
  EXPECT_NE(out.str().find("minimax-code-cpp"), std::string::npos);

  out.str("");
  EXPECT_EQ(RunProgram({"exec", "--help"}, in, out, err), 0);
  EXPECT_NE(out.str().find("--output-format"), std::string::npos);

  EXPECT_EQ(RunProgram({"nope"}, in, out, err), 2);
  EXPECT_EQ(RunProgram({}, in, out, err), 2);
}

TEST_F(CliTest, ParsesEveryContractFlag) {
  bool ok = false;
  RawExecOptions raw = Parse({"--input", "-", "--input-format", "json", "--cwd", "/tmp",
                              "--file", "a.txt", "--model", "minimax/MiniMax-M4", "--effort",
                              "high", "--session", "s1", "--config", "c.yaml", "--permission",
                              "full", "--timeout", "2m", "--max-steps", "5", "--output-format",
                              "json", "--output-schema", "{}", "-o", "out.txt",
                              "--system-prompt", "be terse", "prompt"},
                             ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(raw.input.value_or(""), "-");
  EXPECT_EQ(raw.input_format, "json");
  EXPECT_EQ(raw.cwd.value_or(""), "/tmp");
  ASSERT_EQ(raw.files.size(), 1u);
  EXPECT_EQ(raw.model.value_or(""), "minimax/MiniMax-M4");
  EXPECT_EQ(raw.effort.value_or(""), "high");
  EXPECT_EQ(raw.session.value_or(""), "s1");
  EXPECT_EQ(raw.permission, "full");
  EXPECT_EQ(raw.timeout.value_or(""), "2m");
  EXPECT_EQ(raw.max_steps.value_or(""), "5");
  EXPECT_EQ(raw.output_format.value_or(""), "json");
  EXPECT_EQ(raw.output_last_message.value_or(""), "out.txt");
  EXPECT_EQ(raw.system_prompt.value_or(""), "be terse");
  ASSERT_EQ(raw.prompt_words.size(), 1u);
  EXPECT_EQ(raw.prompt_words.front(), "prompt");
}

TEST_F(CliTest, ParsesPtcEnableAndDisableOverrides) {
  bool ok = false;
  RawExecOptions enabled = Parse({"--ptc", "prompt"}, ok);
  ASSERT_TRUE(ok);
  ASSERT_TRUE(enabled.ptc_enabled.has_value());
  EXPECT_TRUE(*enabled.ptc_enabled);

  RawExecOptions disabled = Parse({"--no-ptc", "prompt"}, ok);
  ASSERT_TRUE(ok);
  ASSERT_TRUE(disabled.ptc_enabled.has_value());
  EXPECT_FALSE(*disabled.ptc_enabled);

  RawExecOptions unchanged = Parse({"prompt"}, ok);
  ASSERT_TRUE(ok);
  EXPECT_FALSE(unchanged.ptc_enabled.has_value());
}

TEST_F(CliTest, RejectsInvalidFlags) {
  shared::Error error;
  RawExecOptions raw;
  EXPECT_FALSE(ParseExecArgs({"--input", "prompt.txt"}, raw, error));
  EXPECT_NE(error.message.find("only"), std::string::npos);
  EXPECT_FALSE(ParseExecArgs({"--unknown"}, raw, error));
  EXPECT_FALSE(ParseExecArgs({"--timeout"}, raw, error));
}

TEST_F(CliTest, ValidatesProfilesBeforeResolvingInvocation) {
  const std::vector<std::string> valid_profiles = {"a", "A9", "a.b", "x_y-z", "COM10",
                                                    std::string(64, 'z')};
  for (const std::string& name : valid_profiles) {
    RawExecOptions raw;
    shared::Error error;
    ASSERT_TRUE(ParseExecArgs({"--profile", name, "hello"}, raw, error))
        << name << ": " << error.message;
    EXPECT_EQ(raw.profile.value_or(""), name);
  }

  const std::vector<std::string> invalid_profiles = {
      "",       "-x",      "a..b",      "name.",    "name ",    "a b",
      "a/b",    "a\\b",   "CON",       "con.txt",  "COM1",     "lpt9.log",
      std::string(65, 'a')};
  for (const std::string& name : invalid_profiles) {
    RawExecOptions raw;
    shared::Error error;
    EXPECT_FALSE(ParseExecArgs({"--profile", name}, raw, error)) << name;
    EXPECT_EQ(error.code, "INVALID_PROFILE") << name;
    EXPECT_NE(error.message.find("--profile"), std::string::npos) << name;
  }

  ScopedEnvironmentVariable env_profile("MINIMAX_PROFILE");
  ScopedEnvironmentVariable data_dir("MINIMAX_DATA_DIR");
  data_dir.Unset();
  env_profile.Set("../outside");
  RawExecOptions raw;
  raw.prompt_words = {"hello"};
  ResolvedInvocation invocation;
  shared::Error error;
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_EQ(error.code, "INVALID_PROFILE");
  EXPECT_NE(error.message.find("MINIMAX_PROFILE"), std::string::npos);

  // The explicit CLI profile has priority over a shadowed environment profile.
  raw.profile = "explicit";
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error))
      << error.message;
  raw.profile = "bad/name";
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_EQ(error.code, "INVALID_PROFILE");
  EXPECT_NE(error.message.find("--profile"), std::string::npos);
}

TEST_F(CliTest, ProfileErrorsMapToInvocationAndConfigExitCodes) {
  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunExecCommand({"--profile", "../outside", "hello"}, in, out, err), kExitInvocation);
  EXPECT_NE(err.str().find("invalid --profile"), std::string::npos);

  ScopedEnvironmentVariable env_profile("MINIMAX_PROFILE");
  ScopedEnvironmentVariable data_dir("MINIMAX_DATA_DIR");
  data_dir.Unset();
  env_profile.Set("../outside");
  std::ostringstream config_out;
  std::ostringstream config_err;
  EXPECT_EQ(RunExecCommand({"hello"}, in, config_out, config_err), kExitConfig);
  EXPECT_NE(config_err.str().find("invalid MINIMAX_PROFILE"), std::string::npos);
}

TEST_F(CliTest, ResolvesTheInvocationContract) {
  RawExecOptions raw;
  raw.model = "minimax/MiniMax-M3";
  raw.effort = "high";
  raw.permission = "full";
  raw.output_format = "stream-json";
  raw.timeout = "30s";
  raw.max_steps = "7";
  raw.prompt_words = {"hello"};
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3.1-Flash", invocation, error))
      << error.message;
  EXPECT_EQ(invocation.prompt, "hello");
  EXPECT_EQ(invocation.permission, protocol::PermissionMode::kFull);
  EXPECT_EQ(invocation.format, OutputFormat::kStreamJson);
  EXPECT_EQ(invocation.timeout_ms.value_or(0), 30000);
  EXPECT_EQ(invocation.max_steps, 7);
  EXPECT_EQ(invocation.model.model_id, "MiniMax-M3");
}

TEST_F(CliTest, ParsesDurationsWithTheTypeScriptSafeIntegerSyntax) {
  const std::vector<std::pair<std::string, std::int64_t>> valid = {
      {"1", 1},
      {"500ms", 500},
      {" 30S ", 30000},
      {"2m", 120000},
      {"1H", 3600000},
      {std::string(100, '0') + "1", 1},
      {" 9007199254740991 ", 9007199254740991LL},
      {"9007199254740s", 9007199254740000LL},
  };
  for (const auto& [text, expected_ms] : valid) {
    RawExecOptions raw;
    raw.prompt_words = {"hello"};
    raw.timeout = text;
    ResolvedInvocation invocation;
    shared::Error error;
    ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error))
        << text << ": " << error.message;
    EXPECT_EQ(invocation.timeout_ms.value_or(0), expected_ms) << text;
  }

  const std::vector<std::string> invalid = {
      "0", "0ms", "1sec", "1secs", "1min", "1mins", "1hr", "1hrs", "1 ms",
      "1.5s", "-1s", "9007199254740992", "9007199254741s", "999999999999999999999999"};
  for (const std::string& text : invalid) {
    RawExecOptions raw;
    raw.prompt_words = {"hello"};
    raw.timeout = text;
    ResolvedInvocation invocation;
    shared::Error error;
    EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error)) << text;
    EXPECT_NE(error.message.find("--timeout"), std::string::npos) << text;
  }
}

TEST_F(CliTest, MaxStepsRequiresACompletePositiveInteger) {
  for (const std::string& text : {"1", " 5 ", "0007"}) {
    RawExecOptions raw;
    raw.prompt_words = {"hello"};
    raw.max_steps = text;
    ResolvedInvocation invocation;
    shared::Error error;
    ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error))
        << text << ": " << error.message;
    EXPECT_EQ(invocation.max_steps, std::stoi(text)) << text;
  }

  const std::vector<std::string> invalid = {
      "1abc", "1.0", "+1", "-1", "0", "2147483648", "999999999999999999999999"};
  for (const std::string& text : invalid) {
    RawExecOptions raw;
    raw.prompt_words = {"hello"};
    raw.max_steps = text;
    ResolvedInvocation invocation;
    shared::Error error;
    EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error)) << text;
    EXPECT_NE(error.message.find("--max-steps"), std::string::npos) << text;
  }
}

TEST_F(CliTest, CwdMustResolveToAnExistingDirectory) {
  const fs::path file = root_ / "not-a-directory";
  {
    std::ofstream out(file);
    out << "file";
  }

  RawExecOptions raw;
  raw.prompt_words = {"hello"};
  raw.cwd = " " + root_.string() + " ";
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error)) << error.message;
  EXPECT_EQ(invocation.workspace, fs::canonical(root_));

  const fs::path link = root_ / "workspace-link";
  std::error_code symlink_error;
  fs::create_directory_symlink(root_, link, symlink_error);
  ASSERT_FALSE(symlink_error) << symlink_error.message();
  raw.cwd = link.string();
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error)) << error.message;
  EXPECT_EQ(invocation.workspace, fs::canonical(root_));

  raw.cwd = (root_ / "missing").string();
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("--cwd is invalid"), std::string::npos);

  raw.prompt_words.clear();
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("--cwd is invalid"), std::string::npos);

  raw.prompt_words = {"hello"};
  raw.cwd = file.string();
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("--cwd must reference a directory"), std::string::npos);

  raw.cwd = "  ";
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("Path value cannot be empty"), std::string::npos);
}

TEST_F(CliTest, DefaultsToTheBuiltInProviderForABareModel) {
  RawExecOptions raw;
  raw.prompt_words = {"hi"};
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "", "MiniMax-M3.1-Flash", invocation, error))
      << error.message;
  EXPECT_EQ(invocation.model.provider_id, "minimax");
  EXPECT_EQ(invocation.model.model_id, "MiniMax-M3.1-Flash");
}

TEST_F(CliTest, SessionCommandFlagsResolveToTheSessionCommands) {
  // The Session commands mirror the reference's slash commands: `--compact` is `/compact` and
  // `--reset-context` is Bunny's `/new-bunny`, both `runtime.requestCompaction` on the segment
  // profile; `--check-idle` polls the trace the reference schedules with a timer.
  struct Case {
    std::vector<std::string> args;
    app::SessionCommand command;
  };
  const std::vector<Case> cases = {
      {{"--compact", "--session", "s1"}, app::SessionCommand::kCompact},
      {{"--reset-context", "--continue"}, app::SessionCommand::kResetContext},
      {{"--check-idle", "--session", "s1", "--idle-timeout", "30s"},
       app::SessionCommand::kCheckIdle},
  };
  for (const Case& test_case : cases) {
    bool ok = false;
    const RawExecOptions raw = Parse(test_case.args, ok);
    ASSERT_TRUE(ok) << test_case.args.front();
    ResolvedInvocation invocation;
    shared::Error error;
    ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3.1-Flash", invocation, error))
        << error.message;
    EXPECT_EQ(invocation.command, test_case.command) << test_case.args.front();
    EXPECT_TRUE(invocation.prompt.empty());
  }
  bool ok = false;
  RawExecOptions idle = Parse({"--check-idle", "--session", "s1", "--idle-timeout", "30s"}, ok);
  ASSERT_TRUE(ok);
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(idle, "", "minimax/MiniMax-M3.1-Flash", invocation, error))
      << error.message;
  EXPECT_EQ(invocation.idle_timeout_ms, 30000);
  // A plain prompt is no Session command.
  RawExecOptions plain = Parse({"hi"}, ok);
  ASSERT_TRUE(ok);
  ASSERT_TRUE(ResolveInvocation(plain, "", "minimax/MiniMax-M3.1-Flash", invocation, error))
      << error.message;
  EXPECT_EQ(invocation.command, app::SessionCommand::kPrompt);
}

TEST_F(CliTest, SessionCommandsNeedASessionAndTakeNoPrompt) {
  auto resolves = [this](const std::vector<std::string>& args, std::string& message) {
    bool ok = false;
    const RawExecOptions raw = Parse(args, ok);
    if (!ok) return false;
    ResolvedInvocation invocation;
    shared::Error error;
    const bool resolved = ResolveInvocation(raw, "", "minimax/MiniMax-M3.1-Flash", invocation, error);
    message = error.message;
    return resolved;
  };
  std::string message;
  EXPECT_FALSE(resolves({"--compact"}, message));
  EXPECT_NE(message.find("--session"), std::string::npos);
  EXPECT_FALSE(resolves({"--compact", "--session", "s1", "summarize this"}, message));
  EXPECT_NE(message.find("take no prompt"), std::string::npos);
  EXPECT_FALSE(resolves({"--check-idle", "--compact", "--session", "s1"}, message));
  EXPECT_NE(message.find("separate commands"), std::string::npos);
  EXPECT_FALSE(resolves({"--check-idle", "--session", "s1", "--idle-timeout", "soon"}, message));
  EXPECT_NE(message.find("--idle-timeout"), std::string::npos);
}

TEST_F(CliTest, RejectsConflictingSessionFlags) {
  RawExecOptions raw;
  raw.session = "s1";
  raw.continue_session = true;
  raw.prompt_words = {"hi"};
  ResolvedInvocation invocation;
  shared::Error error;
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("cannot be combined"), std::string::npos);
}

TEST_F(CliTest, LightweightRequiresANewSession) {
  RawExecOptions raw;
  raw.mode = "lightweight";
  raw.session = "s1";
  raw.prompt_words = {"hi"};
  ResolvedInvocation invocation;
  shared::Error error;
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("requires a new Session"), std::string::npos);
}

TEST_F(CliTest, ParsesJsonInput) {
  RawExecOptions raw;
  raw.input = "-";
  raw.input_format = "json";
  raw.model = "minimax/MiniMax-M3";
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "{\"prompt\":\"from json\"}", "minimax/MiniMax-M3",
                                invocation, error))
      << error.message;
  EXPECT_EQ(invocation.prompt, "from json");

  ResolvedInvocation again;
  EXPECT_FALSE(ResolveInvocation(raw, "not json", "minimax/MiniMax-M3", again, error));
}

TEST_F(CliTest, RejectsMissingAndMultiWordPrompts) {
  RawExecOptions raw;
  raw.prompt_words = {"one", "two"};
  ResolvedInvocation invocation;
  shared::Error error;
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("too many arguments"), std::string::npos);

  raw.prompt_words.clear();
  EXPECT_FALSE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_NE(error.message.find("required"), std::string::npos);
}

TEST_F(CliTest, LoadsInlineAndFileOutputSchemas) {
  fs::path schema = root_ / "schema.json";
  {
    std::ofstream out(schema);
    out << "{\"type\":\"object\"}";
  }
  RawExecOptions raw;
  raw.prompt_words = {"hi"};
  raw.output_schema = schema.string();
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error))
      << error.message;
  ASSERT_TRUE(invocation.output_schema.has_value());
  EXPECT_EQ((*invocation.output_schema)["type"], "object");

  raw.output_schema = "{\"type\":\"string\"}";
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error));
  EXPECT_EQ((*invocation.output_schema)["type"], "string");
}

TEST_F(CliTest, ReadsSystemPromptFiles) {
  fs::path file = root_ / "prompt.md";
  {
    std::ofstream out(file);
    out << "custom identity";
  }
  RawExecOptions raw;
  raw.prompt_words = {"hi"};
  raw.system_prompt_file = file.string();
  ResolvedInvocation invocation;
  shared::Error error;
  ASSERT_TRUE(ResolveInvocation(raw, "", "minimax/MiniMax-M3", invocation, error))
      << error.message;
  EXPECT_EQ(invocation.system_prompt.value_or(""), "custom identity");
}

TEST_F(CliTest, ExitCodesFollowTheExecContract) {
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kSucceeded, shared::Error{}), 0);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kTimeout, shared::Error{}), 6);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kLimitExceeded, shared::Error{}), 7);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kCancelled, shared::Error{}), 130);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kFailed,
                              shared::ConfigError("X", "bad")),
            3);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kFailed,
                              shared::InternalError("X", "bad")),
            70);
  EXPECT_EQ(ExitCodeForStatus(protocol::ExecStatus::kFailed,
                              shared::RuntimeError("X", "bad")),
            4);
}

TEST_F(CliTest, ExecResultJsonMatchesTheHeadlessContract) {
  app::RunOutcome outcome;
  outcome.status = protocol::ExecStatus::kSucceeded;
  outcome.answer = "hello";
  outcome.ids = protocol::RunIds{"run-1", "session-1", "turn-1"};
  outcome.model_reference = "minimax/MiniMax-M3.1-Flash";
  outcome.usage.input = 3;
  outcome.usage.output = 4;
  outcome.usage.total_tokens = 7;
  outcome.duration_ms = 42;

  ExecResult result = MakeExecResult(outcome);
  nlohmann::json value = ExecResultToJson(result);
  EXPECT_EQ(value["schemaVersion"], 1);
  EXPECT_EQ(value["type"], "exec.result");
  EXPECT_EQ(value["runId"], "run-1");
  EXPECT_EQ(value["sessionId"], "session-1");
  EXPECT_EQ(value["turnId"], "turn-1");
  EXPECT_EQ(value["status"], "succeeded");
  EXPECT_EQ(value["output"], "hello");
  EXPECT_EQ(value["model"]["providerId"], "minimax");
  EXPECT_EQ(value["model"]["modelId"], "MiniMax-M3.1-Flash");
  EXPECT_EQ(value["usage"]["totalTokens"], 7);
  EXPECT_EQ(value["durationMs"], 42);
}

TEST_F(CliTest, FailedExecResultCarriesTheError) {
  app::RunOutcome outcome;
  outcome.status = protocol::ExecStatus::kFailed;
  outcome.error = shared::RuntimeError("LLM_AUTH_ERROR", "bad key", false);
  ExecResult result = MakeExecResult(outcome);
  nlohmann::json value = ExecResultToJson(result);
  EXPECT_EQ(value["status"], "failed");
  EXPECT_FALSE(value.contains("output"));
  EXPECT_EQ(value["error"]["category"], "runtime");
  EXPECT_EQ(value["error"]["code"], "LLM_AUTH_ERROR");
}

TEST_F(CliTest, OutputSchemaValidation) {
  nlohmann::json schema = {{"type", "object"},
                           {"required", nlohmann::json::array({"answer"})},
                           {"properties", {{"answer", {{"type", "string"}}}}},
                           {"additionalProperties", false}};
  std::string error;
  EXPECT_TRUE(ValidateAgainstSchema({{"answer", "x"}}, schema, "$", error)) << error;
  EXPECT_FALSE(ValidateAgainstSchema({{"answer", 1}}, schema, "$", error));
  EXPECT_FALSE(ValidateAgainstSchema({{"answer", "x"}, {"extra", 1}}, schema, "$", error));
  EXPECT_FALSE(ValidateAgainstSchema({{"other", "x"}}, schema, "$", error));
}

TEST_F(CliTest, ExecWithNoPromptExitsWithInvocationCode) {
  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunExecCommand({}, in, out, err), 2);
  EXPECT_NE(err.str().find("required"), std::string::npos);
}

TEST_F(CliTest, ClosedStdoutExitsWithTheBrokenPipeCode) {
  // The Run fails fast without an API key, so the only work left is writing the result.
  unsetenv("MINIMAX_API_KEY");
  std::istringstream in;
  std::ostringstream err;

  // A healthy stdout keeps the Run's own status (config failure, exit 3).
  std::ostringstream healthy;
  EXPECT_EQ(RunExecCommand({"--output-format", "json", "hi"}, in, healthy, err), kExitConfig);
  EXPECT_NE(healthy.str().find("NO_API_KEY"), std::string::npos);

  // A reader that has gone away: the write fails with EPIPE instead of raising SIGPIPE, and the
  // exit code is 141 whatever the Run's status.
  int fds[2] = {-1, -1};
  ASSERT_EQ(pipe(fds), 0);
  close(fds[0]);
  FILE* writer = fdopen(fds[1], "w");
  ASSERT_NE(writer, nullptr);
  void (*before)(int) = std::signal(SIGPIPE, SIG_DFL);
  {
    __gnu_cxx::stdio_sync_filebuf<char> buffer(writer);
    std::ostream out(&buffer);
    EXPECT_EQ(RunExecCommand({"--output-format", "json", "hi"}, in, out, err), kExitBrokenPipe);
  }
  // The SIGPIPE disposition the host had is back in place after the command returns.
  void (*after)(int) = std::signal(SIGPIPE, before);
  EXPECT_EQ(after, SIG_DFL);
  fclose(writer);
}

TEST_F(CliTest, AcpCommandAcceptsTheLauncherFlags) {
  std::istringstream in("");
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunProgram({"acp", "--help"}, in, out, err), kExitSuccess);
  EXPECT_NE(out.str().find("Agent Client Protocol"), std::string::npos);
  EXPECT_NE(out.str().find("--system-prompt-file"), std::string::npos);

  EXPECT_EQ(RunProgram({"acp", "--bogus"}, in, out, err), kExitInvocation);
  EXPECT_NE(err.str().find("unknown option"), std::string::npos);

  EXPECT_EQ(RunProgram({"acp", "--profile", "bad/name"}, in, out, err), kExitInvocation);
  EXPECT_NE(err.str().find("invalid --profile"), std::string::npos);
  EXPECT_EQ(RunProgram({"acp", "--profile", "CON"}, in, out, err), kExitInvocation);
  EXPECT_NE(err.str().find("reserved"), std::string::npos);

  EXPECT_EQ(RunProgram({"acp", "--system-prompt", "a", "--system-prompt-file", "b"}, in, out,
                       err),
            kExitInvocation);
  EXPECT_NE(err.str().find("cannot be combined"), std::string::npos);
}

// packages/code-acp `validateBootstrapProfileName`: the same names are refused.
TEST_F(CliTest, AcpCommandRefusesProfileNamesTheLauncherRefuses) {
  std::istringstream in("");
  for (const char* name : {"", "-x", "a..b", "name.", "con.txt", "a/b", "x y"}) {
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(RunProgram({"acp", "--profile", name}, in, out, err), kExitInvocation) << name;
    EXPECT_NE(err.str().find("invalid --profile"), std::string::npos) << name;
  }
  // A name of 65 characters is one too many.
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunProgram({"acp", "--profile", std::string(65, 'a')}, in, out, err), kExitInvocation);
}

TEST_F(CliTest, AcpCommandServesInitializeOnStdio) {
  std::istringstream in(
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1}})");
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(RunProgram({"acp", "--ptc"}, in, out, err), kExitSuccess);
  const nlohmann::json response = nlohmann::json::parse(out.str(), nullptr, false);
  ASSERT_FALSE(response.is_discarded()) << out.str();
  EXPECT_EQ(response["result"]["agentInfo"]["name"], "minimax-code");
}

}  // namespace
}  // namespace mcode::tui
