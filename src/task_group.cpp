#include "task_group.hpp"
#include "patch.hpp"
#include "provider.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "acp.hpp"
#include "agent.hpp"
#include "agent_task.hpp"
#include "shell_policy.hpp"
#include "util.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;
using json::Array;
using json::Object;
using json::Value;

std::string canonical(const std::string& path, const std::string& cwd) {
  std::error_code ec;
  fs::path p = fs::path(path).is_absolute() ? fs::path(path) : fs::path(cwd) / path;
  fs::path c = fs::weakly_canonical(p.lexically_normal(), ec);
  if (ec) return "";
  std::string s = c.string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

bool valid_id(const std::string& id) {
  return !id.empty() && id.size() <= 32 && std::all_of(id.begin(), id.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
  });
}

bool text_field(const Value& v, const char* key, std::string& out, size_t max, bool required, const std::string& where,
                std::string& error) {
  const Value* f = v.find(key);
  if (!f || (f->is_string() && f->as_str().empty())) {
    if (required) error = where + "\"" + key + "\" is required";
    return !required;
  }
  if (!f->is_string()) { error = where + "\"" + key + "\" must be a string"; return false; }
  if (f->as_str().size() > max) {
    error = where + "\"" + key + "\" is longer than " + std::to_string(max) + " bytes; put details in files and point to them";
    return false;
  }
  out = f->as_str();
  return true;
}

std::string tokens(int64_t n) {
  if (n < 1000) return std::to_string(n);
  char buf[32];
  std::snprintf(buf, sizeof buf, n < 100000 ? "%.1fk" : "%.0fk", n / 1000.0);
  return buf;
}

template <class Items, class Name>
std::string joined(const Items& items, Name name) {
  std::string out;
  for (const auto& item : items) {
    const std::string one = name(item);
    if (!one.empty()) out += (out.empty() ? "" : ", ") + one;
  }
  return out;
}

std::string as_is(const std::string& s) { return s; }

// The roles a task may be given.
std::string given_role(const Role& role) { return role.name == "orchestrator" ? "" : role.name; }

// --- The tool definition

std::string role_line(const Role& r) {
  std::string line = "\n- " + r.name + ": " + r.description + " Runs on: " + role_runs_on(r) + ".";
  if (!r.agent.empty()) return line + (r.edits ? " Another agent; may change files." : " Another agent; read-only.");
  const std::string tools = joined(r.tools, as_is);
  return line + " Tools: " + (tools.empty() ? "none" : tools) + ".";
}

std::string tool_description(const TeamConfig& team) {
  std::string roles;
  for (const Role& r : team.roles)
    if (r.name != "orchestrator") roles += role_line(r);
  return
      "Delegate work to child agents that run in parallel, each with a fresh context (they don't see this conversation), "
      "in a role the user configured. You are the orchestrator: split the work into independent tasks, give each a "
      "complete brief, and give shared interfaces and rules in `contract`. A task that may change files must list them "
      "in `files`; tasks in one group can't share files, and a child can't write anything else. Children's shell commands "
      "may only read, so run builds and tests yourself afterwards. This call waits until every task has finished and "
      "returns each child's report. Reports are the children's own claims: review the changes and check them before "
      "you rely on them or report to the user. Use it for work that splits cleanly; do small or tightly coupled changes "
      "yourself. A role that runs on another agent works in a private copy of the project, where it can also build and "
      "test; only changes to its `files` are brought back.\n\nRoles:" + roles;
}

Value string_property(const std::string& description) {
  return Value(Object{{"type", "string"}, {"description", description}});
}

Value task_schema() {
  const std::string agents = joined(ready_agents(), as_is);
  const std::string providers = joined(ready_providers(), [](const Provider* p) { return p->id; });
  const auto listing = [](const char* label, const std::string& ids) {
    return ids.empty() ? std::string() : std::string(" (") + label + ": " + ids + ")";
  };
  Object properties{
      {"id", string_property("Short unique id, such as engine or ui (a-z, 0-9, - and _)")},
      {"title", string_property("One line: what this task does")},
      {"role", string_property("A role from the list above")},
      {"prompt", string_property("The full brief: goal, context, constraints, how to check it")},
      {"files", Value(Object{{"type", "array"}, {"items", Value(Object{{"type", "string"}})},
                             {"description", "Files or folders this task may create or change, relative to the working directory"}})},
      {"provider", string_property("Only if the user asked: another provider" + listing("ready", providers))},
      {"agent", string_property("Only if the user asked: have another agent do the task" + listing("installed", agents))},
      {"model", string_property("Only if the user asked: another model")},
      {"effort", string_property("Only if the user asked: another effort level")},
  };
  return Value(Object{{"type", "object"},
                      {"properties", Value(std::move(properties))},
                      {"required", Value(Array{"id", "role", "prompt"})}});
}

// --- Reading a call

// The text fields of a task besides its id, in the order they are checked.
struct TextField {
  const char* key;
  std::string TaskSpec::* to;
  size_t max;
  bool required;
};
constexpr TextField kTaskFields[] = {
    {"title", &TaskSpec::title, 200, false},       {"role", &TaskSpec::role, 32, true},
    {"prompt", &TaskSpec::prompt, kMaxPrompt, true}, {"provider", &TaskSpec::provider, 64, false},
    {"agent", &TaskSpec::agent, 64, false},        {"model", &TaskSpec::model, 128, false},
    {"effort", &TaskSpec::effort, 16, false}};

// Why the role can't take the task as asked, or "".
std::string role_problem(const TaskSpec& spec, const Role* role, const TeamConfig& team) {
  if (spec.role == "orchestrator") return "the orchestrator role is yours; give the task another role";
  if (!role) return "there is no role " + visible(spec.role) + " (roles: " + joined(team.roles, given_role) + ")";
  if (!spec.agent.empty() && !spec.provider.empty()) return "give it an agent or a provider, not both";
  if (!spec.provider.empty() && !role->agent.empty())
    return "the " + role->name + " role runs on another agent, so it can't take a provider; use another role";
  return "";
}

// Takes the files a task asks to change. Why not, or "".
std::string take_files(const Value& task, const Role& role, const std::string& root, TaskSpec& spec) {
  const Value* files = task.find("files");
  if (!files) return "";
  if (!files->is_array()) return "\"files\" must be an array of paths";
  if (files->size() && !writes(role)) return "the " + role.name + " role can't change files, so it can't be given any";
  for (const Value& f : files->items()) {
    if (!f.is_string() || f.as_str().empty() || f.as_str().find('\0') != std::string::npos)
      return "each entry of \"files\" must be a path";
    const std::string path = canonical(f.as_str(), root);
    if (path.empty() || path == root || !text_path_inside(path, root))
      return visible(f.as_str()) + " isn't inside the working directory";
    spec.files.push_back(path);
    spec.shown.push_back(f.as_str());
  }
  return "";
}

// Why `spec` can't run beside an earlier task, or "".
std::string overlap(const std::vector<TaskSpec>& earlier, const TaskSpec& spec) {
  for (const TaskSpec& other : earlier)
    for (size_t i = 0; i < other.files.size(); ++i)
      for (size_t j = 0; j < spec.files.size(); ++j) {
        const std::string &theirs = other.files[i], &ours = spec.files[j];
        if (!text_path_inside(theirs, ours) && !text_path_inside(ours, theirs)) continue;
        return "tasks " + other.id + " and " + spec.id + " would both change " + visible(other.shown[i]) +
               (theirs == ours ? "" : " / " + visible(spec.shown[j])) + "; give each file to one task";
      }
  return "";
}

bool parse_task(const Value& task, const TeamConfig& team, const std::string& root, const std::vector<TaskSpec>& earlier,
                TaskSpec& spec, std::string& error) {
  const auto fail = [&](std::string why) {
    error = std::move(why);
    return false;
  };
  if (!task.is_object()) return fail("each task must be an object");
  if (!text_field(task, "id", spec.id, 32, true, "a task: ", error)) return false;
  if (!valid_id(spec.id)) return fail("task id \"" + visible(spec.id) + "\" may only have letters, digits, - and _");
  if (std::ranges::any_of(earlier, [&](const TaskSpec& other) { return other.id == spec.id; }))
    return fail("two tasks are called " + spec.id);
  const std::string where = "task " + spec.id + ": ";
  for (const TextField& field : kTaskFields)
    if (!text_field(task, field.key, spec.*field.to, field.max, field.required, where, error)) return false;
  const Role* role = team.find(spec.role);
  std::string why = role_problem(spec, role, team);
  if (why.empty()) why = take_files(task, *role, root, spec);
  if (!why.empty()) return fail(where + why);
  why = overlap(earlier, spec);
  return why.empty() || fail(why);
}

// Work for the thread that runs the group: everything a child needs from the frontend.
class Broker {
 public:
  void post(std::function<void()> job) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      jobs_.push_back(std::move(job));
    }
    cv_.notify_one();
  }
  // A child has finished. Queued behind everything it posted.
  void finished() {
    post([this] { ++finished_; });
  }
  // Runs jobs until `total` children have finished. `tick` runs at least every 100 ms.
  void serve(size_t total, const std::function<void()>& tick) {
    while (finished_ < total) {
      for (auto& job : take()) job();
      tick();
    }
  }

 private:
  std::deque<std::function<void()>> take() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(100), [&] { return !jobs_.empty(); });
    return std::exchange(jobs_, {});
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> jobs_;
  size_t finished_ = 0;  // only the serving thread's
};

// A child's frontend: shows nothing itself, and passes approvals and progress to the group's thread.
class ChildFrontend : public Frontend {
 public:
  ChildFrontend(Broker& broker, Frontend& parent, std::string label, const std::atomic<bool>& cancel)
      : broker_(broker), parent_(parent), label_(std::move(label)), cancel_(cancel) {}

  Approval approve(const std::string& id, const std::string& name, const json::Value& input, const std::string& about,
                   std::string& feedback) override {
    auto answer = std::make_shared<std::promise<std::pair<Approval, std::string>>>();
    auto result = answer->get_future();
    broker_.post([=, this] {
      std::string said;
      // Once the group is cancelled, nobody is asked any more.
      const Approval a = cancel_.load() ? Approval::Deny
                                        : parent_.approve(id, name, input, label_ + (about.empty() ? "" : ": " + about), said);
      answer->set_value({a, said});
    });
    auto [a, said] = result.get();
    feedback = said;
    return a;
  }
  void tool_start(const std::string&, const std::string& name, const json::Value& input) override {
    std::string line = label_ + " › " + name + (input.size() ? " " + tool_summary(name, input) : "");
    // Not `this`: the child may be gone by the time this runs.
    broker_.post([&parent = parent_, line] { parent.notice(Level::Info, visible(line)); });
  }
  void notice(Level level, const std::string& message) override {
    if (level == Level::Info) return;
    broker_.post([&parent = parent_, level, m = label_ + ": " + message] { parent.notice(level, m); });
  }

 private:
  Broker& broker_;
  Frontend& parent_;
  std::string label_;
  const std::atomic<bool>& cancel_;
};

struct Child {
  const TaskSpec* spec = nullptr;
  Config cfg;  // of a serane child agent
  std::optional<AgentTask> agent;  // or the other agent that does it
  std::string runs_on;             // "deepseek/deepseek-flash", "Claude Code"
  std::string brief, label;
  std::atomic<bool> cancel{false};
  // Results, written by its worker thread before it reports that it finished.
  std::string stop = "error", report, failure, notes, cost;
  Usage usage;
  double seconds = 0;
};

void run_child(Child& c, Broker& broker, Frontend& parent) {
  const auto t0 = std::chrono::steady_clock::now();
  try {
    ChildFrontend fe(broker, parent, c.label, c.cancel);
    if (c.agent) {
      AgentOutcome done = run_agent_task(*c.agent, fe, c.cancel);
      c.stop = done.stop, c.report = done.report, c.failure = done.failure, c.notes = done.notes, c.cost = done.cost;
    } else {
      Agent agent(c.cfg, &fe, nullptr, &c.cancel);
      c.stop = agent.run_turn(c.brief);
      c.report = agent.last_reply();
      c.usage = agent.totals();
      agent.clear();  // stops anything it left running
    }
  } catch (const std::exception& e) {
    c.stop = "error";
    c.failure = e.what();
  } catch (...) {
    c.stop = "error";
    c.failure = "unknown error";
  }
  c.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// --- Making the children

// The task's own choice wins; the role's model and effort are meant for the role's own agent.
bool use_other_agent(Child& c, const std::string& agent, const TaskRequest& request, const Role& role,
                     const Config& orchestrator, std::string& error) {
  const TaskSpec& t = *c.spec;
  AgentTask a;
  if (!child_agent(agent, a.agent, error)) return false;
  const bool own = agent == role.agent;
  a.model = !t.model.empty() ? t.model : own ? role.model : "";
  a.effort = !t.effort.empty() ? t.effort : own ? role.effort : "";
  a.brief = task_brief(request, t, role, true);
  a.cwd = canonical(orchestrator.cwd, orchestrator.cwd);
  a.files = t.files;
  a.approvals = orchestrator.approvals;
  a.hooks = orchestrator.hooks;
  a.role = t.role;
  c.runs_on = a.agent.label + (a.model.empty() ? "" : " " + a.model);
  c.agent = std::move(a);
  return true;
}

// A task with no files isn't offered the tools that write them.
bool use_own_agent(Child& c, const TaskRequest& request, const Role& role, const Config& orchestrator, std::string& error) {
  const TaskSpec& t = *c.spec;
  if (!child_config(orchestrator, role, t.provider, t.model, t.effort, c.cfg, error)) return false;
  c.runs_on = c.cfg.provider + "/" + c.cfg.model;
  auto policy = std::make_shared<ToolPolicy>();
  policy->task = t.id;
  for (const std::string& tool : role.tools)
    if (!t.files.empty() || !is_file_write_tool(tool)) policy->tools.insert(tool);
  policy->files = t.files;
  c.cfg.policy = policy;
  c.brief = task_brief(request, t, role);
  return true;
}

std::unique_ptr<Child> make_child(const TaskRequest& request, const TaskSpec& t, const TeamConfig& team,
                                  const Config& orchestrator, std::string& error) {
  auto c = std::make_unique<Child>();
  c->spec = &t;
  const Role& role = *team.find(t.role);
  const std::string agent = task_agent(t, role);
  const bool ok = agent.empty() ? use_own_agent(*c, request, role, orchestrator, error)
                                : use_other_agent(*c, agent, request, role, orchestrator, error);
  if (!ok) return nullptr;
  c->label = "task " + t.id + " (" + role.name + ", " + c->runs_on + ")";
  return c;
}

// --- Running them

using Children = std::vector<std::unique_ptr<Child>>;

// One child, on a worker thread.
void work_on(Child& c, Broker& broker, Frontend& fe) {
  if (c.cancel.load()) {
    c.stop = "cancelled";
  } else {
    broker.post([&fe, &c] { fe.task_start(c.spec->id, visible(c.spec->title)); });
    run_child(c, broker, fe);
    broker.post([&fe, &c] { fe.task_end(c.spec->id); });
  }
  const std::string line = c.label + ": " + (c.stop == "end_turn" ? "done" : c.stop) + " in " +
                           std::to_string(static_cast<long>(c.seconds)) + " s";
  broker.post([&fe, line] { fe.notice(Frontend::Level::Info, visible(line)); });
  broker.finished();
}

// At most `parallel` at once. The calling thread serves what they ask of `fe` until all have finished.
void run_children(Children& children, int parallel, Frontend& fe, const std::atomic<bool>& cancel) {
  Broker broker;
  std::atomic<size_t> next{0};
  const size_t workers = std::min(children.size(), static_cast<size_t>(std::max(1, parallel)));
  for (const auto& c : children) fe.notice(Frontend::Level::Info, visible(c->label) + ": started");
  std::vector<std::thread> threads;
  for (size_t w = 0; w < workers; ++w)
    threads.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < children.size();) work_on(*children[i], broker, fe);
    });
  broker.serve(children.size(), [&] {
    if (cancel.load())
      for (auto& c : children) c->cancel.store(true);
  });
  for (auto& t : threads) t.join();
}

// --- What the orchestrator gets back

std::string status_of(const std::string& stop) {
  if (stop == "end_turn") return "done";
  if (stop == "max_turns") return "stopped at its turn limit";
  if (stop == "denied") return "stopped early, after an action was declined";
  return stop;
}

// Tokens of a serane child, or what another agent says it cost.
std::string spent(const Child& c) {
  if (c.agent) return c.cost.empty() ? "" : c.cost + ", ";
  return tokens(c.usage.input + c.usage.cache_read + c.usage.cache_write) + " in / " + tokens(c.usage.output) + " out, ";
}

// One child's part of the result. `budget` is what is left for all the reports.
std::string section(const Child& c, size_t& budget) {
  std::string out = "\n## " + c.spec->id + " — " + status_of(c.stop) + "\n" + c.spec->role + ", " + c.runs_on + ", " +
                    spent(c) + std::to_string(static_cast<long>(c.seconds)) + " s\n";
  if (!c.notes.empty()) out += "[serane] " + clip_text(c.notes, 2000) + "\n";
  std::string report = c.failure.empty() ? c.report : "error: " + c.failure + (c.report.empty() ? "" : "\n\n" + c.report);
  if (report.empty()) report = "(no report)";
  const size_t cap = std::min(kMaxReport, budget);
  if (report.size() > cap) report = clip_text(report, cap) + "\n[report cut off]";
  budget -= std::min(budget, report.size());
  return out + "\n" + report + "\n";
}

// --- The brief

// What the work is for, and what every task of it follows.
std::string background(const TaskRequest& request, const Role& role) {
  std::string out;
  if (!role.instructions.empty()) out += "\nInstructions for your role:\n" + role.instructions + "\n";
  if (!request.title.empty()) out += "\nThe work as a whole: " + request.title + "\n";
  if (!request.contract.empty()) out += "\nContract that every task follows:\n" + request.contract + "\n";
  return out;
}

std::string file_rule(const TaskSpec& task, bool external) {
  if (task.files.empty()) return "You may not change any files.\n";
  std::string out = external ? "Create or change only these (changes to anything else are thrown away):"
                             : "You may create or change only these (other writes are refused):";
  for (const std::string& f : task.shown) out += "\n- " + f;
  return out + "\n";
}

constexpr const char* kPrivateCopy =
    "You are in a private copy of the project, made for this task, so you can build and test here. Stay inside it: use "
    "paths relative to the current folder. Files git ignores, such as installed dependencies and .env, aren't in the "
    "copy. Leave your changes in the files: don't commit, push or open pull requests. Other tasks are being done at "
    "the same time in other copies, so you won't see their changes.\n\n";
constexpr const char* kSharedFolder =
    "Shell commands may only read: no builds, tests that write files, installs or redirects. Other tasks are running "
    "at the same time in other files, so files outside yours may change while you work.\n\n";

// Whether there are paths, and every one is among the task's files.
bool all_within(const std::vector<std::string>& paths, const std::vector<std::string>& files, const std::string& cwd) {
  const auto allowed = [&](const std::string& given) {
    const std::string path = canonical(given, cwd);
    return !path.empty() && std::any_of(files.begin(), files.end(), [&](const std::string& f) { return text_path_inside(path, f); });
  };
  return !paths.empty() && std::all_of(paths.begin(), paths.end(), allowed);
}

}  // namespace

std::string ToolPolicy::refuse(const std::string& name, const json::Value& input, const std::string& cwd) const {
  if (!tools.count(name))
    return "Not run: task " + task + " can't use " + name + ". Report what you need instead; the orchestrator decides.";
  if (name == "bash" && !is_read_only_command(input["command"].as_str()))
    return "Not run: in a task, shell commands may only read (no builds, installs, redirects or file changes). Say in your "
           "report what should be run; the orchestrator runs builds and tests after the group.";
  if (!is_file_write_tool(name)) return "";
  const std::vector<std::string> paths =
      name == "apply_patch" ? patch_paths(input) : std::vector<std::string>{input["path"].as_str()};
  if (all_within(paths, files, cwd)) return "";
  return "Not run: task " + task + " may only change the files it was given. If another file must change, say so in your "
         "report.";
}

json::Value task_tool_definition(const TeamConfig& team) {
  const std::string description = tool_description(team);
  Value task = task_schema();
  Object schema{
      {"type", "object"},
      {"properties",
       Value(Object{
           {"action", Value(Object{{"type", "string"}, {"enum", Value(Array{"run"})}, {"description", "run: start the group and wait for it"}})},
           {"title", string_property("What the group is for")},
           {"contract", string_property("Behavior, interfaces and rules every task must follow")},
           {"tasks", Value(Object{{"type", "array"},
                                  {"description", "1 to " + std::to_string(kMaxTasks) + " independent tasks"},
                                  {"items", std::move(task)}})},
       })},
      {"required", Value(Array{"action", "tasks"})},
  };
  return Value(Object{{"name", "task"}, {"description", description}, {"input_schema", Value(std::move(schema))}});
}

bool parse_task_request(const json::Value& input, const TeamConfig& team, const std::string& cwd, TaskRequest& out,
                        std::string& error) {
  out = {};
  const auto fail = [&](std::string why) {
    error = std::move(why);
    return false;
  };
  const std::string& action = input["action"].as_str();
  if (action != "run") {
    const bool later = action == "start" || action == "status" || action == "result" || action == "wait" || action == "cancel";
    return fail(later ? "\"" + action + "\" isn't available yet; use \"run\", which waits for the group"
                      : "\"action\" must be \"run\"");
  }
  if (!text_field(input, "title", out.title, 200, false, "", error) ||
      !text_field(input, "contract", out.contract, kMaxPrompt, false, "", error))
    return false;
  const Value& tasks = input["tasks"];
  if (!tasks.is_array() || tasks.size() == 0 || tasks.size() > kMaxTasks)
    return fail("\"tasks\" must be an array of 1 to " + std::to_string(kMaxTasks) + " tasks");
  const std::string root = canonical(cwd, cwd);
  for (const Value& task : tasks.items()) {
    TaskSpec spec;
    if (!parse_task(task, team, root, out.tasks, spec, error)) return false;
    out.tasks.push_back(std::move(spec));
  }
  return true;
}

std::string task_agent(const TaskSpec& task, const Role& role) { return task.agent.empty() ? role.agent : task.agent; }

std::string task_brief(const TaskRequest& request, const TaskSpec& task, const Role& role, bool external) {
  return "You are a " + role.name + " agent. An orchestrating agent gave you one task; it will review your work. "
         "Nobody else will read your messages, so don't ask questions: do the task, then reply with a short report.\n" +
         background(request, role) + "\nYour task (" + task.id + (task.title.empty() ? "" : ": " + task.title) + "):\n" +
         task.prompt + "\n\n" + file_rule(task, external) + (external ? kPrivateCopy : kSharedFolder) +
         "Your final message is your report. Say what you did, what you checked and how, and anything unfinished, "
         "uncertain or needed from outside your files. Keep it short.";
}

ToolResult run_task_group(const TaskRequest& request, const TeamConfig& team, const Config& orchestrator, Frontend& fe,
                          const std::atomic<bool>& cancel, Usage& used) {
  // Everything is checked before any child starts.
  Children children;
  for (const TaskSpec& t : request.tasks) {
    std::string error;
    auto child = make_child(request, t, team, orchestrator, error);
    if (!child) return {"Not run: task " + t.id + ": " + error, true, Value()};
    children.push_back(std::move(child));
  }
  run_children(children, team.max_parallel, fe, cancel);

  const auto done = std::ranges::count_if(children, [](const auto& c) { return c->stop == "end_turn"; });
  std::string out = "Task group" + (request.title.empty() ? "" : " \"" + request.title + "\"") + ": " +
                    std::to_string(done) + " of " + std::to_string(children.size()) + " finished.\n";
  size_t budget = kMaxReports;
  for (const auto& c : children) {
    used += c->usage;
    out += section(*c, budget);
  }
  if (cancel.load()) out += "\nThe user interrupted the group. Tasks that didn't finish may have changed some of their files.";
  return {out, done == 0, Value()};
}

}  // namespace ax
