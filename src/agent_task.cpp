#include "agent_task.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>

#include "agent.hpp"
#include "hooks.hpp"
#include "permissions.hpp"
#include "project_copy.hpp"
#include "shell_policy.hpp"
#include "util.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;
using json::Array;
using json::Object;
using json::Value;

constexpr int kStartTimeout = 180000;    // npx may have to fetch an adapter
constexpr int kSessionTimeout = 120000;
constexpr auto kCancelGrace = std::chrono::seconds(5);
constexpr int kSignInNeeded = -32000;

std::string one_line(const std::string& text, size_t max = 160) {
  const std::string line = visible(text.substr(0, text.find_first_of("\r\n")));
  return line.size() > max ? clip_text(line, max) + "…" : line;
}

// A cost as it is shown, such as "0.25 USD".
std::string money(const Value& cost) {
  char b[64];
  std::snprintf(b, sizeof b, "%.2f %s", cost["amount"].as_num(), cost["currency"].as_str().substr(0, 8).c_str());
  return b;
}

// What the agent sends, collected on the connection's thread. The task's thread answers its questions.
class Inbox {
 public:
  // What is waiting for the task's thread: tool calls to show, and at most one request with what is known of the
  // call it is about.
  struct Pending {
    std::vector<std::string> started;
    Value request, call;
  };

  void take(const Value& msg) {
    std::lock_guard<std::mutex> lock(mu_);
    if (msg.find("id")) requests_.push_back(msg);
    else if (msg["method"].as_str() == "session/update") update(msg["params"]["update"]);
  }

  Pending drain() {
    std::lock_guard<std::mutex> lock(mu_);
    Pending next;
    next.started.swap(started_);
    if (requests_.empty()) return next;
    next.request = std::move(requests_.front());
    requests_.pop_front();
    next.call = calls_[next.request["params"]["toolCall"]["toolCallId"].as_str()];
    return next;
  }

  // Its last message, and the cost as it states it.
  void summarize(std::string& report, std::string& cost) {
    std::lock_guard<std::mutex> lock(mu_);
    report = text_.empty() ? last_text_ : text_;
    cost = cost_;
  }

 private:
  // The rest expects mu_ to be held.
  void update(const Value& u) {
    const std::string& kind = u["sessionUpdate"].as_str();
    if (kind == "agent_message_chunk") {
      if (u["content"]["type"].as_str() == "text") text_ += u["content"]["text"].as_str();
    } else if (kind == "tool_call") {
      tool_call(u);
    } else if (kind == "tool_call_update") {
      remember(u);
    } else if (kind == "usage_update" && u["cost"].is_object()) {
      cost_ = money(u["cost"]);
    }
  }

  // A tool call ends the message being written.
  void tool_call(const Value& u) {
    remember(u);
    if (!text_.empty()) last_text_ = std::move(text_);
    text_.clear();
    const std::string& title = u["title"].as_str();
    started_.push_back(title.empty() ? "tool" : title);
  }

  void remember(const Value& u) {
    Value& known = calls_[u["toolCallId"].as_str()];
    for (const auto& [k, v] : u.members())
      if (k != "sessionUpdate" && !v.is_null()) known.set(k, v);
  }

  std::mutex mu_;
  std::deque<Value> requests_;
  std::vector<std::string> started_;
  std::map<std::string, Value> calls_;          // what is known of each tool call
  std::string text_, last_text_, cost_;         // the message it is writing, and the last one before a tool call
};

// Answers a permission request with the first of the offered options that is of one of these kinds, taken in this
// order; "cancelled" if none is.
void answer_permission(RpcPeer& peer, const Value& request, std::initializer_list<const char*> kinds) {
  auto reply = [&](Object outcome) {
    peer.respond(request["id"], Value(Object{{"outcome", Value(std::move(outcome))}}));
  };
  for (const char* kind : kinds)
    for (const Value& option : request["params"]["options"].items())
      if (option["kind"].as_str() == kind) return reply({{"outcome", "selected"}, {"optionId", option["optionId"]}});
  reply({{"outcome", "cancelled"}});
}

// Once: only this time. Allow and Always: whichever is offered, preferring the one or the other.
enum class Verdict { Cancel, Reject, Once, Allow, Always };

void answer(RpcPeer& peer, const Value& request, Verdict verdict) {
  switch (verdict) {
    case Verdict::Cancel: return answer_permission(peer, request, {});
    case Verdict::Reject: return answer_permission(peer, request, {"reject_once", "reject_always"});
    case Verdict::Once: return answer_permission(peer, request, {"allow_once"});
    case Verdict::Allow: return answer_permission(peer, request, {"allow_once", "allow_always"});
    case Verdict::Always: return answer_permission(peer, request, {"allow_always", "allow_once"});
  }
}

// ": \"what the user typed\"" after `lead`, or nothing.
std::string quoted(const char* lead, const std::string& said) {
  return said.empty() ? "" : lead + ("\"" + said + "\"");
}

std::string list(const std::vector<std::string>& paths) {
  constexpr size_t kShown = 10;
  std::string out;
  for (size_t i = 0; i < std::min(paths.size(), kShown); ++i) out += (i ? ", " : "") + visible(paths[i]);
  return out + (paths.size() > kShown ? " and " + std::to_string(paths.size() - kShown) + " more" : "");
}

// What the agent may do and which of its changes are kept: plugins' hooks, the approval mode, then the user.
class Gate {
 public:
  Gate(const AgentTask& task, Frontend& fe, const std::atomic<bool>& cancel, ProjectCopy& copy, std::string& notes)
      : task_(task), fe_(fe), cancel_(cancel), copy_(copy), notes_(notes) {}

  bool declined() const { return declined_; }  // the user said no to something it asked for

  // For a permission request. `call` is what the updates said; the request may know more.
  Verdict permission(const Value& request, Value call) {
    if (!call.is_object()) call = Value(Object{});
    for (const auto& [k, v] : request["params"]["toolCall"].members())
      if (!v.is_null()) call.set(k, v);
    return decide(call);
  }

  void take_changes() {
    std::vector<ProjectCopy::Change> changes;
    std::vector<std::string> outside, taken;
    std::string error;
    if (!copy_.changes(task_.files, changes, outside, error))
      return note("Its changes couldn't be read, so none were kept: " + error);
    for (const ProjectCopy::Change& c : changes) keep(c, taken);
    if (!taken.empty()) note("Changed: " + list(taken) + ".");
    if (outside.empty()) return;
    const char* why = task_.files.empty() ? "This task may not change files, so its changes were discarded: "
                                          : "Changed outside the task's files, so discarded: ";
    note(why + list(outside) + ".");
  }

  void note(const std::string& line) { notes_ += (notes_.empty() ? "" : "\n") + line; }

 private:
  Verdict decide(const Value& call) {
    if (cancel_.load()) return Verdict::Cancel;
    const std::string command = agent_command(call);
    std::string ask;
    if (!command.empty()) {
      const std::string no = check("bash", Value(Object{{"command", command}}), copy_.cwd(), ask);
      if (!no.empty()) {
        if (cancel_.load()) return Verdict::Cancel;
        return reject("Not allowed: " + one_line(command) + ", because " + no);
      }
    }
    if (ask.empty() && agent_may(call, copy_.root(), copy_.cwd(), task_.approvals)) return Verdict::Allow;
    return ask_user(call, command, ask);
  }

  Verdict ask_user(const Value& call, const std::string& command, const std::string& ask) {
    const std::string& title = call["title"].as_str();
    const bool shell = !command.empty();
    Value input = shell ? Value(Object{{"command", command}}) : Value(Object{{"action", one_line(title, 400)}});
    if (!shell && call["rawInput"].is_object()) input.set("input", call["rawInput"]);
    const std::string about = "in its private copy of the project" + (ask.empty() ? "" : "\n" + ask);
    std::string said;
    const Frontend::Approval a = fe_.approve("", shell ? "bash" : "agent action", input, about, said);
    // ACP has no way to tell the agent why, but the orchestrator can act on it.
    if (a == Frontend::Approval::Deny)
      return reject("The user declined: " + one_line(shell ? command : title) + quoted(" — ", said));
    if (!ask.empty()) return Verdict::Once;  // a hook that asks does so each time
    return a == Frontend::Approval::AllowAlways ? Verdict::Always : Verdict::Allow;
  }

  Verdict reject(const std::string& why) {
    declined_ = true;
    note(why);
    return Verdict::Reject;
  }

  // Why plugins' hooks don't let this happen, or "". `ask`: why the user must be asked.
  std::string check(const std::string& name, const Value& input, const std::string& cwd, std::string& ask) {
    if (!task_.hooks) return "";
    HookOutcome out = task_.hooks->ask(HookEvent::PreTool,
                                       {{"tool", name}, {"input", input}, {"cwd", cwd}, {"role", task_.role}}, name, &cancel_);
    if (cancel_.load()) return "the user interrupted";
    ask = std::move(out.ask);
    return out.why;
  }

  // Whether the session would make this change without asking.
  bool unasked(const std::string& name, const Value& input) const {
    if (task_.approvals == ApprovalMode::Sudo) return true;
    if (!tool_needs_approval(name, input, task_.cwd, "", auto_policy(task_.approvals))) return true;
    const std::vector<std::string> rules = saved_permissions(task_.cwd);
    return std::any_of(rules.begin(), rules.end(),
                       [&](const std::string& key) { return always_covers(key, name, input, task_.cwd); });
  }

  // Asks about a change as the session's own tools would make it. `why` says why not.
  bool approved(const ProjectCopy::Change& c, std::string& why) {
    const std::string name = c.deleted ? "apply_patch" : "write_file";
    const Value input = c.deleted
                            ? Value(Object{{"patch", "*** Begin Patch\n*** Delete File: " + c.path + "\n*** End Patch\n"}})
                            : Value(Object{{"path", c.path}, {"content", c.content}});
    std::string ask, said;
    if (why = check(name, input, task_.cwd, ask); !why.empty()) return false;
    if (ask.empty() && unasked(name, input)) return true;
    const Frontend::Approval a = fe_.approve("", name, input, ask, said);
    if (a == Frontend::Approval::AllowAlways && ask.empty()) save_permission(task_.cwd, always_key(name, input, task_.cwd));
    if (a != Frontend::Approval::Deny) return true;
    why = "the user declined it" + quoted(": ", said);
    return false;
  }

  // Takes one change back into the project. A change with a problem is not asked about: take_back says why not.
  void keep(const ProjectCopy::Change& c, std::vector<std::string>& taken) {
    const std::string rel = fs::path(c.path).lexically_relative(task_.cwd).string();
    std::string why;
    if ((!c.problem.empty() || approved(c, why)) && copy_.take_back(c, why))
      taken.push_back(rel + (c.deleted ? " (deleted)" : ""));
    else
      note("Not kept: " + visible(rel) + ", because " + why + ".");
  }

  const AgentTask& task_;
  Frontend& fe_;
  const std::atomic<bool>& cancel_;
  ProjectCopy& copy_;
  std::string& notes_;
  bool declined_ = false;
};

// The agent's process and the ACP session with it.
class Link {
 public:
  Link(const AgentTask& task, const std::atomic<bool>& cancel) : task_(task), cancel_(cancel) {}
  ~Link() { stop(); }

  void stop() {
    if (proc_.pid > 0) terminate_process(proc_);
  }

  // Starts the agent in `cwd` and opens a session with the task's model and effort.
  bool start(const std::string& cwd, std::string& error) {
    if (!launch(cwd, error)) return false;
    RpcPeer::Reply r = peer_->call("initialize", acp_initialize_params(false), kStartTimeout, &cancel_);
    if (!r.ok) {
      error = explain("initialize", r);
      return false;
    }
    r = peer_->call("session/new", Value(Object{{"cwd", cwd}, {"mcpServers", Value(Array{})}}), kSessionTimeout, &cancel_);
    if (!r.ok) {
      error = explain("session/new", r);
      return false;
    }
    session_ = r.result["sessionId"].as_str();
    Value options = r.result["configOptions"];
    return choose(options, "model", task_.model, error) && choose(options, "thought_level", task_.effort, error);
  }

  int64_t send_prompt() {
    const Value brief(Object{{"type", "text"}, {"text", task_.brief}});
    return peer_->begin("session/prompt", Value(Object{{"sessionId", session_}, {"prompt", Value(Array{brief})}}));
  }

  void cancel_turn() { peer_->notify("session/cancel", Value(Object{{"sessionId", session_}})); }
  RpcPeer& peer() { return *peer_; }
  Inbox& inbox() { return *inbox_; }

  std::string explain(const std::string& step, const RpcPeer::Reply& r) const {
    if (r.code == kSignInNeeded)
      return task_.agent.label + " isn't signed in. Ask the user to run `serane -a " + task_.agent.id + "` once and sign in.";
    return step + ": " + (r.message.empty() ? "no response" : r.message);
  }

  // `why`, and the end of what the agent wrote to stderr.
  std::string with_stderr(const std::string& why) const {
    const std::string tail = tail_ ? tail_->text(5, peer_ && peer_->closed()) : "";
    return tail.empty() ? why : why + "\n" + visible(tail);
  }

 private:
  bool launch(const std::string& cwd, std::string& error) {
    const std::vector<std::string>* command = acp_launch(task_.agent);
    if (!command) {
      error = task_.agent.install_hint;
      return false;
    }
    std::vector<std::string> argv = *command;
    argv[0] = expand_home(argv[0]);
    if (!spawn_process(argv, task_.agent.env, cwd, proc_, error, /*keep_keys=*/true)) return false;
    tail_ = StderrTail::start(proc_.err);
    peer_ = std::make_unique<RpcPeer>(proc_.out, proc_.in);
    peer_->start([inbox = inbox_](const Value& msg) { inbox->take(msg); });
    return true;
  }

  bool choose(Value& options, const char* category, const std::string& wanted, std::string& error) {
    if (wanted.empty()) return true;
    std::string id, value;
    if (!agent_option(options, category, wanted, id, value, error)) {
      error = task_.agent.label + " " + error;
      return false;
    }
    const Value params(Object{{"sessionId", session_}, {"configId", id}, {"value", value}});
    const RpcPeer::Reply r = peer_->call("session/set_config_option", params, 30000, &cancel_);
    if (!r.ok) {
      error = explain("choosing " + wanted, r);
      return false;
    }
    if (r.result["configOptions"].is_array()) options = r.result["configOptions"];  // one can depend on another
    return true;
  }

  const AgentTask& task_;
  const std::atomic<bool>& cancel_;
  Process proc_;
  std::shared_ptr<StderrTail> tail_;
  std::shared_ptr<Inbox> inbox_ = std::make_shared<Inbox>();  // the connection's thread may outlive this
  std::unique_ptr<RpcPeer> peer_;
  std::string session_;
};

class Runner {
 public:
  Runner(const AgentTask& task, Frontend& fe, const std::atomic<bool>& cancel)
      : task_(task), fe_(fe), cancel_(cancel), gate_(task, fe, cancel, copy_, out_.notes), link_(task, cancel) {}

  AgentOutcome run() {
    std::string error;
    if (!copy_.create(task_.cwd, cancel_, error) || !link_.start(copy_.cwd(), error)) return fail(error);
    prompt();
    link_.stop();  // so nothing it left running changes the copy from here on
    // An agent that is stopped may leave files half done, and nobody will look at them.
    if (cancel_.load()) out_.stop = "cancelled", out_.notes = "Its changes were discarded.";
    else gate_.take_changes();
    return std::move(out_);
  }

 private:
  AgentOutcome fail(const std::string& why) {
    out_.stop = cancel_.load() ? "cancelled" : "error";
    out_.failure = link_.with_stderr(why);
    return std::move(out_);
  }

  // Sends the brief and answers the agent until its turn ends, or it ignores being cancelled.
  void prompt() {
    const int64_t id = link_.send_prompt();
    RpcPeer::Reply r;
    std::optional<std::chrono::steady_clock::time_point> give_up;  // set once it has been asked to stop
    while (!link_.peer().wait(id, 50, r)) {
      serve();
      const auto now = std::chrono::steady_clock::now();
      if (cancel_.load() && !give_up) {
        give_up = now + kCancelGrace;
        link_.cancel_turn();
      }
      if (give_up && now > *give_up) {
        link_.peer().forget(id);
        break;
      }
    }
    serve();
    link_.inbox().summarize(out_.report, out_.cost);
    finished(r, give_up.has_value());
  }

  void finished(const RpcPeer::Reply& r, bool cancelled) {
    if (r.ok) {
      const std::string& reason = r.result["stopReason"].as_str();
      out_.stop = reason.empty() ? "end_turn" : reason;
    } else if (!cancelled) {
      out_.stop = "error";
      out_.failure = link_.with_stderr(link_.explain("the agent stopped", r));
    }
    // Some agents end their turn when an action is declined, and call that cancelled. Nobody cancelled the task.
    if (out_.stop == "cancelled" && !cancel_.load()) out_.stop = gate_.declined() ? "denied" : "error";
  }

  // Shows the tool calls that started and answers the requests that came in.
  void serve() {
    for (;;) {
      Inbox::Pending next = link_.inbox().drain();
      for (const std::string& title : next.started) fe_.tool_start("", one_line(title), Value(Object{}));
      if (next.request.is_null()) return;
      const std::string& method = next.request["method"].as_str();
      if (method == "session/request_permission")
        answer(link_.peer(), next.request, gate_.permission(next.request, std::move(next.call)));
      else
        link_.peer().respond_error(next.request["id"], -32601, "serane does not support " + method);
    }
  }

  const AgentTask& task_;
  Frontend& fe_;
  const std::atomic<bool>& cancel_;
  AgentOutcome out_;
  ProjectCopy copy_;  // before link_, so the agent is gone before its folder is
  Gate gate_;
  Link link_;
};

bool in_copy(const std::string& path, const std::string& copy, const std::string& cwd) {
  if (path.empty()) return false;
  std::error_code ec;
  const fs::path p = fs::path(path).is_absolute() ? fs::path(path) : fs::path(cwd) / path;
  const std::string real = fs::weakly_canonical(p.lexically_normal(), ec).string();
  if (ec || real.size() <= copy.size() || !real.starts_with(copy) || real[copy.size()] != '/') return false;
  // The copy's git settings can make later git commands run programs.
  const fs::path inside(real.substr(copy.size() + 1));
  return std::none_of(inside.begin(), inside.end(), [](const fs::path& part) { return part == ".git"; });
}

// Every path a call says it touches: its locations, the files of its diffs and the usual input fields.
std::vector<std::string> paths_named(const Value& call) {
  std::vector<std::string> paths;
  for (const Value& l : call["locations"].items()) paths.push_back(l["path"].as_str());
  for (const Value& c : call["content"].items())
    if (c["type"].as_str() == "diff") paths.push_back(c["path"].as_str());
  for (const char* key : {"path", "file_path", "filePath"})
    if (const Value* p = call["rawInput"].find(key)) paths.push_back(p->as_str());
  return paths;
}

using Choices = std::vector<std::pair<std::string, std::string>>;  // value, name

// The values a config option can take, those in groups included.
Choices choices_of(const Value& option) {
  Choices choices;
  auto add = [&](const Value& v) { choices.emplace_back(v["value"].as_str(), v["name"].as_str()); };
  for (const Value& entry : option["options"].items()) {
    if (const Value* group = entry.find("options"))
      for (const Value& member : group->items()) add(member);
    else
      add(entry);
  }
  return choices;
}

// The choice that `wanted` names: exactly by value or name, or else the only one that contains it. When there is
// no such one, `several` says whether more than one contained it.
bool match_choice(const Choices& choices, const std::string& wanted, std::string& value, bool& several) {
  const std::string w = lowered(wanted);
  std::vector<std::string> partly;
  for (const auto& [v, name] : choices) {
    const std::string low_value = lowered(v), low_name = lowered(name);
    if (low_value == w || low_name == w) {
      value = v;
      return true;
    }
    if (low_value.find(w) != std::string::npos || low_name.find(w) != std::string::npos) partly.push_back(v);
  }
  several = partly.size() > 1;
  if (partly.size() != 1) return false;
  value = partly[0];
  return true;
}

}  // namespace

std::string agent_command(const Value& call) {
  const Value& command = call["rawInput"]["command"];
  if (command.is_string()) return command.as_str();
  if (!command.is_array() || command.size() == 0) return "";
  // ["/bin/zsh", "-lc", "make test"] is the command it holds. Anything else is shown whole, and asked about.
  if (command.size() == 3) {
    const std::string shell = fs::path(command.at(0).as_str()).filename().string();
    const std::string& flag = command.at(1).as_str();
    if ((shell == "bash" || shell == "zsh" || shell == "sh") && (flag == "-c" || flag == "-lc")) return command.at(2).as_str();
  }
  return command.dump();
}

bool agent_may(const Value& call, const std::string& copy, const std::string& cwd, ApprovalMode mode) {
  if (mode == ApprovalMode::Sudo) return true;
  const std::string& kind = call["kind"].as_str();
  const std::string command = agent_command(call);
  if (kind == "execute" || !command.empty()) {
    const std::string& dir = call["rawInput"]["cwd"].as_str();
    std::error_code ec;
    if (!dir.empty() && fs::weakly_canonical(dir, ec).string() != cwd) return false;
    return !command.empty() && can_auto_run(command, cwd, "", auto_policy(mode));
  }
  static const std::set<std::string> file_kinds = {"edit", "delete", "move", "read", "search"};
  if (!file_kinds.count(kind)) return false;
  const std::vector<std::string> paths = paths_named(call);
  return !paths.empty() &&
         std::all_of(paths.begin(), paths.end(), [&](const std::string& p) { return in_copy(p, copy, cwd); });
}

bool agent_option(const Value& options, const std::string& category, const std::string& wanted, std::string& id,
                  std::string& value, std::string& error) {
  const char* what = category == "model" ? "model" : "effort";
  const auto& all_options = options.items();
  const auto option = std::find_if(all_options.begin(), all_options.end(),
                                   [&](const Value& o) { return o["category"].as_str() == category; });
  if (option == all_options.end()) {
    error = std::string("doesn't let its ") + what + " be chosen; leave out \"" + what + "\"";
    return false;
  }
  id = (*option)["id"].as_str();
  const Choices choices = choices_of(*option);
  bool several = false;
  if (match_choice(choices, wanted, value, several)) return true;
  std::string all;
  for (const auto& [v, name] : choices) all += (all.empty() ? "" : ", ") + v;
  error = std::string(several ? "has more than one " : "has no ") + what + " like " + visible(wanted) +
          " (it has: " + visible(all) + ")";
  return false;
}

AgentOutcome run_agent_task(const AgentTask& task, Frontend& fe, const std::atomic<bool>& cancel) {
  return Runner(task, fe, cancel).run();
}

}  // namespace ax
