// `serane ask [--json] "prompt"`: one prompt for scripts, with the result as one JSON object.
#pragma once

#include <chrono>
#include <map>
#include <string>

#include "term_ui.hpp"

namespace ax {

// What --json prints. Gathered while the prompt runs; printed once, however the run ends.
struct AskReport {
  // Keeps stdout for the object, and sends all else written there to stderr.
  void take_stdout();
  // Nobody can see a question on a stderr that isn't a terminal, so nothing is asked: stdin is closed
  // off, and every question is answered no. Call it once the prompt has been read.
  void ask_nothing_unseen();
  // Prints the object and closes that stdout, so it is printed once.
  void write(int exit_code);

  std::string final_output, session_id, error, warning, stop_reason;
  json::Array tool_calls, denied_approvals;
  Usage usage;
  std::optional<double> cost;
  int out = -1;  // the real stdout, with --json
};

// The terminal frontend, noting what goes into the report.
class AskFrontend : public TerminalFrontend {
 public:
  AskFrontend(Term& term, bool show_thinking, AskReport& report) : TerminalFrontend(term, show_thinking), r_(report) {}

  void text_delta(std::string_view text) override;
  void reply_discarded() override;
  void reply_continues() override { kept_ = r_.final_output.size(); }
  void tool_start(const std::string& id, const std::string& name, const json::Value& input) override;
  void tool_running(const std::string& id) override;
  void tool_end(const std::string& id, const std::string& name, const json::Value& input,
                const ToolResult& result) override;
  Approval approve(const std::string& id, const std::string& name, const json::Value& input, const std::string& about,
                   std::string& feedback) override;
  void notice(Level level, const std::string& message) override;
  void turn_end(const TurnStats& stats) override;

 private:
  AskReport& r_;
  std::map<std::string, std::chrono::steady_clock::time_point> running_;  // by call id
  size_t kept_ = 0;  // of final_output: the cut-off replies that a discarded one carried on from
};

}  // namespace ax
