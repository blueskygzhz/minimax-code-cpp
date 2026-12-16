#include "agent-modules/segment-compaction/coordinator.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <regex>
#include <stdexcept>

#include "agent-core/llm_error_classifier.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/context-manager/token_estimator.h"
#include "agent-modules/segment-compaction/protocol.h"
#include "agent-modules/segment-compaction/rebuild.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::segment_compaction {
namespace {

namespace ar = agent_runtime;

// Tool result text past this many bytes in the active history starts a background rebuild (10.2).
constexpr std::size_t kToolResultWatermarkBytes = 256 * 1024;
// A rebuild's wait for the foreground checks its wait in slices, so a stop is seen promptly.
constexpr std::chrono::milliseconds kWaitSlice{20};
// Longest excerpt of a failure's words in the incident note (spec 5.1, EXCERPT_CHARS).
constexpr std::size_t kExcerptChars = 200;
// OUTPUT_LIMIT_EXHAUSTED_REASON of agent-modules/context-manager (output-limit.ts).
constexpr const char* kOutputLimitExhaustedReason = "output_limit_exhausted";

// The provider or the answer could not produce a checkpoint; `what()` is a fixed phrase.
class CheckpointFailure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The category as the trace names it.
const char* CategoryName(FailureCategory category) {
  switch (category) {
    case FailureCategory::kSafety:
      return "safety";
    case FailureCategory::kContextOverflow:
      return "context_overflow";
    case FailureCategory::kImageLimit:
      return "image_limit";
    case FailureCategory::kRequestTooLarge:
      return "request_too_large";
    case FailureCategory::kIncompleteStream:
      return "incomplete_stream";
    case FailureCategory::kEmptyResponse:
      return "empty_response";
    case FailureCategory::kBadRequest:
      return "bad_request";
    case FailureCategory::kServerError:
      return "server_error";
    case FailureCategory::kUnknown:
      return "unknown";
    case FailureCategory::kHostInternal:
      return "host_internal";
    case FailureCategory::kOutputLimitExhausted:
      return "output_limit_exhausted";
  }
  return "unknown";
}

const char* LevelName(RebuildLevel level) {
  switch (level) {
    case RebuildLevel::kStandard:
      return "standard";
    case RebuildLevel::kImage:
      return "image";
    case RebuildLevel::kTight:
      return "tight";
    case RebuildLevel::kSafety:
      return "safety";
    case RebuildLevel::kNone:
      return "none";
  }
  return "none";
}

// Gateway 400 text that names a content filter or policy (spec 2.4, the safety row).
const std::regex& ContentFilterTextPattern() {
  static const std::regex pattern(
      R"re(content[\s_-]?(?:filter|policy|moderation)|blocked by (?:the )?(?:safety|policy|content))re",
      std::regex::ECMAScript | std::regex::icase);
  return pattern;
}

// A refusal that names its category (`stop_reason: refusal; category: cyber`).
const std::regex& TopicRefusalPattern() {
  static const std::regex pattern(R"re(stop_reason:\s*refusal;\s*category:\s*[^\s)])re",
                                  std::regex::ECMAScript | std::regex::icase);
  return pattern;
}

bool Matches(const std::regex& pattern, const std::string& text) {
  try {
    return std::regex_search(text, pattern);
  } catch (const std::regex_error&) {
    return false;
  }
}

// The first `kExcerptChars` code points of the trimmed text (excerptOf, spec 5.1).
std::string ExcerptOf(const std::string& text) {
  const std::size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return "";
  const std::size_t end = text.find_last_not_of(" \t\r\n");
  const std::string trimmed = text.substr(begin, end - begin + 1);
  std::size_t chars = 0;
  std::size_t index = 0;
  while (index < trimmed.size() && chars < kExcerptChars) {
    const unsigned char lead = static_cast<unsigned char>(trimmed[index]);
    std::size_t width = 1;
    if ((lead & 0xE0) == 0xC0) {
      width = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      width = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      width = 4;
    }
    index += std::min(width, trimmed.size() - index);
    ++chars;
  }
  return trimmed.substr(0, index);
}

// Signals and statuses of a failure a new context cannot fix (spec 2.2).
bool IsEnvironmental(const agent_core::LlmErrorFacts& facts) {
  if (facts.explicit_abort || facts.timeout) return true;
  for (const agent_core::LlmSignal signal :
       {agent_core::LlmSignal::kNetwork, agent_core::LlmSignal::kUsageLimit,
        agent_core::LlmSignal::kCreditsExhausted, agent_core::LlmSignal::kTpmRateLimit}) {
    if (agent_core::HasSignal(facts, signal)) return true;
  }
  const int status = facts.http_status;
  if (status == 401 || status == 403 || status == 404 || status == 429 || status == 529) return true;
  switch (agent_core::ToMetricErrorKind(facts)) {
    case agent_core::LlmMetricKind::kAbort:
    case agent_core::LlmMetricKind::kTimeout:
    case agent_core::LlmMetricKind::kRateLimited:
    case agent_core::LlmMetricKind::kTpmRateLimited:
    case agent_core::LlmMetricKind::kUsageLimit:
    case agent_core::LlmMetricKind::kCreditsExhausted:
    case agent_core::LlmMetricKind::kAuth:
    case agent_core::LlmMetricKind::kNotFound:
    case agent_core::LlmMetricKind::kOverloaded:
    case agent_core::LlmMetricKind::kNetwork:
      return true;
    default:
      return false;
  }
}

// A refusal whose words name its category (dogfood fixes spec 5.1).
bool IsTopicRefusal(const agent_core::LlmErrorFacts& facts, const std::string& text) {
  return agent_core::HasSignal(facts, agent_core::LlmSignal::kRefusal) &&
         Matches(TopicRefusalPattern(), text);
}

// Spec 2.4, row by row: the first that matches decides; none is `unknown`.
FailureCategory ProviderCategory(const agent_core::LlmErrorFacts& facts, const std::string& text) {
  const int status = facts.http_status;
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kRefusal) ||
      agent_core::HasSignal(facts, agent_core::LlmSignal::kContentFilter)) {
    return FailureCategory::kSafety;
  }
  if (status == 400 && Matches(ContentFilterTextPattern(), text)) return FailureCategory::kSafety;
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kContextOverflow)) {
    return FailureCategory::kContextOverflow;
  }
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kImageLimit)) {
    return FailureCategory::kImageLimit;
  }
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kRequestTooLarge) || status == 413) {
    return FailureCategory::kRequestTooLarge;
  }
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kIncompleteStream)) {
    return FailureCategory::kIncompleteStream;
  }
  if (agent_core::HasSignal(facts, agent_core::LlmSignal::kEmptyResponse)) {
    return FailureCategory::kEmptyResponse;
  }
  // Another 4xx is not "another 400": with no signal it is unclassified.
  if (status == 400) return FailureCategory::kBadRequest;
  if (status >= 500) return FailureCategory::kServerError;
  return FailureCategory::kUnknown;
}

// RESEND_FIRST: resend the failed request once before rebuilding (spec 2.4, 3.4).
bool ResendFirst(FailureCategory category) {
  switch (category) {
    case FailureCategory::kServerError:
    case FailureCategory::kIncompleteStream:
    case FailureCategory::kEmptyResponse:
    case FailureCategory::kUnknown:
    case FailureCategory::kHostInternal:
    case FailureCategory::kOutputLimitExhausted:
      return true;
    default:
      return false;
  }
}

// levelOf: what the rebuild replaces (spec 4.4).
RebuildLevel LevelOf(FailureCategory category) {
  switch (category) {
    case FailureCategory::kContextOverflow:
      return RebuildLevel::kStandard;
    case FailureCategory::kRequestTooLarge:
    case FailureCategory::kImageLimit:
      return RebuildLevel::kImage;
    case FailureCategory::kSafety:
      return RebuildLevel::kSafety;
    default:
      return RebuildLevel::kTight;
  }
}

FailureClassification Classified(FailureCategory category, const std::string& text) {
  FailureClassification classification;
  classification.category = category;
  classification.level = LevelOf(category);
  classification.resend_first = ResendFirst(category);
  classification.excerpt = ExcerptOf(text);
  return classification;
}

// The failures of the host's own steps around a model request (spec 2.4, the host internal row).
// A history write that failed is not one of them: the Turn cannot be recovered after it, so it
// fails as it does today (HOST_STEP_PREFIXES / HISTORY_WRITE_PREFIXES).
bool StartsWithAny(const std::string& text, const std::vector<const char*>& prefixes) {
  for (const char* prefix : prefixes) {
    if (text.rfind(prefix, 0) == 0) return true;
  }
  return false;
}

std::string ToolsText(const std::vector<ar::ToolSpec>& tools) {
  std::string text;
  for (const ar::ToolSpec& tool : tools) {
    text += tool.name + "\n" + tool.description + "\n" + tool.parameters.dump() + "\n";
  }
  return text;
}

// checkSegmentSize (background) and sizeVerdict (synchronous limit) of segment-checks.ts.
std::string SizeVerdict(std::int64_t after, std::int64_t current, std::int64_t soft_line,
                        std::optional<std::int64_t> limit) {
  if (limit) {
    return after <= *limit && after <= current ? "fits" : "over_hard_line";
  }
  // Background results stay under 80% of S, and never grow the request.
  if (after > soft_line * 4 / 5) return "over_soft_line";
  if (after > current) return "not_smaller";
  return "fits";
}

// overSoftLineOnlyByTail: the system layer, header and retained text are within 80% of S, and the
// result is strictly smaller than the history it replaces.
bool OverSoftLineOnlyByTail(std::int64_t prefix_tokens, std::int64_t total, std::int64_t current,
                            std::int64_t soft_line) {
  return prefix_tokens <= soft_line * 4 / 5 && total < current;
}

bool ExceedsToolResultWatermark(const std::vector<ar::Message>& history) {
  std::size_t bytes = 0;
  for (const ar::Message& message : history) {
    const auto* result = std::get_if<ar::ToolResultMessage>(&message);
    if (result == nullptr) continue;
    bytes += result->text.size();
    if (bytes > kToolResultWatermarkBytes) return true;
  }
  return false;
}

bool HasToolCall(const ar::AssistantMessage& answer) {
  return answer.stop_reason == ar::StopReason::kToolUse || !ar::ToolCalls(answer).empty();
}

}  // namespace

SegmentCompactionCoordinator::SegmentCompactionCoordinator(CoordinatorOptions options)
    : options_(std::move(options)) {}

SegmentCompactionCoordinator::~SegmentCompactionCoordinator() {
  std::vector<std::pair<std::thread, std::shared_ptr<Job>>> threads;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : threads_) entry.second->abort = true;
    threads.swap(threads_);
  }
  for (auto& entry : threads) {
    if (entry.first.joinable()) entry.first.join();
  }
}

bool SegmentCompactionCoordinator::ProfileOn() const {
  return options_.profile_enabled && options_.background_compaction;
}

std::int64_t SegmentCompactionCoordinator::Now() const {
  return options_.now_ms ? options_.now_ms() : ar::NowMillis();
}

SegmentCompactionCoordinator::State& SegmentCompactionCoordinator::StateOf(
    const std::string& session_id) {
  return sessions_[session_id];
}

void SegmentCompactionCoordinator::Trace(const std::string& session_id, const std::string& turn_id,
                                         const std::string& trigger, const std::string& outcome,
                                         const std::string& reason, bool background,
                                         std::optional<std::size_t> covered_count,
                                         std::optional<std::int64_t> failure_count,
                                         std::optional<std::int64_t> duration_ms) {
  if (!options_.trace) return;
  SegmentTraceEvent event;
  event.session_id = session_id;
  event.turn_id = turn_id;
  event.trigger = trigger;
  event.outcome = outcome;
  event.reason = reason;
  event.background = background;
  event.covered_count = covered_count;
  event.failure_count = failure_count;
  event.duration_ms = duration_ms;
  options_.trace(event);
}

std::int64_t SegmentCompactionCoordinator::Measure(const std::vector<ar::Message>& messages,
                                                   const Snapshot& snapshot) const {
  return context_manager::EstimateTextTokens(snapshot.system_prompt) +
         context_manager::EstimateTextTokens(ToolsText(snapshot.tools)) +
         context_manager::EstimateMessages(messages);
}

SegmentCompactionTokenBudget SegmentCompactionCoordinator::Budget(
    const SegmentRoute& route, const std::string& system_prompt,
    const std::vector<ar::ToolSpec>& tools) const {
  SegmentContextBudgetInput input;
  input.context_window = route.model.context_window;
  input.max_output_tokens = route.model.max_tokens;
  input.system_tokens = Measure({}, Snapshot{system_prompt, tools});
  const SegmentContextBudget foreground = ResolveSegmentContextBudget(input);
  return ResolveSegmentCompactionBudget(route.model.context_window, route.model.max_tokens,
                                        foreground);
}

bool SegmentCompactionCoordinator::RetryWaiting(const State& state) const {
  return state.retry_at_ms.has_value() && Now() < *state.retry_at_ms;
}

void SegmentCompactionCoordinator::RecordFailure(State& state) {
  state.failures += 1;
  const std::vector<std::int64_t>& delays = options_.retry_delays_ms;
  std::int64_t delay = 0;
  if (!delays.empty()) {
    const std::size_t index = static_cast<std::size_t>(
                                  std::min<std::int64_t>(state.failures,
                                                         static_cast<std::int64_t>(delays.size()))) -
                              1;
    delay = delays[index];
  }
  state.retry_at_ms = Now() + delay;
}

void SegmentCompactionCoordinator::ClearFailures(State& state) const {
  state.failures = 0;
  state.retry_at_ms.reset();
}

void SegmentCompactionCoordinator::StartBackground(
    const std::string& session_id, State& state, const std::string& turn_id,
    const std::string& trigger, const SegmentRoute& route, bool cover_before, bool force,
    const std::vector<ar::Message>& history, const Snapshot& snapshot) {
  if (state.in_flight || state.ready) return;
  // A Turn-start commit sizes the result for this route until a Turn end hands one over.
  if (!state.last_route) state.last_route = route;
  ReapFinished();
  auto job = std::make_shared<Job>();
  job->session_id = session_id;
  job->turn_id = turn_id;
  job->trigger = trigger;
  job->force = force;
  job->generation = ++state.generation;
  job->prior_segment_id = state.segment_id;
  // A running Turn's own records stay outside the covered range.
  const std::size_t covered_count =
      std::min(cover_before ? state.turn_start : history.size(), history.size());
  job->input.session_id = session_id;
  job->input.covered.assign(history.begin(),
                            history.begin() + static_cast<std::ptrdiff_t>(covered_count));
  job->input.route = route;
  if (route.shared_prefix_allowed && state.captured_snapshot) {
    job->input.shared_snapshot = state.captured_snapshot;
  }
  job->input.trigger = trigger;
  const SegmentCompactionTokenBudget budget =
      Budget(route, snapshot.system_prompt, snapshot.tools);
  job->input.summary_budget = budget.shares.summary;
  job->input.recent_budget = budget.shares.recent_turns;
  state.in_flight = job;
  threads_.emplace_back(std::thread([this, job]() { RunJob(job); }), job);
}

void SegmentCompactionCoordinator::ReapFinished() {
  for (auto it = threads_.begin(); it != threads_.end();) {
    if (it->second->done) {
      if (it->first.joinable()) it->first.join();
      it = threads_.erase(it);
    } else {
      ++it;
    }
  }
}

void SegmentCompactionCoordinator::FinishJob(State& state, const std::shared_ptr<Job>& job) {
  if (state.in_flight == job) state.in_flight.reset();
  job->done = true;
  changed_.notify_all();
}

// The background rebuild itself (background.ts runBackground), on its own thread. The model call
// runs without the mutex; the result is published only if the Session still wants it.
void SegmentCompactionCoordinator::RunJob(std::shared_ptr<Job> job) {
  std::unique_lock<std::mutex> lock(mutex_);
  State& state = StateOf(job->session_id);
  if (!job->force && RetryWaiting(state)) {
    Trace(job->session_id, job->turn_id, job->trigger, "skipped", "retry_wait", true, std::nullopt,
          state.failures);
    FinishJob(state, job);
    return;
  }
  if (job->input.covered.empty()) {
    FinishJob(state, job);
    return;
  }
  Trace(job->session_id, job->turn_id, job->trigger, "started", "", true,
        job->input.covered.size());
  job->input.started_ms = Now();
  const GenerateInput input = job->input;
  lock.unlock();
  std::optional<Generated> result;
  std::string failure;
  try {
    result = Generate(input, &job->abort);
  } catch (const std::exception& error) {
    failure = error.what();
  }
  lock.lock();
  if (state.generation != job->generation) {
    FinishJob(state, job);
    return;
  }
  if (result) {
    result->prior_segment_id = job->prior_segment_id;
    state.ready = *result;
    Trace(job->session_id, job->turn_id, job->trigger, "ready", "", true,
          state.ready->covered_count);
  } else {
    // A stop of the Session's rebuild is not a failure of it.
    if (job->abort.load()) {
      FinishJob(state, job);
      return;
    }
    RecordFailure(state);
    const std::int64_t elapsed = std::max<std::int64_t>(0, Now() - job->input.started_ms);
    Trace(job->session_id, job->turn_id, job->trigger, "failed", failure, true,
          job->input.covered.size(), state.failures, elapsed);
  }
  FinishJob(state, job);
}

void SegmentCompactionCoordinator::DiscardLocked(State& state, const std::string& session_id,
                                                 const std::string& reason,
                                                 const std::string& turn_id) {
  const bool has_pending = state.ready.has_value();
  const std::string pending_trigger = has_pending ? state.ready->trigger : std::string();
  const std::shared_ptr<Job> running = state.in_flight;
  state.generation += 1;
  if (running) running->abort = true;
  state.in_flight.reset();
  state.ready.reset();
  // A ledger delta stays written (spec 11.7); the in-memory result does not.
  if (has_pending) {
    Trace(session_id, turn_id, pending_trigger, "voided", reason, true);
  } else if (running) {
    Trace(session_id, turn_id, running->trigger, "voided", reason, true);
  }
}

void SegmentCompactionCoordinator::RejectPending(State& state, const std::string& session_id,
                                                 const std::string& reason,
                                                 const std::string& turn_id) {
  RecordFailure(state);
  DiscardLocked(state, session_id, reason, turn_id);
}

SegmentCompactionCoordinator::Generated SegmentCompactionCoordinator::Generate(
    const GenerateInput& input, const std::atomic<bool>* abort) {
  if (!input.route.provider) throw CheckpointFailure("provider_unavailable");
  ControlInput control;
  control.index = BuildMessageIndex(input.covered);
  control.summary_budget_tokens = input.summary_budget;
  const auto isolated_request = [&input, &control]() {
    ar::Context request;
    request.system_prompt = SegmentProtocol();
    request.messages = IsolatedTranscript(input.covered);
    request.messages.push_back(ar::UserMessage{BuildControlText(control), ar::NowMillis()});
    return request;
  };
  ar::StreamCallbacks callbacks;
  callbacks.abort = abort;
  // Match checkpointMaxOutputTokens in the reference: this rewrite is bounded by the smaller of
  // the model's limit and the greater of 4/5 reserveTokens and 1/8 contextWindow.
  ar::ModelConfig checkpoint_model = input.route.model;
  checkpoint_model.max_tokens = context_manager::CheckpointMaxOutputTokens(
      context_manager::Defaults().reserve_tokens, checkpoint_model.max_tokens,
      checkpoint_model.context_window);
  const bool lowers_effort = checkpoint_model.reasoning && !checkpoint_model.effort.empty() &&
                             checkpoint_model.effort != "off" &&
                             checkpoint_model.effort != "minimal" &&
                             checkpoint_model.effort != "low";
  checkpoint_model.session_id.clear();
  if (lowers_effort) checkpoint_model.effort = "low";
  const auto require_response = [abort](const ar::AssistantMessage& response) {
    if (response.stop_reason == ar::StopReason::kAborted || (abort != nullptr && abort->load())) {
      throw CheckpointFailure("aborted");
    }
    if (response.stop_reason == ar::StopReason::kError) {
      throw CheckpointFailure("provider_error");
    }
  };
  ar::AssistantMessage answer;
  if (input.route.shared_prefix_allowed && input.shared_snapshot && !lowers_effort) {
    checkpoint_model.session_id = input.session_id;
    // This is the same request prefix captured at BeforeLlm: do not isolate or otherwise rewrite
    // its messages, system prompt or tools; the one wrapped control message is the only addition.
    ar::Context shared_request;
    shared_request.system_prompt = input.shared_snapshot->system_prompt;
    shared_request.tools = input.shared_snapshot->tools;
    shared_request.messages = input.covered;
    const std::int64_t timestamp = input.covered.empty()
                                       ? 0
                                       : std::visit([](const auto& message) {
                                           return message.timestamp_ms;
                                         },
                                         input.covered.back());
    shared_request.messages.push_back(
        ar::UserMessage{BuildSharedPrefixControlText(control), timestamp});
    answer = input.route.provider->Stream(checkpoint_model, shared_request, callbacks);
    require_response(answer);
    // A tool call says nothing about the checkpoint candidate. Retry that exact candidate once in
    // the isolated protocol shape; provider errors, aborts and empty answers do not reach here.
    if (HasToolCall(answer)) {
      checkpoint_model.session_id.clear();
      answer = input.route.provider->Stream(checkpoint_model, isolated_request(), callbacks);
    }
  } else {
    answer = input.route.provider->Stream(checkpoint_model, isolated_request(), callbacks);
  }
  require_response(answer);
  if (HasToolCall(answer)) throw CheckpointFailure("tool_call");
  const std::string text = ar::TextOf(answer);
  if (shared::Trim(text).empty()) throw CheckpointFailure("empty");
  // A format error propagates with the broken rule as its message.
  const ParsedCheckpoint parsed = ParseCheckpoint(text);

  std::optional<std::int64_t> last_turn_at;
  for (const ar::Message& message : input.covered) {
    if (const auto* user = std::get_if<ar::UserMessage>(&message)) {
      if (!context_manager::IsCompactionSummaryMessage(message)) last_turn_at = user->timestamp_ms;
    }
  }
  const std::string summary =
      CutSummaryToBudget(RenderSummary(parsed.sections), input.summary_budget);
  const std::string header = RenderHandoffHeader(
      summary, input.started_ms, last_turn_at ? &*last_turn_at : nullptr);
  context_manager::CompactionSummary record;
  record.summary = header;
  record.timestamp = input.started_ms;

  Generated generated;
  generated.segment_id = shared::NewUuid();
  generated.trigger = input.trigger;
  generated.covered_count = input.covered.size();
  generated.covered_digest = Fingerprint(input.covered);
  generated.prefix.push_back(context_manager::MakeCompactionSummaryMessage(record));
  for (ar::Message& message : RetainRecentTurns(input.covered, input.recent_budget)) {
    generated.prefix.push_back(std::move(message));
  }
  return generated;
}

SegmentCompactionCoordinator::Generated SegmentCompactionCoordinator::GenerateUnlocked(
    std::unique_lock<std::mutex>& lock, const GenerateInput& input,
    const std::atomic<bool>* abort) {
  lock.unlock();
  try {
    Generated generated = Generate(input, abort);
    lock.lock();
    return generated;
  } catch (...) {
    lock.lock();
    throw;
  }
}

std::optional<std::string> SegmentCompactionCoordinator::PrefixConflict(
    const Generated& generated, const State& state, const std::vector<ar::Message>& active) const {
  if (generated.prior_segment_id != state.segment_id) return "segment_changed";
  if (active.size() < generated.covered_count) return "prefix_changed";
  const std::vector<ar::Message> head(active.begin(),
                                      active.begin() + static_cast<std::ptrdiff_t>(
                                                           generated.covered_count));
  if (Fingerprint(head) != generated.covered_digest) return "prefix_changed";
  return std::nullopt;
}

SegmentCompactionCoordinator::Prepared SegmentCompactionCoordinator::PrepareCommit(
    const Generated& generated, const std::vector<ar::Message>& active,
    std::int64_t extra_tokens, const SegmentRoute& route, const Snapshot& snapshot,
    std::optional<std::int64_t> limit, bool commit_tail_over_soft_line,
    std::optional<std::int64_t> current_tokens) const {
  Prepared prepared;
  if (active.size() < generated.covered_count) {
    prepared.kind = Prepared::Kind::kRejected;
    prepared.reason = "prefix_changed";
    return prepared;
  }
  const SegmentCompactionTokenBudget budget =
      Budget(route, snapshot.system_prompt, snapshot.tools);
  const std::int64_t soft_line = budget.foreground.soft_line;
  const std::int64_t before = current_tokens.value_or(Measure(active, snapshot));
  std::vector<ar::Message> candidate = generated.prefix;
  candidate.insert(candidate.end(),
                   active.begin() + static_cast<std::ptrdiff_t>(generated.covered_count),
                   active.end());
  const std::int64_t projected = Measure(candidate, snapshot);
  std::string verdict = SizeVerdict(projected, before, soft_line, limit);
  if (verdict == "over_soft_line" && commit_tail_over_soft_line) {
    const std::int64_t prefix_tokens =
        std::min(projected, Measure(generated.prefix, snapshot));
    if (OverSoftLineOnlyByTail(prefix_tokens, projected, before, soft_line)) verdict = "fits";
  }
  if (verdict != "fits") {
    prepared.kind = Prepared::Kind::kRejected;
    prepared.reason = verdict;
    return prepared;
  }
  // The request under the hard line: a result that would push it over waits (11.9).
  if (projected + extra_tokens > budget.hard_line) {
    prepared.kind = Prepared::Kind::kDeferred;
    prepared.reason = "deferred";
    return prepared;
  }
  prepared.kind = Prepared::Kind::kReady;
  prepared.messages = std::move(candidate);
  return prepared;
}

void SegmentCompactionCoordinator::CommitDone(State& state, const std::string& session_id,
                                              const std::string& turn_id,
                                              const Generated& generated, bool background) {
  // The failures counted in the segment this result replaces; the new segment starts at 0.
  Trace(session_id, turn_id, generated.trigger, "committed", "", background,
        generated.covered_count, state.failures);
  ClearFailures(state);
  state.segment_id = generated.segment_id;
  state.segment_prefix_length = generated.prefix.size();
  state.ready.reset();
}

void SegmentCompactionCoordinator::ReplaceHistory(State& state,
                                                  std::vector<ar::Message>& history,
                                                  std::vector<ar::Message> replacement) const {
  // The running Turn's records after its start are kept as they are: its start moves with them.
  const std::size_t tail = history.size() > state.turn_start ? history.size() - state.turn_start : 0;
  history = std::move(replacement);
  state.turn_start = history.size() > tail ? history.size() - tail : 0;
}

bool SegmentCompactionCoordinator::TurnStartCommit(State& state, const std::string& session_id,
                                                   const std::string& turn_id,
                                                   const SegmentRoute& route,
                                                   const Snapshot& snapshot,
                                                   std::vector<ar::Message>& history) {
  if (!state.ready || history.empty()) return false;
  const Generated generated = *state.ready;
  const SegmentRoute& commit_route = state.last_route ? *state.last_route : route;
  // The Turn's own input (the last message) is not part of the active history yet (11.5).
  const std::vector<ar::Message> active(history.begin(), history.end() - 1);
  const std::vector<ar::Message> suffix{history.back()};
  if (const std::optional<std::string> conflict = PrefixConflict(generated, state, active)) {
    RejectPending(state, session_id, *conflict, turn_id);
    return false;
  }
  const Prepared prepared =
      PrepareCommit(generated, active, context_manager::EstimateMessages(suffix), commit_route,
                    snapshot, std::nullopt, true, std::nullopt);
  if (prepared.kind == Prepared::Kind::kDeferred) {
    Trace(session_id, turn_id, generated.trigger, "deferred", "hard_line_expected", true);
    return false;
  }
  if (prepared.kind == Prepared::Kind::kRejected) {
    state.ready.reset();
    RecordFailure(state);
    Trace(session_id, turn_id, generated.trigger, "failed", prepared.reason, true,
          generated.covered_count, state.failures);
    return false;
  }
  std::vector<ar::Message> replacement = prepared.messages;
  replacement.insert(replacement.end(), suffix.begin(), suffix.end());
  ReplaceHistory(state, history, std::move(replacement));
  state.turn_start_replaced = turn_id;
  CommitDone(state, session_id, turn_id, generated, true);
  return true;
}

SegmentCompactionCoordinator::CommitState SegmentCompactionCoordinator::CommitReadyInTurn(
    State& state, const std::string& session_id, const std::string& turn_id,
    const SegmentRoute& route, const Snapshot& snapshot, std::vector<ar::Message>& history,
    std::int64_t hard_line) {
  if (!state.ready) return CommitState::kNone;
  const Generated generated = *state.ready;
  if (PrefixConflict(generated, state, history)) return CommitState::kRejected;
  const Prepared prepared = PrepareCommit(generated, history, 0, route, snapshot, hard_line,
                                          false, std::nullopt);
  if (prepared.kind != Prepared::Kind::kReady) return CommitState::kRejected;
  ReplaceHistory(state, history, prepared.messages);
  CommitDone(state, session_id, turn_id, generated, true);
  return CommitState::kReplaced;
}

SegmentCompactionCoordinator::Decision SegmentCompactionCoordinator::OverHardLine(
    State& state, const SegmentCall& call, const Snapshot& snapshot, const std::string& trigger,
    bool initial, std::vector<ar::Message>& history, bool& replaced,
    const SegmentCompactionTokenBudget& budget) {
  const std::string& session_id = call.session_id;
  const std::string& turn_id = call.turn_id;
  if (initial && state.turn_start_replaced == turn_id) {
    // This Turn start already replaced the history once; it is sent while it fits.
    Trace(session_id, turn_id, trigger, "skipped", "turn_start_replaced", false);
    return Decision{};
  }
  if (state.ready) {
    if (CommitReadyInTurn(state, session_id, turn_id, call.route, snapshot, history,
                          budget.hard_line) == CommitState::kReplaced) {
      replaced = true;
      return Decision{};
    }
    // A ready result that no longer fits is dropped, and counts as a failure.
    RejectPending(state, session_id, "superseded_over_hard_line", turn_id);
  }
  StartBackground(session_id, state, turn_id, trigger, call.route, true, false, history, snapshot);
  return Decision{};
}

SegmentCompactionCoordinator::Decision SegmentCompactionCoordinator::OverInputLimit(
    std::unique_lock<std::mutex>& lock, State& state, const SegmentCall& call,
    const Snapshot& snapshot, const std::string& trigger, std::vector<ar::Message>& history,
    bool& replaced, const SegmentCompactionTokenBudget& budget) {
  const std::string& session_id = call.session_id;
  const std::string& turn_id = call.turn_id;
  const std::int64_t started_ms = Now();
  if (state.ready &&
      CommitReadyInTurn(state, session_id, turn_id, call.route, snapshot, history,
                        budget.hard_line) == CommitState::kReplaced) {
    replaced = true;
    return Decision{};
  }
  if (state.ready) {
    if (std::optional<Decision> merged = MergeReadyIntoHardLine(
            lock, state, call, snapshot, trigger, history, replaced, started_ms, budget)) {
      return *merged;
    }
  }
  StartBackground(session_id, state, turn_id, trigger, call.route, true, true, history, snapshot);
  WaitForRebuild(lock, state, call.cancel, WaitLeft(started_ms));
  if (state.ready) {
    if (CommitReadyInTurn(state, session_id, turn_id, call.route, snapshot, history,
                          budget.hard_line) == CommitState::kReplaced) {
      replaced = true;
      return Decision{};
    }
    RejectPending(state, session_id, "over_hard_line", turn_id);
    return HandOverAfterWait(call, trigger, started_ms, "over_hard_line");
  }
  return HandOverAfterWait(call, trigger, started_ms,
                           state.in_flight ? "wait_timeout" : "rebuild_failed");
}

std::optional<SegmentCompactionCoordinator::Decision>
SegmentCompactionCoordinator::MergeReadyIntoHardLine(
    std::unique_lock<std::mutex>& lock, State& state, const SegmentCall& call,
    const Snapshot& snapshot, const std::string& trigger, std::vector<ar::Message>& history,
    bool& replaced, std::int64_t started_ms, const SegmentCompactionTokenBudget& budget) {
  const std::string& session_id = call.session_id;
  const std::string& turn_id = call.turn_id;
  const Generated pending = *state.ready;
  const std::size_t tail_start = state.turn_start;
  // The result must still cover a prefix of the history that the running Turn does not touch.
  if (PrefixConflict(pending, state, history) || tail_start < pending.covered_count) {
    RejectPending(state, session_id, "hard_line_rebuild", turn_id);
    return std::nullopt;
  }
  state.ready.reset();
  const std::uint64_t generation = state.generation;
  // The base is the pending result applied over the history (11.5); the rebuild covers all of it
  // before the running Turn's records.
  std::vector<ar::Message> base = pending.prefix;
  base.insert(base.end(), history.begin() + static_cast<std::ptrdiff_t>(pending.covered_count),
              history.end());
  const std::size_t base_turn_start = pending.prefix.size() + (tail_start - pending.covered_count);
  GenerateInput input;
  input.session_id = session_id;
  input.covered.assign(base.begin(), base.begin() + static_cast<std::ptrdiff_t>(base_turn_start));
  input.route = call.route;
  if (call.route.shared_prefix_allowed && state.captured_snapshot) {
    input.shared_snapshot = state.captured_snapshot;
  }
  input.trigger = "hard_line";
  input.summary_budget = budget.shares.summary;
  input.recent_budget = budget.shares.recent_turns;
  input.started_ms = Now();
  try {
    Generated merged = GenerateUnlocked(lock, input, call.cancel);
    merged.prior_segment_id = state.segment_id;
    // The candidate is weighed on the base but compared with the history it replaces.
    const Prepared prepared = PrepareCommit(merged, base, 0, call.route, snapshot,
                                            budget.hard_line, false, Measure(history, snapshot));
    if (prepared.kind != Prepared::Kind::kReady) {
      throw CheckpointFailure(prepared.reason.empty() ? "deferred" : prepared.reason);
    }
    ReplaceHistory(state, history, prepared.messages);
    CommitDone(state, session_id, turn_id, merged, true);
    Trace(session_id, turn_id, trigger, "merged", "hard_line", true, merged.covered_count);
    replaced = true;
    return Decision{};
  } catch (const std::exception& error) {
    // A stop puts the result back for a later Turn start; the merge itself is lost.
    if (call.cancel && call.cancel->load() && state.generation == generation &&
        !state.in_flight) {
      state.ready = pending;
    }
    return HandOverAfterWait(call, trigger, started_ms, error.what());
  }
}

SegmentCompactionCoordinator::Decision SegmentCompactionCoordinator::HandOverAfterWait(
    const SegmentCall& call, const std::string& trigger, std::int64_t started_ms,
    const std::string& reason) {
  const std::int64_t elapsed = std::max<std::int64_t>(0, Now() - started_ms);
  const bool stopped = call.cancel != nullptr && call.cancel->load();
  Trace(call.session_id, call.turn_id, trigger, "failed", stopped ? "aborted" : reason, false,
        std::nullopt, std::nullopt, elapsed);
  Decision decision;
  decision.hand_over = true;
  if (stopped) {
    decision.reason = "aborted";
    return decision;
  }
  decision.reason = reason;
  decision.time_limit_ms = std::max<std::int64_t>(0, options_.foreground_limit_ms - elapsed);
  return decision;
}

void SegmentCompactionCoordinator::WaitForRebuild(std::unique_lock<std::mutex>& lock, State& state,
                                                  const std::atomic<bool>* cancel,
                                                  std::int64_t ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (state.in_flight && !(cancel != nullptr && cancel->load())) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    changed_.wait_until(lock, std::min(deadline, now + kWaitSlice));
  }
}

std::int64_t SegmentCompactionCoordinator::WaitLeft(std::int64_t started_ms) const {
  return std::max<std::int64_t>(0, options_.foreground_wait_ms - (Now() - started_ms));
}

std::optional<SegmentOutcome> SegmentCompactionCoordinator::BeforeLlm(const SegmentCall& call) {
  if (!ProfileOn() || call.context == nullptr) return std::nullopt;
  std::unique_lock<std::mutex> lock(mutex_);
  State& state = StateOf(call.session_id);
  const Snapshot snapshot{call.context->system_prompt, call.context->tools};
  // BeforeLlm is the captured main request snapshot used by shared-prefix checkpoint requests.
  if (!call.recovery) state.captured_snapshot = snapshot;
  // A request that repeats no failed request follows an answered one: the resend recovered (12.1).
  if (state.resend_pending && !call.recovery) {
    state.resend_pending = false;
    EmergencyRecord record;
    record.action = "resend";
    record.category = state.emergency_category;
    record.level = state.emergency_level;
    record.started_ms = state.emergency_started_ms;
    record.result = "recovered";
    Report(call.session_id, call.turn_id, record);
  }
  if (call.recovery) {
    // The provider rejected the request for its size. The emergency rebuild (spec 3, 4) replaces
    // the history without a model call, and the request is repeated over it.
    std::vector<ar::Message> rebuilt = call.context->messages;
    const std::int64_t before = Measure(rebuilt, snapshot);
    std::string reason;
    if (ProfileOn() && options_.emergency_rebuild &&
        EmergencyRebuild(state, call, snapshot, rebuilt, reason)) {
      SegmentOutcome outcome;
      outcome.kind = SegmentOutcomeKind::kContinue;
      outcome.replaced = true;
      outcome.messages = std::move(rebuilt);
      outcome.tokens_before = before;
      outcome.tokens_after = Measure(outcome.messages, snapshot);
      return outcome;
    }
    // Otherwise the default compaction recovers it, and a pending background result is discarded
    // (11.8, 10.5).
    DiscardLocked(state, call.session_id, "provider_recovery", call.turn_id);
    Trace(call.session_id, call.turn_id, "provider_recovery", "delegated", "", false);
    SegmentOutcome handed;
    handed.kind = SegmentOutcomeKind::kDefault;
    handed.reason = "provider_recovery";
    handed.messages = call.context->messages;
    return handed;
  }
  std::vector<ar::Message> history = call.context->messages;
  const std::int64_t tokens_before = Measure(history, snapshot);
  bool replaced = false;
  // The first call of a Turn is its initial request; the Turn's prompt is the last message.
  const bool initial = state.current_turn != call.turn_id;
  if (initial) {
    EndIdleTrace(state, call.session_id);
    state.current_turn = call.turn_id;
    // Each Turn gets its own handling (emergency/turn.ts is one controller per Turn): a resend and
    // a rebuild are the Turn's, and a failure of the previous Turn never settles this one's.
    state.emergency_phase = State::EmergencyPhase::kIdle;
    state.emergency_open = false;
    state.resend_pending = false;
    state.turn_start = history.empty() ? 0 : history.size() - 1;
    replaced = TurnStartCommit(state, call.session_id, call.turn_id, call.route, snapshot, history);
  }
  const SegmentCompactionTokenBudget budget =
      Budget(call.route, snapshot.system_prompt, snapshot.tools);
  Decision decision;
  const std::int64_t tokens = Measure(history, snapshot);
  if (tokens > budget.hard_line) {
    const std::string trigger = initial ? "hard_line" : "mid_turn_hard_line";
    if (tokens <= budget.provider_input_limit) {
      decision = OverHardLine(state, call, snapshot, trigger, initial, history, replaced, budget);
    } else {
      decision = OverInputLimit(lock, state, call, snapshot, trigger, history, replaced, budget);
    }
  }
  SegmentOutcome outcome;
  outcome.kind = decision.hand_over ? SegmentOutcomeKind::kDefault : SegmentOutcomeKind::kContinue;
  outcome.reason = decision.reason;
  outcome.time_limit_ms = decision.time_limit_ms;
  outcome.replaced = replaced;
  outcome.messages = history;
  if (replaced) {
    outcome.tokens_before = tokens_before;
    outcome.tokens_after = Measure(history, snapshot);
  }
  return outcome;
}

void SegmentCompactionCoordinator::EndTurn(const SegmentCall& call) {
  if (!ProfileOn() || call.context == nullptr) return;
  std::unique_lock<std::mutex> lock(mutex_);
  State& state = StateOf(call.session_id);
  const Snapshot snapshot{call.context->system_prompt, call.context->tools};
  // The Turn settled: an open emergency handling takes its result from the outcome (12.1).
  if (state.emergency_open) {
    EmergencyRecord record;
    record.action = "rebuild";
    record.category = state.emergency_category;
    record.level = state.emergency_level;
    record.started_ms = state.emergency_started_ms;
    record.affinity_rotated = state.emergency_affinity_rotated;
    if (call.turn_completed) {
      record.result = "recovered";
    } else if (call.cancel != nullptr && call.cancel->load()) {
      record.result = "stopped";
    } else {
      record.result = "retry_failed";
    }
    state.emergency_open = false;
    state.emergency_affinity_rotated = false;
    Report(call.session_id, call.turn_id, record);
  }
  // The first Turn on a new coordinator model recomputes its lines (2.6).
  const bool switched = state.last_route.has_value() &&
                        state.last_route->model.id != call.route.model.id;
  state.last_route = call.route;
  const std::vector<ar::Message>& history = call.context->messages;
  // A completed Turn ends the emergency segment's limit (3.5).
  if (call.turn_completed) state.emergency_segment_id.clear();
  // The idle trace is armed with the segment's growth so far (10.3, background.ts afterTurn).
  state.last_turn_ended_ms = Now();
  state.idle_armed = true;
  state.idle_traced = false;
  state.idle_growth.reset();
  if (state.segment_prefix_length <= history.size()) {
    const std::vector<ar::Message> added(
        history.begin() + static_cast<std::ptrdiff_t>(state.segment_prefix_length), history.end());
    state.idle_growth = std::make_pair(context_manager::EstimateMessages(added),
                                       static_cast<std::int64_t>(added.size()));
  }
  const SegmentCompactionTokenBudget budget =
      Budget(call.route, snapshot.system_prompt, snapshot.tools);
  std::string trigger;
  if (Measure(history, snapshot) > budget.foreground.soft_line) {
    trigger = switched ? "model_switch" : "soft_line";
  } else if (ExceedsToolResultWatermark(history)) {
    trigger = "tool_result_watermark";
  }
  if (!trigger.empty()) {
    StartBackground(call.session_id, state, call.turn_id, trigger, call.route, false, false,
                    history, snapshot);
  }
}

void SegmentCompactionCoordinator::DiscardPending(const std::string& session_id,
                                                  const std::string& reason,
                                                  const std::string& turn_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  DiscardLocked(StateOf(session_id), session_id, reason, turn_id);
}

bool SegmentCompactionCoordinator::EmergencyRebuild(State& state, const SegmentCall& call,
                                                    const Snapshot& snapshot,
                                                    std::vector<ar::Message>& history,
                                                    std::string& reason) {
  const std::string& session_id = call.session_id;
  const std::string& turn_id = call.turn_id;
  // Only the Turn's own failure asks for this rebuild (recover(): EMERGENCY_REBUILD_REASON); a
  // recovery of another source, or a Turn whose rebuild was made or refused, is not rebuilt.
  if (state.emergency_phase != State::EmergencyPhase::kRebuilding) {
    reason = "bunny_emergency_rebuild_not_requested";
    return false;
  }
  if (!state.emergency_segment_id.empty() && state.emergency_segment_id == state.segment_id) {
    reason = "limit_reached";
    EmergencyRecord record;
    record.action = "rebuild";
    record.category = state.emergency_category;
    record.level = state.emergency_level;
    record.started_ms = state.emergency_started_ms;
    record.result = "limit_reached";
    state.emergency_open = false;
    state.emergency_phase = State::EmergencyPhase::kRebuilt;
    Report(session_id, turn_id, record);
    return false;
  }
  if (call.cancel != nullptr && call.cancel->load()) {
    // A stopped Turn takes its failure as it is; the record settles with the Turn (12.1).
    reason = "stopped";
    return false;
  }
  const SegmentCompactionTokenBudget budget =
      Budget(call.route, snapshot.system_prompt, snapshot.tools);
  // A fixed prefix (system layer and tools) over the input limit cannot be rebuilt away (2.3).
  if (Measure({}, snapshot) > budget.provider_input_limit) {
    reason = "fixed_prefix_over_limit";
    EmergencyRecord record;
    record.action = "rebuild";
    record.category = state.emergency_category;
    record.level = state.emergency_level;
    record.started_ms = state.emergency_started_ms;
    record.result = "fixed_prefix_over_limit";
    state.emergency_open = false;
    state.emergency_phase = State::EmergencyPhase::kUnmade;
    Report(session_id, turn_id, record);
    return false;
  }
  // The running Turn's records stay verbatim; the rebuild covers the history before them.
  const std::size_t tail_start =
      state.current_turn == turn_id ? std::min(state.turn_start, history.size())
                                    : (history.empty() ? 0 : history.size() - 1);
  const std::vector<ar::Message> covered(history.begin(),
                                         history.begin() + static_cast<std::ptrdiff_t>(tail_start));
  const std::vector<ar::Message> records(
      history.begin() + static_cast<std::ptrdiff_t>(tail_start), history.end());
  const std::int64_t started_ms = Now();
  // Without a model call the header carries no summary; the retained recent turns are dropped
  // when the request still does not fit the soft line (fit.ts is not ported).
  const std::string header = RenderNoSummaryHeader(started_ms);
  std::vector<ar::Message> candidate;
  for (const std::int64_t recent_budget : {budget.shares.recent_turns, std::int64_t{0}}) {
    Generated generated;
    context_manager::CompactionSummary record;
    record.summary = header;
    record.timestamp = started_ms;
    generated.prefix.push_back(context_manager::MakeCompactionSummaryMessage(record));
    for (ar::Message& message : RetainRecentTurns(covered, recent_budget)) {
      generated.prefix.push_back(std::move(message));
    }
    candidate = generated.prefix;
    candidate.insert(candidate.end(), records.begin(), records.end());
    if (Measure(candidate, snapshot) <= budget.foreground.soft_line) break;
    candidate.clear();
  }
  if (candidate.empty()) {
    // The rebuilt request does not fit the soft line: the rebuild is not made (4.6). The Turn's
    // request fails on purpose and reports the failure the rebuild replaced (2.3, 3.7).
    reason = "over_soft_line";
    EmergencyRecord record;
    record.action = "rebuild";
    record.category = state.emergency_category;
    record.level = state.emergency_level;
    record.started_ms = state.emergency_started_ms;
    record.result = "rebuild_failed";
    record.failure_reason = reason;
    state.emergency_open = false;
    state.emergency_phase = State::EmergencyPhase::kUnmade;
    Report(session_id, turn_id, record);
    return false;
  }
  if (call.cancel != nullptr && call.cancel->load()) {
    reason = "stopped";
    return false;
  }
  // The pending background result is voided (4.8), then the rebuild commits like any other.
  DiscardLocked(state, session_id, "emergency_rebuild", turn_id);
  Generated generated;
  generated.segment_id = shared::NewUuid();
  generated.prior_segment_id = state.segment_id;
  generated.trigger = "emergency_rebuild";
  generated.covered_count = covered.size();
  generated.covered_digest = Fingerprint(covered);
  generated.prefix.assign(candidate.begin(),
                          candidate.begin() + static_cast<std::ptrdiff_t>(candidate.size() -
                                                                          records.size()));
  // The Turn's records keep their place at the end; ReplaceHistory moves the Turn start with them.
  state.turn_start = records.size();
  state.current_turn = turn_id;
  ReplaceHistory(state, history, std::move(candidate));
  CommitDone(state, session_id, turn_id, generated, false);
  state.emergency_segment_id = generated.segment_id;
  // The rebuilt segment is durable; its retry follows, and the record settles with the Turn (3.2).
  state.emergency_phase = State::EmergencyPhase::kRebuilt;
  state.emergency_affinity_rotated = true;
  return true;
}

const char* FailureCategoryName(FailureCategory category) { return CategoryName(category); }

const char* RebuildLevelName(RebuildLevel level) { return LevelName(level); }

std::optional<FailureClassification> ClassifyFailure(const SegmentFailure& failure) {
  // An afterLlmCall hook's `fail`, or one that threw: the host's own step (spec 2.4).
  if (failure.kind == SegmentFailureKind::kResponseRejected) {
    const FailureCategory category = failure.reason == kOutputLimitExhaustedReason
                                         ? FailureCategory::kOutputLimitExhausted
                                         : FailureCategory::kHostInternal;
    return Classified(category, failure.reason);
  }
  if (failure.kind == SegmentFailureKind::kHookError) {
    return Classified(FailureCategory::kHostInternal, failure.reason);
  }
  if (failure.message == nullptr) return std::nullopt;
  const ar::AssistantMessage& message = *failure.message;
  const std::string text = message.error_message.value_or("");
  if (StartsWithAny(text, {"before_llm_checkpoint_persistence_failed:",
                           "before_llm_append_persistence_failed:"})) {
    return std::nullopt;
  }
  if (StartsWithAny(text, {"before_llm_checkpoint_aborted:", "after_commit append message invalid:",
                           "after_llm_call_failed:"})) {
    return Classified(FailureCategory::kHostInternal, text);
  }
  const bool length = message.stop_reason == ar::StopReason::kLength;
  agent_core::NormalizedLlmError normalized =
      agent_core::NormalizeLlmError(text, message.http_status, false, length);
  if (failure.transport_failure) {
    normalized.facts.signals.insert(agent_core::LlmSignal::kNetwork);
  }
  const agent_core::LlmErrorFacts& facts = normalized.facts;
  // A new context cannot fix an environmental failure, nor a refusal that names its category.
  if (IsEnvironmental(facts) || IsTopicRefusal(facts, normalized.message)) return std::nullopt;
  return Classified(ProviderCategory(facts, normalized.message), normalized.message);
}

void SegmentCompactionCoordinator::Report(const std::string& session_id,
                                          const std::string& turn_id,
                                          const EmergencyRecord& record) {
  if (options_.trace) {
    SegmentTraceEvent event;
    event.session_id = session_id;
    event.turn_id = turn_id;
    event.event = "bunny.emergency";
    event.trigger = record.action;
    event.outcome = record.result;
    event.reason = record.failure_reason.empty() ? CategoryName(record.category)
                                                 : record.failure_reason;
    event.background = false;
    event.duration_ms = std::max<std::int64_t>(0, Now() - record.started_ms);
    event.action = record.action;
    event.category = CategoryName(record.category);
    event.level = LevelName(record.level);
    event.result = record.result;
    event.failure_reason = record.failure_reason;
    event.error_code = record.error_code;
    event.affinity_rotated = record.affinity_rotated;
    options_.trace(event);
  }
  // Metrics never change the Turn: the labels are enums only (spec 12.3).
  if (options_.metric) {
    SegmentMetricEvent event;
    event.name = "bunny_emergency_rebuild_total";
    event.session_id = session_id;
    event.turn_id = turn_id;
    event.category = CategoryName(record.category);
    event.action = record.action;
    event.level = LevelName(record.level);
    event.result = record.result;
    options_.metric(event);
  }
}

SegmentCompactionCoordinator::FailureAction SegmentCompactionCoordinator::OnTurnFailure(
    const SegmentFailure& failure) {
  if (!ProfileOn() || !options_.emergency_rebuild) {
    return FailureAction::kContinue;
  }
  if (failure.cancel != nullptr && failure.cancel->load()) return FailureAction::kContinue;
  std::lock_guard<std::mutex> lock(mutex_);
  State& state = StateOf(failure.session_id);
  // A failure once the Turn's rebuild was asked for: the rebuild itself failed, so the Turn reports
  // the failure it replaced (2.3, 3.7). One rebuild per Turn; its retry failing ends the Turn
  // (3.5, 3.6).
  if (state.emergency_phase == State::EmergencyPhase::kRebuilding ||
      state.emergency_phase == State::EmergencyPhase::kUnmade) {
    if (state.emergency_phase == State::EmergencyPhase::kRebuilding) {
      EmergencyRecord record;
      record.action = "rebuild";
      record.category = state.emergency_category;
      record.level = state.emergency_level;
      record.started_ms = state.emergency_started_ms;
      record.result = "rebuild_failed";
      record.failure_reason = "commit_failed";
      Report(failure.session_id, failure.turn_id, record);
    }
    state.emergency_open = false;
    state.emergency_phase = State::EmergencyPhase::kRebuilt;
    return FailureAction::kRestore;
  }
  if (state.emergency_phase == State::EmergencyPhase::kRebuilt) return FailureAction::kContinue;
  // A recovery the runner would refuse is never asked for, so nothing is traced.
  if (!failure.recoverable) return FailureAction::kContinue;
  if (failure.message == nullptr && failure.kind == SegmentFailureKind::kProviderError) {
    return FailureAction::kContinue;
  }
  const std::optional<FailureClassification> classification = ClassifyFailure(failure);
  if (!classification) return FailureAction::kContinue;
  if (classification->resend_first && state.resent_turn != failure.turn_id) {
    state.resent_turn = failure.turn_id;
    state.resend_pending = true;
    // The resend's own record carries the classification until it settles (12.1).
    state.emergency_category = classification->category;
    state.emergency_level = classification->level;
    state.emergency_started_ms = Now();
    EmergencyRecord record;
    record.action = "resend";
    record.category = classification->category;
    record.level = classification->level;
    record.started_ms = Now();
    record.result = "resent";
    Report(failure.session_id, failure.turn_id, record);
    return FailureAction::kResend;
  }
  // The segment limit of an earlier emergency rebuild: the Turn fails as it does today (3.5).
  if (!state.emergency_segment_id.empty() && state.emergency_segment_id == state.segment_id) {
    state.emergency_turn = failure.turn_id;
    state.emergency_phase = State::EmergencyPhase::kRebuilt;
    EmergencyRecord record;
    record.action = "rebuild";
    record.category = classification->category;
    record.level = classification->level;
    record.started_ms = Now();
    record.result = "limit_reached";
    Report(failure.session_id, failure.turn_id, record);
    return FailureAction::kContinue;
  }
  state.emergency_turn = failure.turn_id;
  state.emergency_phase = State::EmergencyPhase::kRebuilding;
  state.emergency_open = true;
  state.emergency_started_ms = Now();
  state.emergency_category = classification->category;
  state.emergency_level = classification->level;
  return FailureAction::kRebuild;
}

void SegmentCompactionCoordinator::EmitIdle(const SegmentIdleEvent& event) const {
  if (options_.idle_trace) options_.idle_trace(event);
}

void SegmentCompactionCoordinator::EndIdleTrace(State& state, const std::string& session_id) {
  if (!state.idle_armed) return;
  const bool traced = state.idle_traced && state.last_turn_ended_ms.has_value();
  state.idle_armed = false;
  state.idle_traced = false;
  if (!traced) return;
  SegmentIdleEvent event;
  event.session_id = session_id;
  event.phase = "resumed";
  event.idle_ms = std::max<std::int64_t>(0, Now() - *state.last_turn_ended_ms);
  event.continued = true;
  EmitIdle(event);
}

void SegmentCompactionCoordinator::CheckIdle(const std::string& session_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  State& state = StateOf(session_id);
  if (!state.idle_armed || state.idle_traced || !state.last_turn_ended_ms) return;
  if (Now() - *state.last_turn_ended_ms < options_.idle_trace_ms) return;
  state.idle_traced = true;
  SegmentIdleEvent event;
  event.session_id = session_id;
  event.phase = "idle";
  event.idle_ms = options_.idle_trace_ms;
  event.continued = false;
  if (state.idle_growth) {
    event.segment_growth_tokens = state.idle_growth->first;
    event.segment_growth_messages = state.idle_growth->second;
  }
  EmitIdle(event);
}

ContextReset SegmentCompactionCoordinator::ResetContext(
    const SegmentCall& call, const std::optional<std::vector<ResetUnrepliedMessage>>& unreplied) {
  std::lock_guard<std::mutex> lock(mutex_);
  State& state = StateOf(call.session_id);
  const std::int64_t now = Now();
  const std::vector<ar::Message> records =
      call.context != nullptr ? call.context->messages : std::vector<ar::Message>{};
  ContextReset reset;
  reset.messages_before = records.size();
  reset.tokens_before = context_manager::EstimateMessages(records);
  const std::string header =
      RenderResetHeader(ResetNote(FormatTime(now), unreplied), now);
  context_manager::CompactionSummary record;
  record.summary = header;
  record.tokens_before = reset.tokens_before;
  record.timestamp = now;
  reset.messages.push_back(context_manager::MakeCompactionSummaryMessage(record));
  reset.tokens_after = context_manager::EstimateMessages(reset.messages);
  // The reset voids pending results (4.4) and starts a new segment with no limit (context reset
  // spec 4.4): the new segment's prefix is the header alone.
  DiscardLocked(state, call.session_id, "user_reset", call.turn_id);
  state.emergency_segment_id.clear();
  state.segment_id = shared::NewUuid();
  state.segment_prefix_length = reset.messages.size();
  state.turn_start = 0;
  ClearFailures(state);
  Trace(call.session_id, call.turn_id, "user_reset", "completed", "", false,
        reset.messages_before);
  return reset;
}

std::optional<ManualCompaction> SegmentCompactionCoordinator::CompactManual(
    const SegmentCall& call, std::size_t expected_message_count) {
  if (!ProfileOn() || call.context == nullptr) return std::nullopt;
  std::unique_lock<std::mutex> lock(mutex_);
  State& state = StateOf(call.session_id);
  DiscardLocked(state, call.session_id, "manual_compact", call.turn_id);
  const std::vector<ar::Message> history = call.context->messages;
  if (history.empty() || history.size() != expected_message_count) return std::nullopt;
  const Snapshot snapshot{call.context->system_prompt, call.context->tools};
  const SegmentCompactionTokenBudget budget =
      Budget(call.route, snapshot.system_prompt, snapshot.tools);
  GenerateInput input;
  input.session_id = call.session_id;
  input.covered = history;
  input.route = call.route;
  if (call.route.shared_prefix_allowed && state.captured_snapshot) {
    input.shared_snapshot = state.captured_snapshot;
  }
  input.trigger = "manual";
  input.summary_budget = budget.shares.summary;
  input.recent_budget = budget.shares.recent_turns;
  input.started_ms = Now();
  const std::string prior_segment_id = state.segment_id;
  Generated generated;
  try {
    generated = GenerateUnlocked(lock, input, call.cancel);
  } catch (const std::exception& error) {
    Trace(call.session_id, call.turn_id, "manual", "failed", error.what(), false);
    return std::nullopt;
  }
  // A segment that changed while the checkpoint was made is not this one (expectedSegmentId).
  if (state.segment_id != prior_segment_id) {
    Trace(call.session_id, call.turn_id, "manual", "failed", "segment_changed", false);
    return std::nullopt;
  }
  generated.prior_segment_id = prior_segment_id;
  // The same commit as the automatic path, with no limit but the current size and the hard line.
  const Prepared prepared = PrepareCommit(generated, history, 0, call.route, snapshot,
                                          std::numeric_limits<std::int64_t>::max(), false,
                                          std::nullopt);
  if (prepared.kind != Prepared::Kind::kReady) {
    // A result the commit refuses is traced like one that threw (manual.ts traces both).
    Trace(call.session_id, call.turn_id, "manual", "failed", prepared.reason, false);
    return std::nullopt;
  }
  CommitDone(state, call.session_id, call.turn_id, generated, false);
  ManualCompaction result;
  result.tokens_before = Measure(history, snapshot);
  result.messages = prepared.messages;
  result.tokens_after = Measure(result.messages, snapshot);
  return result;
}

SegmentCompactionCoordinator::Inspection SegmentCompactionCoordinator::Inspect(
    const std::string& session_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const State& state = StateOf(session_id);
  Inspection inspection;
  inspection.failures = state.failures;
  inspection.retry_waiting = RetryWaiting(state);
  inspection.in_flight = state.in_flight != nullptr;
  inspection.ready = state.ready.has_value();
  inspection.generation = state.generation;
  inspection.segment_id = state.segment_id;
  return inspection;
}

void SegmentCompactionCoordinator::Settle(const std::string& session_id) {
  std::unique_lock<std::mutex> lock(mutex_);
  State& state = StateOf(session_id);
  while (state.in_flight) changed_.wait(lock);
}

}  // namespace mcode::agent_modules::segment_compaction
