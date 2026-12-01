// The agent loop: stream a response, run requested tools, repeat.
// Output and approvals go through a Frontend (terminal UI or ACP).
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "feedback.hpp"
#include "http.hpp"
#include "instructions.hpp"
#include "json.hpp"
#include "process.hpp"
#include "session.hpp"
#include "stream.hpp"
#include "tools.hpp"

namespace ax {

class McpManager;

extern std::atomic<bool> g_cancel;  // set by SIGINT in terminal modes

struct Config {
  std::string provider = "anthropic";  // see provider.hpp
  bool responses = false;              // use the Responses API instead of the Messages API
  std::string models_url;              // "" for the usual one
  // Gives a current bearer token, for sign-ins that expire: token, error, and the token that was just rejected ("" if none).
  std::function<bool(std::string&, std::string&, const std::string&)> get_token;
  std::string model = "claude-opus-5-5";
  std::string effort = "high";
  int max_tokens = 64000;
  int max_turns = 0;           // model requests per prompt (0 = no limit)
  bool yolo = false;           // skip approval prompts
  bool show_thinking = true;   // request summarized thinking
  bool fallbacks = true;       // server-side refusal fallbacks
  bool auto_compact = true;    // summarize earlier messages when the context gets large
  bool feedback = true;        // syntax checks, change reports and stale-file notes on tool results
  bool instructions = true;    // load AGENTS.md files
  bool save = false;           // save conversations, so they can be resumed
  bool color = true;
  std::string cwd;             // working directory for tools (defaults to the process cwd)
  std::string base_url = "https://api.anthropic.com";
  std::string api_key;         // x-api-key, or a bearer token for the Responses API
  std::string auth_token;      // Authorization: Bearer (OAuth)
};

struct TurnStats {
  Usage usage;
  double seconds = 0;
  std::string stop_reason;  // see run_turn
};

class Frontend {
 public:
  enum class Approval { Allow, AllowAlways, Deny };
  enum class Level { Info, Warn, Error };
  virtual ~Frontend() = default;

  virtual void block_start(const std::string& type) { (void)type; }
  virtual void text_delta(std::string_view text) { (void)text; }
  virtual void thinking_delta(std::string_view text) { (void)text; }
  virtual void block_stop(const json::Value& block) { (void)block; }
  // The reply shown so far was cut off and is being requested again from the start.
  virtual void reply_discarded() {}

  virtual void tool_start(const std::string& id, const std::string& name, const json::Value& input) {
    (void)id, (void)name, (void)input;
  }
  // `about` says more about what is being approved, such as which process gets the input.
  virtual Approval approve(const std::string& id, const std::string& name, const json::Value& input,
                           const std::string& about, std::string& feedback) = 0;
  virtual void tool_running(const std::string& id) { (void)id; }
  virtual void tool_end(const std::string& id, const std::string& name, const json::Value& input,
                        const ToolResult& result) {
    (void)id, (void)name, (void)input, (void)result;
  }

  virtual void notice(Level level, const std::string& message) { (void)level, (void)message; }
  virtual void turn_end(const TurnStats& stats) { (void)stats; }
};

// What went wrong, from the body of a failed API request.
std::string api_error_text(const std::string& body);

// Process exit code for a one-shot prompt: 0 only when the turn finished normally.
int exit_code(const std::string& stop_reason);

class Agent {
 public:
  // mcp may be null; it is not owned. cancel is polled during streams and tools.
  Agent(Config cfg, Frontend* frontend, McpManager* mcp, std::atomic<bool>* cancel);

  // Runs one user turn to completion (possibly many API calls). Returns the stop reason:
  // end_turn | max_tokens | max_turns | refusal | denied | cancelled | error, or another
  // reason from the API, such as model_context_window_exceeded. Only end_turn is success.
  std::string run_turn(const std::string& text);
  std::string run_turn(json::Array user_content);
  void clear();  // also stops its processes
  // Summarizes the conversation now (on-demand compaction). Returns false on failure.
  bool compact();

  // Continues a saved conversation. Call it once, before anything else, with a
  // config for the same provider and folder.
  // `forked` if it is a new copy of one.
  void resume(std::unique_ptr<SessionLog> log, SavedSession saved, bool forked = false);
  // Adds `text` to the next prompt, as a note from ax. `label` is saved, to show with the prompt.
  void attach(std::string label, std::string text);
  struct Attachment {
    std::string label, text;
  };
  std::vector<Attachment>& attachments() { return attachments_; }  // for the next prompt
  void add_usage(const Usage& u) { totals_ += u; }  // of an agent this one replaces
  // The end of the model's last reply, to remind the user where they were.
  std::string last_reply() const;
  std::string session_id() const { return log_ ? log_->id() : ""; }  // "" if it isn't being saved

  Processes& processes() { return processes_; }
  Config& config() { return cfg_; }
  const Usage& totals() const { return totals_; }
  int64_t context_tokens() const { return context_tokens_; }

 private:
  // Why the API won't accept a request, if resending it as it is can't help.
  struct Rejected {
    std::string problem;  // "" if it wasn't rejected
    bool too_long = false;
  };
  // Sends the first `count` messages, with retries. False on failure, which has been
  // reported unless the request was rejected.
  bool request(StreamAccumulator& acc, size_t count, bool compact_now, Rejected& rejected);
  // Sends all of them. If the API rejects the request because of a tool result it hasn't
  // accepted before, replaces that result with an error. Reports every failure.
  bool send(StreamAccumulator& acc, bool compact_now, Rejected& rejected);
  bool headers(bool compact_now, const std::string& rejected_token, std::vector<std::string>& out, std::string& token,
               std::string& error);
  bool summarized(const StreamAccumulator& acc);  // whether a compaction request worked; warns if not
  // Summarizes everything before the model's latest reply. Returns false if it can't.
  bool compact_earlier();
  void compact_if_needed();  // near the limit
  void forget_context();  // after the model loses sight of earlier messages
  void undo_turn(std::string undone);
  // Replaces `remove` messages from `at` with `add`. The history must only change through this
  // and the results of a reply (see run_turn), so that the saved conversation matches.
  // `more` is added to the record (see session.hpp).
  void change(size_t at, size_t remove, json::Array add, json::Object more = {});
  void push(json::Value message) { change(messages_.size(), 0, {std::move(message)}); }
  void start_saving(const std::string& title);
  void save(const json::Value& record, bool sync = false);
  void check_saved_tools(const json::Array& mcp_tools);
  bool prepare_tools();  // false if cancelled while MCP servers connect
  std::string build_body(size_t count, bool compact_now);
  bool starts_with_summary() const;
  size_t unaccepted() const;  // index of the first message the API hasn't replied to
  bool needs_approval(const std::string& name, const json::Value& input) const;
  bool fallbacks() const;
  ToolResult execute(const std::string& name, const json::Value& input, bool back_to_back);
  std::string refuse(const std::string& name, const json::Value& input) const;  // why it can't run, or ""
  std::string report(const Instructions::Loaded& loaded);  // tells the user; returns the text, tagged
  // Only ax can write these tags: they hold a random code, so a file or a command's output can't
  // pass itself off as a note or as instructions.
  std::string tagged(const char* tag, std::string text) const;
  std::string untagged(std::string text) const;  // for the user
  void hide_code(std::string& text) const;  // in case it ever leaks into something a tool returns

  Config cfg_;
  Frontend* fe_;
  McpManager* mcp_;
  std::atomic<bool>* cancel_;
  HttpClient http_;
  json::Value system_;
  json::Value tools_;  // frozen at the first request so the prompt cache holds
  bool tools_ready_ = false;
  json::Array messages_;
  std::set<std::string> always_allow_;
  Usage totals_;
  int64_t context_tokens_ = 0;
  int64_t compact_at_ = 0;  // next automatic compaction, in tokens
  std::string code_;     // see tagged()
  std::unique_ptr<SessionLog> log_;
  bool cannot_save_ = false;  // so it isn't tried again, or reported again, in this conversation
  bool resumed_ = false;
  std::vector<Attachment> attachments_;
  std::string resume_note_;                    // for the next prompt
  std::map<std::string, std::string> broken_;  // saved MCP tools that can't be called now, and why
  std::string session_;  // identifies the conversation to the provider, for caching. Not a secret, unlike code_
  std::string undone_;   // what the tools did in turns that were removed, for the next prompt
  // To undo the current turn: how many messages came before it, and those messages
  // themselves if they have been summarized since.
  struct TurnStart {
    size_t count = 0;
    bool summarized = false;
    json::Array messages;
    int64_t context_tokens = 0;
    Instructions instructions;
    std::string undone, resume_note;
  } turn_;
  Feedback feedback_;
  Instructions instructions_;
  Processes processes_;
};

}  // namespace ax
