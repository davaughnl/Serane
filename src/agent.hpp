// The agent loop: stream a response, run requested tools, repeat.
// Output and approvals go through a Frontend (terminal UI or ACP).
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "approvals.hpp"
#include "compaction.hpp"
#include "catalog.hpp"
#include "api.hpp"
#include "feedback.hpp"
#include "wakes.hpp"
#include "http.hpp"
#include "responses_socket.hpp"
#include "instructions.hpp"
#include "json.hpp"
#include "process.hpp"
#include "session.hpp"
#include "stream.hpp"
#include "tools.hpp"
#include "undo.hpp"
#include "undo_queue.hpp"
#include "web.hpp"
#include "writing_progress.hpp"

namespace ax {

struct Handoff;
class McpManager;
class McpClient;
class PluginSet;
class HookRunner;
struct HookOutcome;
enum class HookEvent;
class ReadBatch;
struct ToolTraits {
  bool may_change = true;
  bool parallel_read = false;
  bool approval = true;
};
struct TeamConfig;
struct ToolPolicy;

extern std::atomic<bool> g_cancel;  // set by SIGINT in terminal modes

struct Config {
  std::string provider = "anthropic";  // see provider.hpp
  Api api = Api::AnthropicMessages;
  CompletionsOptions completions;
  MessagesOptions messages;
  std::vector<std::string> provider_headers;
  // Use a provider's WebSocket mode where it has one (--websocket, SERANE_WEBSOCKET=on); off by default, since it
  // made no measurable difference to speed or tokens over HTTP.
  bool websocket_wanted = false;
  bool websocket = false;              // send Responses requests over a WebSocket: wanted, and Provider::websocket
  std::string models_url;              // "" for the usual one
  // Gives a current bearer token, for sign-ins that expire: token, error, and the token that was just rejected ("" if none).
  std::function<bool(std::string&, std::string&, const std::string&)> get_token;
  std::string model = "claude-opus-5-5";
  std::string effort = "high";
  int max_tokens = 64000;
  int max_turns = 0;           // model requests per prompt (0 = no limit)
  ApprovalMode approvals = default_approval_mode();  // what runs without asking
  bool show_thinking = true;   // request summarized thinking
  bool reasoning_summaries = true;  // and have OpenAI write them, for a person who is watching
  bool fallbacks = true;       // server-side refusal fallbacks
  bool auto_compact = true;    // summarize earlier messages when the context gets large
  CompactionPolicy compact_at;  // when: a share of the context window (50%), or a fixed number of tokens
  bool web = true;             // offer web_search and web_fetch (see web.hpp)
  // Exec-primary tools (--tools exec, SERANE_TOOLS=exec): only exec, apply_patch and the `tools`
  // loader are sent every request; the rest run as exec host calls. Smaller prefix, more JS.
  bool exec_tools = false;
  bool browser = false, computer_use = false;  // session-scoped first-party automation helpers
  bool tool_previews = true;  // smaller previews for recognized large tool outputs
  bool feedback = true;        // syntax checks, change reports and stale-file notes on tool results
  bool watch = true;           // bring change reports up to date from a native file watcher (macOS)
  bool wakes = false;          // offer the wake tool and let events start turns (interactive terminal only)
  bool leave_running = false;  // processes outlive this run (a single prompt), and the model is told so
  int max_wakes = 5;           // woken turns in a row without a message from the user
  bool instructions = true;    // load AGENTS.md files
  bool save = false;           // save conversations, so they can be resumed
  bool undo = true;            // save the project's files around changes, so they can be undone
  bool color = true;
  std::string cwd;             // working directory for tools (defaults to the process cwd)
  std::string base_url = "https://api.anthropic.com";
  std::string api_key;         // x-api-key, or a bearer token for the Responses API
  std::string auth_token;      // Authorization: Bearer (OAuth)
  std::string usage_log;       // a JSON line per model request is appended here ("" for none)
  int64_t context_window = 0;  // the model's, in tokens; 0 for the catalog's, or what a "too long" error says
  // How long the prompt cache should last: "short" (the provider's default), "long" (Anthropic's 1 hour, OpenAI's
  // 12 or 24 hours, at a higher write price) or "none".
  std::string cache_retention = "short";
  bool cache_warming = true;  // while idle, refresh Anthropic's cache before it expires when that pays for itself
  bool fold_results = true;   // shrink older tool results once the prompt cache makes that pay (see fold.hpp)
  // Team mode (see roles.hpp): offers the `task` tool to new conversations. Null when it is off.
  std::shared_ptr<const TeamConfig> team;
  // A child agent's limits (see task_group.hpp). Null for the main session.
  std::shared_ptr<const ToolPolicy> policy;
  bool use_plugins = true;
  std::shared_ptr<const PluginSet> plugins;  // skills and commands (see plugins.hpp). Null when there are none
  std::shared_ptr<const HookRunner> hooks;    // the plugins' hooks (see hooks.hpp), which child agents share
  std::string role;  // a child's role, for usage records ("" for the main session)
};

struct TurnStats {
  Usage usage;
  int requests = 0;  // model requests, retries included
  double seconds = 0;
  double generation_rate_sum = 0;
  int generation_requests = 0;
  std::optional<double> cost;  // in $ at list prices; not set if it isn't known, or a plan covers it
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
  // A reply hit the output limit and the next one carries it on.
  virtual void reply_continues() {}

  virtual void tool_start(const std::string& id, const std::string& name, const json::Value& input) {
    (void)id, (void)name, (void)input;
  }
  // `about` says more about what is being approved, such as which process gets the input.
  virtual Approval approve(const std::string& id, const std::string& name, const json::Value& input,
                           const std::string& about, std::string& feedback) = 0;
  virtual void tool_running(const std::string& id) { (void)id; }
  // How far the model is with writing a tool call, such as a file's lines. Several times a second.
  virtual void tool_writing(const Writing& progress) { (void)progress; }
  // More of what a running command prints, as plain text. From any thread, and it mustn't wait for the agent's.
  virtual void tool_output(const std::string& id, std::string_view text) { (void)id, (void)text; }
  virtual void tool_end(const std::string& id, const std::string& name, const json::Value& input,
                        const ToolResult& result) {
    (void)id, (void)name, (void)input, (void)result;
  }

  // What the user has sent since the turn started, to give the model now.
  virtual std::vector<std::string> take_messages() { return {}; }
  // Set while the user wants that done without waiting for the reply or command. Null if they can't
  // ask for it. Unlike cancelling, this never stops anything that is running.
  virtual const std::atomic<bool>* send_now() const { return nullptr; }

  // A child agent of the `task` tool began or finished its task.
  virtual void task_start(const std::string& id, const std::string& title) { (void)id, (void)title; }
  virtual void task_end(const std::string& id) { (void)id; }

  virtual void notice(Level level, const std::string& message) { (void)level, (void)message; }
  // How many files changed in the turn that is ending, all of which can be undone.
  virtual void files_changed(size_t files) { (void)files; }
  virtual void turn_end(const TurnStats& stats) { (void)stats; }
};

// What went wrong, from the body of a failed API request.
std::string api_error_text(const std::string& body);
// The context window a "too long" error states, such as "maximum context length is 128000 tokens"; 0 if none.
int64_t stated_context_limit(const std::string& text);

// Process exit code for a one-shot prompt: 0 only when the turn finished normally.
int exit_code(const std::string& stop_reason);

class Agent {
 public:
  // mcp may be null; it is not owned. cancel is polled during streams and tools.
  Agent(Config cfg, Frontend* frontend, McpManager* mcp, std::atomic<bool>* cancel);
  ~Agent();

  // Runs one user turn to completion (possibly many API calls). Returns the stop reason:
  // end_turn | max_tokens | max_turns | refusal | denied | cancelled | error, or another
  // reason from the API, such as model_context_window_exceeded. Only end_turn is success.
  std::string run_turn(const std::string& text);
  // A message the user typed: files and folders it names as @path go with it (see mentions.hpp).
  std::string run_user_turn(const std::string& text);
  std::string run_turn(json::Array user_content);
  // web_fetch may read the addresses in this text, which the user wrote, without asking.
  void trust_links(const std::string& text) { web_links_.learn(text); }
  // A turn started by wake rules that fired, not by the user (see wakes.hpp). note: what fired.
  std::string run_woken_turn(const std::string& note);
  WakeHub* wakes() { return wakes_.get(); }  // null unless cfg.wakes
  void stop_automation();
  void clear();  // also stops its processes
  // For when the user has begun to type: connects to the provider if it isn't connected, in the background.
  // Not during a turn.
  void expect_prompt();
  // Whether this conversation has begun, so its tools are fixed until clear().
  bool started() const { return tools_ready_ || resumed_ || !messages_.empty(); }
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
    bool keep = false;  // goes with the next prompt again if the API rejects this one
  };
  std::vector<Attachment>& attachments() { return attachments_; }  // for the next prompt
  // Carries on a conversation another agent had, which goes with the first prompt (see handoff.hpp). Call it once,
  // before anything else.
  void take_over(const Handoff& handoff);
  const HandoffSource& handoff() const { return handoff_; }
  // What the model hasn't been told yet, for an agent that replaces this one.
  std::string pending_notes() const;
  // Takes over the counts of an agent this one replaces.
  void add_usage(const Agent& old) {
    totals_ += old.totals_, cost_ += old.cost_;
    priced_requests_ += old.priced_requests_, unpriced_requests_ += old.unpriced_requests_, plan_requests_ += old.plan_requests_;
  }
  // What the requests cost, in words, or "" before there are any.
  std::string cost_note() const;
  // The end of the model's last reply, to remind the user where they were.
  std::string last_reply() const;
  std::string session_id() const { return log_ ? log_->id() : ""; }  // "" if it isn't being saved

  // Tells the model something with the next prompt.
  void add_note(const std::string& note) { resume_note_ += (resume_note_.empty() ? "" : "\n\n") + note; }

  Undo& undo() {  // after any save that is still running
    finish_saving();
    return undo_;
  }
  Processes& processes() { return processes_; }
  Config& config() { return cfg_; }
  void save_settings();  // remember interactive model and effort changes
  const Usage& totals() const { return totals_; }
  int64_t context_tokens() const { return context_tokens_; }
  int64_t context_window() const { return window_; }  // 0 if it isn't known
  // Where output and approvals go from now on. Not during a turn.
  void set_frontend(Frontend* frontend) { fe_ = frontend; }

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
  void shorten_turn_start(size_t cut);  // before the first `cut` messages become one summary
  void amend_unsent();                  // the last message, after a compaction
  void compact_if_needed();  // near the limit
  void fold_old_results();   // when that pays; see fold.hpp
  int fold_requests_ = -1000;  // requests_ at the last fold
  void connect_wakes();                // lets processes and file changes fire wake rules
  void restore(SavedSession& saved);   // the settings a saved conversation goes on with
  void drop_resumed_state();
  void clear_history();
  void forget_context();  // after the model loses sight of earlier messages
  void undo_turn(std::string undone);
  std::string undone_note() const;  // tells the model about undone_, or ""
  // Replaces `remove` messages from `at` with `add`. The history must only change through this
  // and the results of a reply (see run_turn), so that the saved conversation matches.
  // `more` is added to the record (see session.hpp).
  void change(size_t at, size_t remove, json::Array add, json::Object more = {});
  void push(json::Value message) { change(messages_.size(), 0, {std::move(message)}); }
  // Adds what the user has sent during the turn to the history, after `note` if there is one.
  // Returns false if there was nothing.
  bool add_messages(const std::string& note);
  bool send_now() const;
  // Saves the project's files. `what` is what this turn just did, or "" for changes that aren't its own.
  void save_files(const std::string& what, const std::atomic<bool>* cancel);
  // The same for what a tool has just changed, without waiting for it. Whatever comes next that needs the save,
  // or could change files, calls finish_saving() first.
  void save_files_soon(const std::string& what);
  void finish_saving();
  Undo::Mark undo_mark(const std::string& what) const;
  void saved_files(const SaveResult& result);
  void start_saving(const std::string& title);
  void save(const json::Value& record, bool sync = false);
  void check_saved_tools(const json::Array& mcp_tools);
  // What there is in MCP servers, for the model, if that has changed since it was told. "" if it hasn't.
  std::string mcp_news();
  // Why this can't be done with MCP tools now, or "". For a tool whose definition the model hasn't seen, this gives it.
  std::string check_mcp(const std::string& name, const json::Value& input);
  ToolResult find_mcp(const json::Value& input);  // the `mcp` tool, except for calls
  json::Value call_from_command(const json::Value& call);  // an MCP call that a command asks for; see calls.hpp
  std::string report_calls();  // what the last command did with MCP tools, for the model
  void shorten(ToolResult& result);               // saves what is too long
  bool prepare_tools();  // false if cancelled while MCP servers connect
  std::string build_body(size_t count, bool compact_now, bool warm = false);
  bool starts_with_summary() const;
  size_t unaccepted() const;  // index of the first message the API hasn't replied to
  ToolTraits classify(const std::string& name, const json::Value& input) const;
  bool fallbacks() const;
  std::string process_news(bool flush_checks = false);
  // Where notes reach the model: after a tool result (the last of a response also gets the syntax checks),
  // at the start of a turn, and after compaction. Step 3 of the reactive roadmap adds waking an idle agent.
  enum class Boundary { ToolResult, LastToolResult, TurnStart, Compaction };
  // The notes due at this boundary, tagged, in the order the model should read them.
  std::vector<std::string> deliver(Boundary at);
  void save_feedback();
  void append_feedback_state();
  bool feedback_pending_ = false;
  std::string saved_feedback_;
  int64_t tool_attempts_ = 0, tool_executions_ = 0, parallel_reads_ = 0, tool_ms_ = 0;
  struct RequestTiming {
    std::chrono::steady_clock::time_point start;
    int64_t first_delta = -1, first_text = -1, first_tool = -1;
    void mark(int64_t& field) {
      if (field < 0) field = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start).count();
    }
  } timing_;
  ToolResult execute(const std::string& name, const json::Value& input, bool back_to_back,
                     const ToolTraits& traits, ReadBatch& batch, size_t index, const std::string& id);
  // What execute() does for each kind of tool.
  ToolResult run_wake(const json::Value& input);
  ToolResult run_builtin(const std::string& name, const json::Value& input, bool back_to_back, ReadBatch& batch,
                         size_t index, const std::string& id);
  ToolResult describe_tool(const std::string& tool);
  ToolResult run_external(const std::string& name, const json::Value& input, const ToolTraits& traits);
  // The tool calls of one model response, run in order; an exec script's calls share its caller's.
  struct CallRun {
    std::string* did;     // what tools may have changed this turn, in case it has to be undone
    size_t* listed;       // how many of those
    ReadBatch* batch;     // reads running alongside
    bool stop = false;    // the user interrupted or declined: run nothing more
    bool after_bash = false, after_save = false;  // the last call ran bash, and the files were saved after it
    // Writes still to come in this response, by path. A file is syntax-checked after its last one, so the
    // model never sees an error that a later call in the same response fixes.
    std::map<std::string, size_t> writes_left;
  };
  // One call, as the model made it: refusals, approval, undo, the tool and feedback. schedule_reads may
  // start the reads that follow a read.
  ToolResult run_call(const std::string& id, const std::string& name, const json::Value& input, CallRun& run,
                      size_t index, const std::function<void()>& schedule_reads = {}, std::string* nested_checks = nullptr);
  struct Call;  // the stages of run_call
  struct Loop;  // the requests and tool calls of run_turn
  bool accepts_content(const json::Array& content) const;  // whether the model takes it all
  void hear_wakes();              // at the start of a turn
  void end_turn(TurnStats& stats);
  // The `exec` tool: a script whose tools.<name>(...) calls each go through run_call. See agent_exec.cpp.
  ToolResult run_exec(const std::string& id, const json::Value& input, CallRun& run);
  json::Object script_store_;  // what exec scripts store() for later ones
  ToolResult run_tasks(const json::Value& input);  // the `task` tool; see agent_team.cpp
  std::string refuse(const std::string& name, const json::Value& input) const;  // why it can't run, or ""
  // Plugins' hooks: see agent_hooks.cpp.
  bool hooked(HookEvent event, const std::string& tool = "") const;
  HookOutcome ask_hooks(HookEvent event, json::Object params, const std::string& tool = "");
  // Before a call: why it must not run, or "". `ask`: why the user must be asked first, whatever the approval mode.
  std::string check_call(const std::string& name, const json::Value& input, std::string& ask);
  std::string notes_on_call(const std::string& name, const json::Value& input, const ToolResult& res);
  // Whether what the user sent may go to the model. Says why not. `notes` go with it.
  bool accept_message(const std::string& text, std::string& notes);
  bool accept_prompt(const json::Array& content, std::string& notes);
  bool held_by_hooks(int& holds);  // the model is done, but a hook has it go on
  void go_on(const std::string& note);
  void follow_up(bool cut_off, int n, int most);  // asks the model to go on after a reply that stopped short
  std::string report(const Instructions::Loaded& loaded);  // tells the user; returns the text, tagged
  // Only ax can write these tags: they hold a random code, so a file or a command's output can't
  // pass itself off as a note or as instructions.
  std::string tagged(const char* tag, std::string text) const;
  std::string untagged(std::string text) const;  // for the user
  void hide_code(std::string& text) const;  // in case it ever leaks into something a tool returns

  Config cfg_;
  Frontend* fe_;
  McpManager* mcp_;
  std::map<std::string, std::unique_ptr<McpClient>> automation_;
  bool prepare_automation(json::Array& defs);
  std::string check_automation(const std::string& name, const json::Value& input) const;
  std::atomic<bool>* cancel_;
  HttpClient http_;
  ResponsesSocket socket_;  // when cfg_.websocket: Responses requests go here instead of http_
  const char* transport_ = "http";  // how the last request went, for the usage log
  json::Value system_;
  json::Value tools_;  // frozen at the first request so the prompt cache holds
  bool tools_ready_ = false;
  bool mcp_on_demand_ = false;  // MCP tools are used through `mcp`, and aren't in tools_
  // What the model knows about them. Definitions in what it hasn't replied to yet don't count,
  // because calls in the same reply were written before it saw them.
  struct KnownMcp {
    static constexpr size_t kNothing = static_cast<size_t>(-1);
    size_t told = kNothing;  // how many servers had connected or failed at the last mcp_news()
    std::set<std::string> defined, unread;
  } known_mcp_;
  // What the command that is running does with MCP tools. The model is told with its result, since
  // the command can hide it.
  struct CommandCalls {
    std::string id, command;
    size_t count = 0;
    bool declined = false;  // the user said no, so nothing more is run
    std::map<std::string, std::pair<size_t, size_t>> ran;  // tool -> how often, and how many of those failed
    std::set<std::string> not_run;
    std::set<std::string> undefined;  // tools that weren't run because the model hasn't seen their definitions
    std::vector<std::string> changes;  // calls that may have changed something
    std::string notes;                 // from plugins' hooks
  } command_calls_;
  std::set<std::string> reported_mcp_;  // problems the user has been told about
  json::Array messages_;
  WebLinks web_links_;  // addresses that web_fetch may read without asking
  Usage totals_;
  double generation_rate_sum_ = 0;
  int generation_requests_ = 0;
  int64_t context_tokens_ = 0;
  // Prompt caching, whatever the provider: the prompt tokens of the last request, which the next one should
  // mostly read from the cache. 0 when the history or the request's settings have changed since.
  int64_t cache_base_ = 0;
  std::chrono::steady_clock::time_point cache_time_;  // when it was sent
  std::string cache_model_, cache_effort_;            // what it was sent with
  bool cache_warned_ = false;                         // in this turn
  int requests_ = 0;                                  // made in all, retries included
  double cost_ = 0;                                   // of the requests whose price is known, in $
  int priced_requests_ = 0, unpriced_requests_ = 0;
  int plan_requests_ = 0;  // covered by a subscription
  bool wants_summaries() const;  // whether to ask for reasoning summaries (Responses API)
  bool summaries_refused_ = false;
  int output_cap_ = 0, output_sent_ = 0;  // what a tokens-per-minute limit leaves for a reply, and what was last asked
  std::string capped_model_;
  // Records a request's usage (log file, cache check). `ok` if the reply came in whole.
  void note_usage(const Usage& u, bool compact_now, bool ok, long status, size_t bytes, int64_t elapsed_ms);
  void check_settings();  // warns if a change to the model or effort will make the next request miss the cache
  int64_t compact_at_ = 0;  // next automatic compaction, in tokens
  int64_t window_ = 0;      // the model's context window, if known
  // Where automatic compaction starts: see CompactionPolicy.
  int64_t compact_threshold() const;
  void learn_window(const std::string& error);  // from a "too long" error that states the limit
  bool long_cache_ = true;  // the long cache lifetime, if asked for; off once the API refuses it
  ModelInfo info_;           // the catalog's, for info_model_
  std::string info_model_;
  std::string retention() const;  // "none", "short" or "long", as this request can have it
  // The effort the requests of this history are sent with. Where the model takes effort changes in the
  // conversation, later changes go there (see mark_effort), so the prompt cache isn't restarted.
  std::string base_effort_;
  std::string request_effort() const;
  void mark_effort(json::Value& prompt);  // on a new prompt, if the effort has changed since the last one
  void append_messages(std::string& out, size_t count) const;  // Messages API, with effort changes
  // Cache warming: while serane waits for the user, the last request is sent again with no output shortly before
  // its cache entry expires, while what that saves on average is worth more than it costs (see start_warming).
  struct Warmer;
  std::unique_ptr<Warmer> warmer_;
  std::chrono::steady_clock::time_point request_started_;  // the last request that was answered
  int64_t last_prompt_ = 0;                                 // and its prompt tokens
  void start_warming();
  void stop_warming();  // before anything else uses the history or the API; adds up what warming used
  void log_usage(const Usage& u, const char* kind, bool ok, long status, size_t bytes, int64_t elapsed_ms);
  std::string code_;     // see tagged()
  std::unique_ptr<SessionLog> log_;
  bool cannot_save_ = false;  // so it isn't tried again, or reported again, in this conversation
  bool resumed_ = false;
  std::vector<Attachment> attachments_;
  HandoffSource handoff_;        // what this conversation carries on, if anything
  std::string handoff_title_;    // and its title
  std::string resume_note_;                    // for the next prompt
  std::map<std::string, std::string> broken_;  // saved MCP tools that can't be called now, and why
  std::string session_;  // identifies the conversation to the provider, for caching. Not a secret, unlike code_
  bool interrupted_ = false;  // the last request was stopped to send the user's messages
  std::string partial_;       // the text shown from the current reply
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
    bool plugins_due = false;
    KnownMcp known_mcp;
  } turn_;
  Undo undo_;
  UndoQueue undo_queue_{undo_};  // after undo_, which its thread uses
  std::string undo_problem_;  // why files can't be saved, as last told to the user
  std::string turn_id_, turn_title_;  // for undo_
  std::set<std::string> changed_;  // files changed in this turn
  // Before feedback_ and processes_: their threads call into it, so it must outlive them.
  std::unique_ptr<WakeHub> wakes_;
  bool woken_ = false;  // the current turn was started by wake rules
  Feedback feedback_;
  Instructions instructions_;
  bool plugins_due_ = true;  // the model hasn't got what plugins add to a conversation, or has lost sight of it
  Processes processes_;
};

}  // namespace ax
