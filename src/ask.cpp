#include "ask.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>

namespace ax {

using json::Object;
using json::Value;

namespace {
constexpr size_t kPreview = 500;  // bytes of a tool's result
}

void AskReport::take_stdout() {
  std::fflush(stdout);
  out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
  dup2(STDERR_FILENO, STDOUT_FILENO);
}

void AskReport::ask_nothing_unseen() {
  if (out < 0 || isatty(STDERR_FILENO)) return;
  const int null = open("/dev/null", O_RDONLY);
  dup2(null, STDIN_FILENO);
  close(null);
}

void AskReport::write(int exit_code) {
  if (out < 0) return;
  if (error.empty() && exit_code) error = !warning.empty() ? warning : !stop_reason.empty() ? stop_reason : "failed; see stderr";
  const Value object(Object{
      {"final_output", final_output},
      {"session_id", session_id.empty() ? Value() : Value(session_id)},
      {"tool_calls", tool_calls},
      {"denied_approvals", denied_approvals},
      {"usage", Object{{"input_tokens", usage.input},
                       {"output_tokens", usage.output},
                       {"cache_read_tokens", usage.cache_read},
                       {"cache_write_tokens", usage.cache_write}}},
      {"cost_usd", cost ? Value(*cost) : Value()},
      {"stop_reason", stop_reason.empty() ? Value() : Value(stop_reason)},
      {"exit_code", exit_code},
      {"error", exit_code ? Value(error) : Value()},
  });
  const std::string line = object.dump() + "\n";
  for (size_t done = 0; done < line.size();) {
    const ssize_t n = ::write(out, line.data() + done, line.size() - done);
    if (n <= 0) break;
    done += static_cast<size_t>(n);
  }
  close(out);
  out = -1;
}

void AskFrontend::text_delta(std::string_view text) {
  r_.final_output += text;
  TerminalFrontend::text_delta(text);
}

void AskFrontend::reply_discarded() {
  r_.final_output.resize(kept_);
  TerminalFrontend::reply_discarded();
}

// What the model said before calling a tool isn't its final answer.
void AskFrontend::tool_start(const std::string& id, const std::string& name, const Value& input) {
  r_.final_output.clear();
  kept_ = 0;
  TerminalFrontend::tool_start(id, name, input);
}

void AskFrontend::tool_running(const std::string& id) { running_[id] = std::chrono::steady_clock::now(); }

void AskFrontend::tool_end(const std::string& id, const std::string& name, const Value& input, const ToolResult& result) {
  int64_t ms = 0;  // stays 0 for a call that was refused, and so never ran
  if (const auto it = running_.find(id); it != running_.end()) {
    ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - it->second).count();
    running_.erase(it);
  }
  r_.tool_calls.push_back(Object{{"name", name},
                                 {"input", input},
                                 {"is_error", result.is_error},
                                 {"duration_ms", ms},
                                 {"preview", clip_text(result.text, kPreview)}});
  TerminalFrontend::tool_end(id, name, input, result);
}

Frontend::Approval AskFrontend::approve(const std::string& id, const std::string& name, const Value& input,
                                        const std::string& about, std::string& feedback) {
  const Approval answer = TerminalFrontend::approve(id, name, input, about, feedback);
  if (answer == Approval::Deny) r_.denied_approvals.push_back(Object{{"name", name}, {"input", input}});
  return answer;
}

void AskFrontend::notice(Level level, const std::string& message) {
  if (level == Level::Error) r_.error = message;
  if (level == Level::Warn) r_.warning = message;
  TerminalFrontend::notice(level, message);
}

void AskFrontend::turn_end(const TurnStats& stats) {
  r_.stop_reason = stats.stop_reason;
  r_.usage = stats.usage;
  r_.cost = stats.cost;
  TerminalFrontend::turn_end(stats);
}

}  // namespace ax
