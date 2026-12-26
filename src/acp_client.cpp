// `serane -a <agent>`: Serane's terminal UI in front of another ACP agent. The agent
// brings its own model access (Claude, ChatGPT or Gemini sign-in), so this works
// with existing subscriptions and no API key.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <tuple>

#include "acp.hpp"
#include "choices.hpp"
#include "composer.hpp"
#include "file_io.hpp"
#include "term_ui.hpp"
#include "undo.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

// --- What the agent reports

size_t line_count(const std::string& s) {
  const bool open_end = !s.empty() && s.back() != '\n';
  return static_cast<size_t>(std::count(s.begin(), s.end(), '\n')) + open_end;
}

// One part of a finished tool call's content, as text to show.
std::string content_part(const Value& c) {
  const std::string& type = c["type"].as_str();
  if (type == "diff") {
    const std::string added = std::to_string(line_count(c["newText"].as_str()));
    const std::string removed = std::to_string(line_count(c["oldText"].as_str()));
    return "diff " + c["path"].as_str() + " (+" + added + " -" + removed + ")\n";
  }
  if (type == "terminal") return "[terminal " + c["terminalId"].as_str() + "]\n";
  const Value& inner = c["content"];
  if (type == "content" && inner["type"].as_str() == "text") return inner["text"].as_str() + "\n";
  return "";
}

// Prints the session updates and keeps what later requests refer back to. The caller synchronizes.
class Transcript {
 public:
  explicit Transcript(Term& term) : term_(term) {}

  void apply(const Value& u) {
    const std::string& kind = u["sessionUpdate"].as_str();
    if (kind == "tool_call" || kind == "tool_call_update") remember(u);
    if (kind == "agent_message_chunk") chunk(u, Stream::Message);
    else if (kind == "agent_thought_chunk") chunk(u, Stream::Thought);
    else if (kind == "tool_call") start_tool(u);
    else if (kind == "tool_call_update") finish_tool(u);
    else if (kind == "plan") plan(u);
    else if (kind == "usage_update") usage(u);
    else if (kind == "current_mode_update") {
      end_stream();
      term_.styled(ansi::dim, "mode: " + u["currentModeId"].as_str() + "\n");
    }
  }

  void end_stream() {
    if (stream_ == Stream::Thought) term_.style(ansi::reset);
    if (stream_ != Stream::None) term_.ensure_newline();
    stream_ = Stream::None;
  }

  // Everything reported about a tool call so far.
  Value call(const std::string& id) { return tool_info_[id]; }

  // Context use and cost, if the agent has said.
  void print_usage() {
    if (size_ <= 0 && cost_.empty()) return;
    std::string line = "  context " + fmt_tokens(used_);
    if (size_ > 0) line += " / " + fmt_tokens(size_);
    if (!cost_.empty()) line += " · " + cost_;
    term_.styled(ansi::dim, line + "\n");
  }

 private:
  enum class Stream { None, Message, Thought };

  void remember(const Value& u) {
    Value& info = tool_info_[u["toolCallId"].as_str()];
    for (const auto& [k, v] : u.members())
      if (k != "sessionUpdate" && !v.is_null()) info.set(k, v);
  }

  void chunk(const Value& u, Stream stream) {
    if (u["content"]["type"].as_str() != "text") return;
    if (stream_ != stream) {
      end_stream();
      if (stream == Stream::Thought) term_.style(ansi::dim);
      stream_ = stream;
    }
    term_.out(u["content"]["text"].as_str());
  }

  void start_tool(const Value& u) {
    end_stream();
    const std::string& title = u["title"].as_str();
    const std::string& kind = u["kind"].as_str();
    term_.styled(ansi::cyan, "● ");
    term_.styled(ansi::bold, title.empty() ? std::string("tool") : title);
    if (!kind.empty()) term_.styled(ansi::dim, "  " + kind);
    term_.out("\n");
    tool_done_[u["toolCallId"].as_str()] = false;
    finish_tool(u);
  }

  void finish_tool(const Value& u) {
    const std::string& status = u["status"].as_str();
    const bool failed = status == "failed";
    if (!failed && status != "completed") return;
    bool& done = tool_done_[u["toolCallId"].as_str()];
    if (done) return;
    done = true;
    end_stream();
    std::string text;
    for (const Value& c : u["content"].items()) text += content_part(c);
    if (text.empty()) text = failed ? "failed" : "done";
    term_.preview(text, failed, 3);
  }

  void plan(const Value& u) {
    end_stream();
    for (const Value& e : u["entries"].items()) {
      const std::string& status = e["status"].as_str();
      const bool completed = status == "completed";
      const char* box = completed ? "  [x] " : status == "in_progress" ? "  [~] " : "  [ ] ";
      term_.styled(completed ? ansi::dim : ansi::reset, box + e["content"].as_str() + "\n");
    }
  }

  void usage(const Value& u) {
    used_ = static_cast<int64_t>(u["used"].as_num());
    size_ = static_cast<int64_t>(u["size"].as_num());
    const Value& cost = u["cost"];
    if (!cost.is_object()) return;
    char b[64];
    std::snprintf(b, sizeof b, "%.4f %s", cost["amount"].as_num(), cost["currency"].as_str().c_str());
    cost_ = b;
  }

  Term& term_;
  Stream stream_ = Stream::None;
  std::map<std::string, bool> tool_done_;
  std::map<std::string, Value> tool_info_;  // latest merged fields per toolCallId
  int64_t used_ = 0, size_ = 0;
  std::string cost_;
};

// --- Files the agent reads and writes through serane

// The lines from `first` (from 1), at most `limit` of them (0: all).
std::string slice_lines(const std::string& data, long first, long limit) {
  const auto after_line = [&](size_t pos) {
    const size_t newline = data.find('\n', pos);
    return newline == std::string::npos ? data.size() : newline + 1;
  };
  size_t begin = 0;
  for (long n = 1; n < first && begin < data.size(); ++n) begin = after_line(begin);
  if (limit <= 0) return data.substr(begin);
  size_t end = begin;
  for (long taken = 0; taken < limit && end < data.size(); ++taken) end = after_line(end);
  return data.substr(begin, end - begin);
}

void serve_fs(RpcPeer& peer, const Value& id, const std::string& method, const Value& p) {
  const std::string path = p["path"].as_str();
  if (path.empty() || path[0] != '/') return peer.respond_error(id, -32602, "path must be absolute");
  if (method == "fs/write_text_file") {
    std::string error;
    if (!write_all(path, p["content"].as_str(), error)) return peer.respond_error(id, -32603, error);
    return peer.respond(id, Object{});
  }
  std::string data = read_text_or_empty(path);
  std::error_code ec;
  if (data.empty() && !fs::exists(path, ec)) return peer.respond_error(id, -32002, "file not found: " + path);
  const long line = static_cast<long>(p["line"].as_num(0)), limit = static_cast<long>(p["limit"].as_num(0));
  if (line > 1 || limit > 0) data = slice_lines(data, std::max(line, 1L), limit);
  peer.respond(id, Object{{"content", data}});
}

// --- Permission requests

// What the user is approving: the command, the diff, or the raw input.
void show_details(Term& term, const Value& call) {
  const Value& raw = call["rawInput"];
  const Value& cmd = raw["command"];
  bool shown = cmd.is_string() || cmd.is_array();
  if (shown) {
    std::string line = cmd.is_string() ? cmd.as_str() : "";
    if (cmd.is_array())
      for (const Value& word : cmd.items()) line += (line.empty() ? "" : " ") + word.as_str();
    term.styled(ansi::cyan, "    $ " + line + "\n");
  }
  for (const Value& item : call["content"].items()) {
    if (item["type"].as_str() != "diff") continue;
    shown = true;
    const char* note = item["oldText"].is_null() ? " (new file)" : "";
    term.styled(ansi::bold, "    " + item["path"].as_str() + note + "\n");
    term.diff(line_diff(item["oldText"].as_str(), item["newText"].as_str()));
  }
  if (!shown && raw.is_object() && raw.size() > 0) term.styled(ansi::dim, "    " + raw.dump() + "\n");
}

// One permission request and the ways to answer it.
struct Permission {
  RpcPeer& peer;
  Value id;
  Value options;

  void select(const Value& option) const {
    peer.respond(id, Object{{"outcome", Object{{"outcome", "selected"}, {"optionId", option}}}});
  }
  void refuse() const { peer.respond(id, Object{{"outcome", Object{{"outcome", "cancelled"}}}}); }
  bool select_kind(std::string_view kind) const {
    for (const Value& option : options.items())
      if (option["kind"].as_str() == kind) return select(option["optionId"]), true;
    return false;
  }

  // Answers by rule under -y or without a terminal, else by asking.
  void decide(Term& term, const Value& call, bool auto_allow) const {
    const std::string title = call["title"].as_str();
    if (auto_allow) {
      term.styled(ansi::dim, "  auto-allowed (-y): " + title + "\n");
      if (!select_kind("allow_once") && !select_kind("allow_always")) refuse();
      return;
    }
    term.styled(ansi::yellow, "  allow " + (title.empty() ? std::string("this action") : title) + "?\n");
    show_details(term, call);
    if (!can_ask_user()) {
      term.styled(ansi::yellow, "  rejected: approval needs a terminal (stdin is not a TTY); pass -y to allow\n");
      if (!select_kind("reject_once")) refuse();
      return;
    }
    discard_pending_input();
    Choices choices{"  choose"};
    for (size_t i = 0; i < options.size(); ++i)
      choices.items.push_back({options.at(i)["name"].as_str(), "", std::to_string(i)});
    const std::string pick = choose_in_terminal(term, choices);
    if (pick.empty()) return refuse();  // esc or ctrl-c
    select(options.at(std::stoul(pick))["optionId"]);
  }
};

// --- Launching

Value text_block(const std::string& text) { return Object{{"type", "text"}, {"text", text}}; }

Array name_values(const EnvList& values) {
  Array out;
  for (const auto& [name, value] : values) out.push_back(Object{{"name", name}, {"value", value}});
  return out;
}

Value acp_mcp_servers(const std::vector<McpServerConfig>& servers, bool http_ok) {
  Array out;
  for (const McpServerConfig& s : servers) {
    if (s.type == "http") {
      if (http_ok)
        out.push_back(Object{{"type", "http"}, {"name", s.name}, {"url", s.url}, {"headers", name_values(s.headers)}});
    } else if (std::string command = which(s.command); !command.empty()) {
      std::vector<std::string> words = s.args;
      // ACP has no working folder for a server, so one with a folder of its own is started through the shell:
      // a plugin's relative arguments must not name the project's files.
      if (!s.cwd.empty()) {
        words.insert(words.begin(), {"-c", "cd -- \"$1\" && shift && exec \"$@\"", "sh", s.cwd, command});
        command = "/bin/sh";
      }
      Array args(words.begin(), words.end());
      out.push_back(Object{{"name", s.name}, {"command", command}, {"args", std::move(args)}, {"env", name_values(s.env)}});
    }
  }
  return out;
}

int run_interactive(const std::vector<std::string>& argv, const EnvList& env) {
  // Shares our terminal (fds 0-2) and process group so the login flow can prompt.
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.keep_keys = true;
  spec.new_process_group = false;
  std::string err;
  pid_t pid = spawn_child(spec, err);
  if (pid < 0) {
    std::fprintf(stderr, "serane: %s\n", err.c_str());
    return 1;
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

struct LocalCommand {
  std::string_view name, args, about;
};

constexpr LocalCommand kLocalCommands[] = {
    {"/help", "", "List Serane's local commands."},
    {"/undo", "", "Undo the file changes of the last turn."},
    {"/redo", "", "Reverse the last undo."},
    {"/restore", " [<id>]", "List saved file states or restore one."},
    {"/mode", " [<id>]", "List or change the connected agent's modes."},
    {"/model", " [<id>]", "List or change the connected agent's model, if offered."},
    {"/exit", "", "End this session."},
};

const LocalCommand* local_command(std::string_view input) {
  const auto word = input.substr(0, input.find_first_of(" \t\r\n"));
  for (const auto& c : kLocalCommands)
    if (c.name == word || (c.name == "/exit" && word == "/quit")) return &c;
  return nullptr;
}

bool is_own_command(const std::string& text) { return local_command(text) != nullptr; }

// --- The session

// One run against a started agent, from initialize to exit.
class Session {
 public:
  Session(Term& term, const Config& cfg, const AcpAgentSpec& spec, const std::vector<std::string>& launch,
          std::string cwd, Process& proc, bool one_shot)
      : term_(term), cfg_(cfg), spec_(spec), launch_(launch), cwd_(std::move(cwd)), proc_(proc), one_shot_(one_shot),
        transcript_(term), tail_(StderrTail::start(proc.err)), peer_(proc.out, proc.in), undo_(cwd_) {
    peer_.start([this](const Value& msg) { receive(msg); });
  }

  int run(const std::string& prompt, const std::vector<McpServerConfig>& mcp_servers) {
    if (const std::string why = connect(mcp_servers); !why.empty()) return fail(why);
    print_header();
    composer_.emplace(term_, is_own_command);
    if (one_shot_) {
      run_prompt(prompt, false);
    } else if (const std::optional<int> status = converse()) {
      return *status;
    }
    terminate_process(proc_);
    return one_shot_ ? exit_code(last_stop_) : 0;
  }

 private:
  // Runs on the reader thread.
  void receive(const Value& msg) {
    const std::string& method = msg["method"].as_str();
    const Value* id = msg.find("id");
    const Value& params = msg["params"];
    if (method == "session/update") {
      std::lock_guard<std::mutex> g(mu_);
      transcript_.apply(params["update"]);
    } else if (!id) {
      return;
    } else if (method == "session/request_permission") {
      std::lock_guard<std::mutex> g(mu_);
      permissions_.emplace_back(*id, params);
    } else if (method == "fs/read_text_file" || method == "fs/write_text_file") {
      serve_fs(peer_, *id, method, params);
    } else {
      peer_.respond_error(*id, -32601, "serane does not support " + method);
    }
  }

  int fail(const std::string& what) {
    term_.ensure_newline();
    term_.styled(ansi::red, "error: " + what + "\n");
    if (std::string t = tail_->text(8, peer_.closed()); !t.empty()) term_.styled(ansi::dim, t + "\n");
    terminate_process(proc_);
    return 1;
  }

  RpcPeer::Reply new_session(const Value& params) { return peer_.call("session/new", params, 120000, &g_cancel); }

  // Initializes and opens a session, signing in if asked to. Returns why it failed, or "".
  std::string connect(const std::vector<McpServerConfig>& mcp_servers) {
    term_.styled(ansi::dim, "starting " + spec_.label + "…\n");
    const RpcPeer::Reply init = peer_.call("initialize", acp_initialize_params(true), 180000, &g_cancel);
    if (!init.ok) return "initialize: " + (init.message.empty() ? std::string("no response") : init.message);
    init_ = init.result;
    const bool http = init_["agentCapabilities"]["mcpCapabilities"]["http"].as_bool(false);
    const Value params = Object{{"cwd", cwd_}, {"mcpServers", acp_mcp_servers(mcp_servers, http)}};
    RpcPeer::Reply session = new_session(params);
    if (!session.ok && session.code == -32000) {
      if (std::string why = sign_in(session.message); !why.empty()) return why;
      session = new_session(params);
    }
    if (!session.ok) return "session/new: " + session.message;
    sid_ = session.result["sessionId"].as_str();
    config_options_ = session.result["configOptions"];
    modes_ = session.result["modes"];
    return "";
  }

  // Offers the agent's sign-in methods; returns "" on success, else why it failed.
  // Agents can report an expired login at session/new or only once a prompt runs.
  std::string sign_in(const std::string& why) {
    const Value& methods = init_["authMethods"];
    term_.ensure_newline();
    if (methods.size() == 0) return spec_.label + " needs authentication: " + why;
    term_.styled(ansi::yellow, spec_.label + " needs you to sign in (" + why + "):\n");
    for (size_t i = 0; i < methods.size(); ++i) {
      const Value& m = methods.at(i);
      term_.out("  [" + std::to_string(i + 1) + "] " + m["name"].as_str());
      if (!m["description"].as_str().empty()) term_.styled(ansi::dim, " — " + m["description"].as_str());
      term_.out("\n");
    }
    term_.styled(ansi::dim, "  › ");
    std::string answer;
    const ReadResult read = read_line(answer);
    term_.mark_line_start();
    if (read != ReadResult::Line)
      return "sign-in cancelled; run `serane -a " + spec_.id + "` in a terminal to sign in";
    const size_t pick = answer.empty() ? 1 : static_cast<size_t>(std::atoi(answer.c_str()));
    if (pick < 1 || pick > methods.size()) return "no sign-in method chosen";
    const Value& method = methods.at(pick - 1);
    if (method["type"].as_str() == "terminal") {
      if (!sign_in_on_terminal(method)) return "sign-in did not complete";
    } else {
      const RpcPeer::Reply a = peer_.call("authenticate", Object{{"methodId", method["id"]}}, 600000, &g_cancel);
      if (!a.ok) return "authenticate: " + a.message;
    }
    term_.styled(ansi::green, "signed in\n");
    return "";
  }

  // Runs the agent's own login command: its launch line without the flags that start ACP.
  bool sign_in_on_terminal(const Value& method) {
    std::vector<std::string> command;
    for (const auto& a : launch_)
      if (a != "acp" && a != "--acp" && a != "--experimental-acp") command.push_back(a);
    command[0] = expand_home(command[0]);
    for (const Value& a : method["args"].items()) command.push_back(a.as_str());
    EnvList env = spec_.env;
    for (const auto& [k, v] : method["env"].members()) env.emplace_back(k, v.as_str());
    return run_interactive(command, env) == 0;
  }

  void print_header() {
    const Value& info = init_["agentInfo"];
    std::string head = spec_.label;
    if (!info["version"].as_str().empty()) head += " " + info["version"].as_str();
    for (const Value& o : config_options_.items())
      if (o["category"].as_str() == "model") head += " · " + o["currentValue"].as_str();
    if (!modes_["currentModeId"].as_str().empty()) head += " · mode " + modes_["currentModeId"].as_str();
    term_.styled(ansi::dim, head + " · " + cwd_ + "\n");
    if (!one_shot_) term_.styled(ansi::dim, "Ctrl-C cancels a turn · /mode, /model, /help · /exit quits\n\n");
  }

  // The agent makes its own changes, so files are saved only before and after each turn.
  void save_files(const Undo::Mark& mark, std::set<std::string>* changed) {
    if (!cfg_.undo) return;
    if (undo_.is_first())
      term_.styled(ansi::dim, "saving a first copy of this project's files, so changes can be undone\n");
    std::string e;
    const bool ok = undo_.save(mark, e, changed ? nullptr : &g_cancel, changed);
    if (!ok && !g_cancel && e != undo_problem_)
      term_.styled(ansi::yellow, "file changes can't be undone from here on: " + e + "\n");
    undo_problem_ = ok ? "" : e;
  }

  // Answers one queued permission request; false if there is none.
  bool answer_permission() {
    Value id, params;
    {
      std::lock_guard<std::mutex> g(mu_);
      if (permissions_.empty()) return false;
      std::tie(id, params) = std::move(permissions_.front());
      permissions_.pop_front();
    }
    const Permission permission{peer_, id, params["options"]};
    if (cancelling_) {
      permission.refuse();
      return true;
    }
    // What is typed into the message box must not be an answer. It is open only when not one-shot.
    const bool boxed = !one_shot_ && !auto_allow();
    if (boxed) composer_->close();
    Value call;
    {
      std::lock_guard<std::mutex> g(mu_);
      transcript_.end_stream();
      call = transcript_.call(params["toolCall"]["toolCallId"].as_str());
    }
    for (const auto& [k, v] : params["toolCall"].members())
      if (!v.is_null()) call.set(k, v);
    permission.decide(term_, call, auto_allow());
    if (boxed) composer_->open();
    return true;
  }

  bool auto_allow() const { return cfg_.approvals == ApprovalMode::Sudo; }  // -y

  // Sends the prompt and serves requests on this thread until the turn ends, so Ctrl-C reaches them.
  RpcPeer::Reply run_turn(const std::string& text, bool& stopped, bool& sent_cancel) {
    Array content;
    if (!note_.empty()) content.push_back(text_block("[Note from serane, not the user: " + note_ + "]"));
    content.push_back(text_block(text));
    const int64_t id = peer_.begin("session/prompt", Object{{"sessionId", sid_}, {"prompt", std::move(content)}});
    cancelling_ = false;
    if (!one_shot_) composer_->open();
    RpcPeer::Reply reply;
    do {
      while (answer_permission()) {
      }
      const bool cancel = g_cancel.exchange(false);
      stopped = stopped || cancel;
      // Agents can't take a message during a turn, so sending one now ends the turn.
      if ((cancel || composer_->send_now) && !sent_cancel) {
        cancelling_ = true;
        peer_.notify("session/cancel", Object{{"sessionId", sid_}});
        sent_cancel = true;
      }
    } while (!peer_.wait(id, 50, reply));
    composer_->close();
    return reply;
  }

  void run_prompt(const std::string& text, bool retried) {
    save_files({"", "", "changes serane didn't make"}, nullptr);
    last_stop_ = "error";
    bool stopped = false, sent_cancel = false;
    const RpcPeer::Reply r = run_turn(text, stopped, sent_cancel);
    std::set<std::string> changed;
    save_files({Undo::new_turn(), text, spec_.label}, &changed);
    if (!r.ok && r.code == -32000 && !retried) return retry_signed_in(text, r.message);
    const std::string& stop = r.result["stopReason"].as_str();
    if (stopped || !r.ok || (stop != "end_turn" && !(stop == "cancelled" && sent_cancel))) composer_->stopped();
    std::lock_guard<std::mutex> g(mu_);
    transcript_.end_stream();
    if (!r.ok) {
      term_.styled(ansi::red, "error: " + r.message + "\n");
      return;
    }
    note_.clear();
    last_stop_ = stop;
    if (stop != "end_turn") term_.styled(ansi::yellow, "[" + stop + "]\n");
    transcript_.print_usage();
    report_changed(changed.size());
  }

  void retry_signed_in(const std::string& text, const std::string& why) {
    {
      std::lock_guard<std::mutex> g(mu_);
      transcript_.end_stream();
    }
    const std::string failed = sign_in(why);
    if (failed.empty()) return run_prompt(text, true);
    term_.styled(ansi::red, "error: " + failed + "\n");
  }

  void report_changed(size_t count) {
    if (count == 0) return;
    const bool one = count == 1;
    term_.styled(ansi::dim, "  " + std::to_string(count) + (one ? " file" : " files") + " changed · " +
                                (one_shot_ ? "serane undo" : "/undo") + " puts " + (one ? "it" : "them") + " back\n");
    undo_.tidy();
  }

  // The next line the user sent: one typed during the last turn, else from the prompt.
  ReadResult next_input(std::string& input) {
    ReadResult r = ReadResult::Line;
    if (composer_->next(input) || composer_->finish_draft(input, r)) {
      if (!input.empty() && r == ReadResult::Line) term_.prompt(input);
      return r;
    }
    term_.styled(ansi::bold, "›");
    term_.out(" ");
    return read_prompt(input, term_);
  }

  // Reads and runs prompts until the user leaves. A status only if the agent failed.
  std::optional<int> converse() {
    for (;;) {
      std::string input;
      const ReadResult r = next_input(input);
      if (r == ReadResult::Eof) break;
      if (r == ReadResult::Interrupted) {
        term_.out("\n");
        continue;
      }
      if (input.find_first_not_of(" \t\r\n") == std::string::npos) continue;
      if (peer_.closed()) return fail(spec_.label + " exited");
      const auto* own = local_command(input);
      if (own && own->name == "/exit" && trimmed(input.substr(5)).empty()) break;
      if (command(input)) continue;
      run_prompt(input, false);
      term_.out("\n");
    }
    for (std::string unsent; composer_->next(unsent);) term_.styled(ansi::yellow, "not sent: " + unsent + "\n");
    return std::nullopt;
  }

  // Handles a slash command of serane's own; false if the input is for the agent.
  bool command(const std::string& input) {
    const LocalCommand* cmd = local_command(input);
    if (!cmd) return false;
    const auto word = cmd->name;
    const std::string arg = trimmed(input.substr(word.size()));
    if ((cmd->args.empty() && !arg.empty()) || arg.find_first_of(" \t\r\n") != arg.npos) {
      term_.styled(ansi::yellow, "usage: " + std::string(word) + std::string(cmd->args) + "\n");
    } else if (word == "/help") {
      term_.out("Serane commands (other input goes to " + spec_.label + "):\n");
      for (const auto& c : kLocalCommands)
        term_.out("  " + std::string(c.name) + std::string(c.args) + "\n    " + std::string(c.about) + "\n");
    } else if (word == "/undo" || word == "/redo" || word == "/restore") {
      undo_files(std::string(word.substr(1)), arg);
    } else if (word == "/mode") {
      arg.empty() ? list_modes() : set_mode(arg);
    } else if (word == "/model") {
      if (arg.empty()) list_options("model");
      else if (!set_option("model", arg))
        term_.styled(ansi::yellow, spec_.label + " does not offer model selection\n");
    }
    return true;
  }

  void undo_files(const std::string& name, const std::string& arg) {
    std::string news;
    undo_command(term_, undo_, name, arg, true, news);
    if (!news.empty()) note_ += (note_.empty() ? "" : " ") + news;
  }

  void list_modes() {
    for (const Value& x : modes_["availableModes"].items()) {
      const bool current = x["id"].as_str() == modes_["currentModeId"].as_str();
      term_.out(std::string(current ? "  * " : "    ") + x["id"].as_str() + "\n");
    }
  }

  void set_mode(const std::string& mode) {
    const RpcPeer::Reply r = peer_.call("session/set_mode", Object{{"sessionId", sid_}, {"modeId", mode}}, 30000);
    if (!r.ok) {
      term_.styled(ansi::red, "error: " + r.message + "\n");
      return;
    }
    modes_.set("currentModeId", mode);
    term_.styled(ansi::dim, "mode: " + mode + "\n");
  }

  // The agent's config option of a category, or null.
  const Value* option(const std::string& category) const {
    for (const Value& o : config_options_.items())
      if (o["category"].as_str() == category) return &o;
    return nullptr;
  }

  bool set_option(const std::string& category, const std::string& value) {
    const Value* o = option(category);
    if (!o) return false;
    const Value params = Object{{"sessionId", sid_}, {"configId", (*o)["id"]}, {"value", value}};
    const RpcPeer::Reply r = peer_.call("session/set_config_option", params, 30000);
    if (!r.ok) {
      term_.styled(ansi::red, "error: " + r.message + "\n");
    } else {
      config_options_ = r.result["configOptions"];
      term_.styled(ansi::dim, category + ": " + value + "\n");
    }
    return true;
  }

  // Every option of this category, grouped values flattened.
  void list_options(const std::string& category) {
    for (const Value& o : config_options_.items()) {
      if (o["category"].as_str() != category) continue;
      const auto show = [&](const Value& x) {
        const bool current = x["value"].as_str() == o["currentValue"].as_str();
        term_.out(std::string(current ? "  * " : "    ") + x["value"].as_str() + "  ");
        term_.styled(ansi::dim, x["name"].as_str() + "\n");
      };
      for (const Value& v : o["options"].items()) {
        if (!v.find("options")) show(v);
        else
          for (const Value& x : v["options"].items()) show(x);
      }
    }
  }

  Term& term_;
  const Config& cfg_;
  const AcpAgentSpec& spec_;
  const std::vector<std::string>& launch_;
  const std::string cwd_;
  Process& proc_;
  const bool one_shot_;

  std::mutex mu_;  // the transcript and the queue, which the reader thread fills
  Transcript transcript_;
  std::deque<std::pair<Value, Value>> permissions_;  // (id, params), handled on the main thread
  std::shared_ptr<StderrTail> tail_;
  RpcPeer peer_;  // after what its reader thread uses, so it stops first

  Value init_, config_options_, modes_;
  std::string sid_, note_, undo_problem_, last_stop_ = "error";
  bool cancelling_ = false;  // the turn has been cancelled, so nothing more may be approved
  Undo undo_;
  std::optional<Composer> composer_;
};

}  // namespace

int run_acp_client(const std::string& agent_id, const Config& cfg, const std::string& prompt,
                   const std::vector<McpServerConfig>& mcp_servers) {
  Term term(cfg.color);
  const std::vector<AcpAgentSpec> agents = acp_agents();
  const AcpAgentSpec* spec = find_acp_agent(agents, agent_id);
  if (!spec) {
    std::string ids;
    for (const auto& a : agents) ids += (ids.empty() ? "" : ", ") + a.id;
    std::fprintf(stderr, "serane: unknown agent \"%s\" (known: %s)\n", agent_id.c_str(), ids.c_str());
    return 2;
  }
  const std::vector<std::string>* launch = acp_launch(*spec);
  if (!launch) {
    std::fprintf(stderr, "serane: can't start %s: %s\n", spec->label.c_str(), spec->install_hint.c_str());
    return 1;
  }

  const std::string cwd = fs::current_path().string();
  std::string err;
  Process proc;
  std::vector<std::string> argv = *launch;
  argv[0] = expand_home(argv[0]);
  if (!spawn_process(argv, spec->env, cwd, proc, err, /*keep_keys=*/true)) {
    std::fprintf(stderr, "serane: %s\n", err.c_str());
    return 1;
  }
  Session session(term, cfg, *spec, *launch, cwd, proc, !prompt.empty());
  return session.run(prompt, mcp_servers);
}

}  // namespace ax
