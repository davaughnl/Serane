// Terminal output and input: the Frontend used by the REPL and one-shot mode.
#pragma once

#include <functional>

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "agent.hpp"
#include "term_markdown.hpp"

namespace ax {

class Composer;
class SessionStatus;

namespace ansi {
constexpr const char* dim = "\x1b[2m";
constexpr const char* bold = "\x1b[1m";
constexpr const char* italic = "\x1b[3m";
constexpr const char* underline = "\x1b[4m";
constexpr const char* reset = "\x1b[0m";
constexpr const char* cyan = "\x1b[36m";
constexpr const char* red = "\x1b[31m";
constexpr const char* yellow = "\x1b[33m";
constexpr const char* green = "\x1b[32m";
// Not a terminal code: marks text sent to a Term::Sink as a reply in markdown (see Term::reply).
constexpr const char* markdown = "markdown";
}  // namespace ansi

enum class ReadResult { Line, Eof, Interrupted, Woken };
// Lets something other than the user end the wait for a prompt (wake rules, see wakes.hpp).
struct IdleWait {
  int fd = -1;                    // readable when there may be something to do
  std::function<long()> timeout;  // milliseconds until something is due, or -1
  std::function<bool()> ready;    // whether to stop waiting: read_prompt then returns Woken
};
// Reads one line from stdin; a SIGINT returns Interrupted (and clears g_cancel).
// With `wait`, a line not started yet can be cut short: returns Woken when wait->ready() says so.
ReadResult read_line(std::string& out, const IdleWait* wait = nullptr);
// Reads a prompt: trailing-backslash continuation, and on a terminal, lines that
// arrive together (a multi-line paste) stay one prompt.
ReadResult read_prompt(std::string& out, class Term& term, const IdleWait* wait = nullptr);
// Approval prompts read only what the user types after the question: drop any
// typed-ahead or pasted input first.
void discard_pending_input();
// Approvals need a person at a terminal.
bool can_ask_user();
// While an interface draws the whole screen and reads every key itself, nothing else may ask the user
// by reading the terminal: can_ask_user() is false.
void set_screen_owned(bool owned);

// Thread-safe printer that tracks whether the cursor is at a line start.
class Term {
 public:
  explicit Term(bool color) : color_(color) {}
  void out(std::string_view s);  // control characters are shown, not sent to the terminal
  // Lines of a diff or of what is being approved, all of them.
  void diff(const std::vector<DiffLine>& lines);
  void style(const char* code);
  // Sends terminal control codes as they are: never text from anyone else.
  void control(const std::string& codes);
  void ensure_newline();
  void styled(const char* code, std::string_view s);
  // First few lines of `text`, indented under a tool call.
  void preview(const std::string& text, bool error, int max_lines = 4);
  // A whole reply from the model, in markdown: drawn as that, or without colour printed as it is.
  void reply(std::string_view text);
  void prompt(const std::string& text);  // a message from the user that the terminal didn't echo
  bool color() const { return color_; }
  void mark_line_start() { last_ = '\n'; }

  // Sends what would be printed here instead, with the style it would have (an ansi:: code, or null).
  // For an interface that draws the screen itself. Control codes are dropped. Empty prints again.
  using Sink = std::function<void(std::string_view text, const char* style)>;
  // `reports` gets what report() is given.
  void set_sink(Sink sink, std::function<void(const std::string&)> reports = {});
  // Sends the terminal a sequence that draws nothing, whoever draws the screen.
  void report(const std::string& sequence);

 private:
  std::recursive_mutex mu_;
  Sink sink_;
  std::function<void(const std::string&)> reports_;
  const char* style_ = nullptr;
  bool color_;
  char last_ = '\n';
};

class TerminalFrontend : public Frontend {
 public:
  TerminalFrontend(Term& term, bool show_thinking);

  void block_start(const std::string& type) override;
  void text_delta(std::string_view text) override;
  void thinking_delta(std::string_view text) override;
  void tool_writing(const Writing& progress) override;
  void tool_output(const std::string& id, std::string_view text) override;
  void block_stop(const json::Value& block) override;
  void reply_discarded() override;
  void tool_start(const std::string& id, const std::string& name, const json::Value& input) override;
  Approval approve(const std::string& id, const std::string& name, const json::Value& input, const std::string& about,
                   std::string& feedback) override;
  void tool_end(const std::string& id, const std::string& name, const json::Value& input,
                const ToolResult& result) override;
  void notice(Level level, const std::string& message) override;
  void turn_end(const TurnStats& stats) override;
  void files_changed(size_t files) override;
  std::vector<std::string> take_messages() override;
  const std::atomic<bool>* send_now() const override;
  // Lets the user queue messages during turns.
  void set_composer(Composer* composer) { composer_ = composer; }
  // Told what the agent is doing, for the terminal.
  void set_status(SessionStatus* status) { status_ = status; }
  void task_start(const std::string& id, const std::string& title) override;
  void task_end(const std::string& id) override;
  void turn_started() { asked_ = std::chrono::steady_clock::now(); }  // by the user

 private:
  void end_thinking();
  void end_reply();
  void notify(const std::string& what);  // if the user has had time to look elsewhere
  TermMarkdown markdown_;
  std::chrono::steady_clock::time_point asked_ = std::chrono::steady_clock::now();  // when the user last did something
  Composer* composer_ = nullptr;
  SessionStatus* status_ = nullptr;
  Term& t_;
  bool show_thinking_;
  bool in_thinking_ = false;
};

std::string fmt_tokens(int64_t n);

}  // namespace ax
