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

#include "acp.hpp"
#include "agent.hpp"
#include "agent_task.hpp"
#include "shell_policy.hpp"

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

bool inside(const std::string& path, const std::string& dir) {
  return path == dir || (path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && path[dir.size()] == '/');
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

// Work for the thread that runs the group: everything a child needs from the frontend.
class Broker {
 public:
  void post(std::function<void()> job) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      jobs_.push_back(std::move(job));
    }
    cv_.notify_all();
  }
  void finished() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++finished_;
    }
    cv_.notify_all();
  }
  // Runs jobs until `total` children have finished. `tick` runs at least every 100 ms.
  void serve(size_t total, const std::function<void()>& tick) {
    for (;;) {
      std::deque<std::function<void()>> jobs;
      bool done = false;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, std::chrono::milliseconds(100), [&] { return !jobs_.empty() || finished_ >= total; });
        jobs.swap(jobs_);
        done = finished_ >= total;
      }
      for (auto& job : jobs) job();
      tick();
      if (done && jobs.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        if (jobs_.empty()) return;
      }
    }
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> jobs_;
  size_t finished_ = 0;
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
  Config cfg;  // of a pikachu child agent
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
      c.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      return;
    }
    Agent agent(c.cfg, &fe, nullptr, &c.cancel);
    c.stop = agent.run_turn(c.brief);
    c.report = agent.last_reply();
    c.usage = agent.totals();
    agent.clear();  // stops anything it left running
  } catch (const std::exception& e) {
    c.stop = "error";
    c.failure = e.what();
  } catch (...) {
    c.stop = "error";
    c.failure = "unknown error";
  }
  c.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

std::string ToolPolicy::refuse(const std::string& name, const json::Value& input, const std::string& cwd) const {
  if (!tools.count(name))
    return "Not run: task " + task + " can't use " + name + ". Report what you need instead; the orchestrator decides.";
  if (name == "bash" && !is_read_only_command(input["command"].as_str()))
    return "Not run: in a task, shell commands may only read (no builds, installs, redirects or file changes). Say in your "
           "report what should be run; the orchestrator runs builds and tests after the group.";
  if (is_file_write_tool(name)) {
    std::vector<std::string> paths = name == "apply_patch" ? patch_paths(input) : std::vector<std::string>{input["path"].as_str()};
    auto allowed = [&](const std::string& given) {
      const std::string path = canonical(given, cwd);
      return !path.empty() && std::any_of(files.begin(), files.end(), [&](const std::string& f) { return inside(path, f); });
    };
    if (!paths.empty() && std::all_of(paths.begin(), paths.end(), allowed)) return "";
    return "Not run: task " + task + " may only change the files it was given. If another file must change, say so in your "
           "report.";
  }
  return "";
}

json::Value task_tool_definition(const TeamConfig& team) {
  std::string roles;
  for (const Role& r : team.roles) {
    if (r.name == "orchestrator") continue;
    std::string tools;
    for (const std::string& t : r.tools) tools += (tools.empty() ? "" : ", ") + t;
    roles += "\n- " + r.name + ": " + r.description + " Runs on: " + role_runs_on(r) + "." +
             (r.agent.empty() ? " Tools: " + (tools.empty() ? "none" : tools) + "."
                              : r.edits ? " Another agent; may change files." : " Another agent; read-only.");
  }
  std::string agents, providers;
  for (const std::string& id : ready_agents()) agents += (agents.empty() ? "" : ", ") + id;
  for (const Provider* p : ready_providers()) providers += (providers.empty() ? "" : ", ") + p->id;
  const std::string description =
      "Delegate work to child agents that run in parallel, each with a fresh context (they don't see this conversation), "
      "in a role the user configured. You are the orchestrator: split the work into independent tasks, give each a "
      "complete brief, and give shared interfaces and rules in `contract`. A task that may change files must list them "
      "in `files`; tasks in one group can't share files, and a child can't write anything else. Children's shell commands "
      "may only read, so run builds and tests yourself afterwards. This call waits until every task has finished and "
      "returns each child's report. Reports are the children's own claims: review the changes and check them before "
      "you rely on them or report to the user. Use it for work that splits cleanly; do small or tightly coupled changes "
      "yourself. A role that runs on another agent works in a private copy of the project, where it can also build and "
      "test; only changes to its `files` are brought back.\n\nRoles:" + roles;
  Object task_props{
      {"id", Value(Object{{"type", "string"}, {"description", "Short unique id, such as engine or ui (a-z, 0-9, - and _)"}})},
      {"title", Value(Object{{"type", "string"}, {"description", "One line: what this task does"}})},
      {"role", Value(Object{{"type", "string"}, {"description", "A role from the list above"}})},
      {"prompt", Value(Object{{"type", "string"}, {"description", "The full brief: goal, context, constraints, how to check it"}})},
      {"files", Value(Object{{"type", "array"}, {"items", Value(Object{{"type", "string"}})},
                             {"description", "Files or folders this task may create or change, relative to the working directory"}})},
      {"provider", Value(Object{{"type", "string"}, {"description", "Only if the user asked: another provider" + (providers.empty() ? "" : " (ready: " + providers + ")")}})},
      {"agent", Value(Object{{"type", "string"}, {"description", "Only if the user asked: have another agent do the task" + (agents.empty() ? "" : " (installed: " + agents + ")")}})},
      {"model", Value(Object{{"type", "string"}, {"description", "Only if the user asked: another model"}})},
      {"effort", Value(Object{{"type", "string"}, {"description", "Only if the user asked: another effort level"}})},
  };
  Object schema{
      {"type", "object"},
      {"properties",
       Value(Object{
           {"action", Value(Object{{"type", "string"}, {"enum", Value(Array{"run"})}, {"description", "run: start the group and wait for it"}})},
           {"title", Value(Object{{"type", "string"}, {"description", "What the group is for"}})},
           {"contract", Value(Object{{"type", "string"}, {"description", "Behavior, interfaces and rules every task must follow"}})},
           {"tasks", Value(Object{{"type", "array"},
                                  {"description", "1 to " + std::to_string(kMaxTasks) + " independent tasks"},
                                  {"items", Value(Object{{"type", "object"},
                                                         {"properties", Value(std::move(task_props))},
                                                         {"required", Value(Array{"id", "role", "prompt"})}})}})},
       })},
      {"required", Value(Array{"action", "tasks"})},
  };
  return Value(Object{{"name", "task"}, {"description", description}, {"input_schema", Value(std::move(schema))}});
}

bool parse_task_request(const json::Value& input, const TeamConfig& team, const std::string& cwd, TaskRequest& out,
                        std::string& error) {
  out = {};
  const std::string& action = input["action"].as_str();
  if (action != "run") {
    error = action == "start" || action == "status" || action == "result" || action == "wait" || action == "cancel"
                ? "\"" + action + "\" isn't available yet; use \"run\", which waits for the group"
                : "\"action\" must be \"run\"";
    return false;
  }
  if (!text_field(input, "title", out.title, 200, false, "", error) ||
      !text_field(input, "contract", out.contract, kMaxPrompt, false, "", error))
    return false;
  const Value& tasks = input["tasks"];
  if (!tasks.is_array() || tasks.size() == 0 || tasks.size() > kMaxTasks) {
    error = "\"tasks\" must be an array of 1 to " + std::to_string(kMaxTasks) + " tasks";
    return false;
  }
  const std::string root = canonical(cwd, cwd);
  for (const Value& t : tasks.items()) {
    TaskSpec spec;
    if (!t.is_object()) { error = "each task must be an object"; return false; }
    if (!text_field(t, "id", spec.id, 32, true, "a task: ", error)) return false;
    if (!valid_id(spec.id)) { error = "task id \"" + visible(spec.id) + "\" may only have letters, digits, - and _"; return false; }
    const std::string where = "task " + spec.id + ": ";
    for (const TaskSpec& other : out.tasks)
      if (other.id == spec.id) { error = "two tasks are called " + spec.id; return false; }
    if (!text_field(t, "title", spec.title, 200, false, where, error) || !text_field(t, "role", spec.role, 32, true, where, error) ||
        !text_field(t, "prompt", spec.prompt, kMaxPrompt, true, where, error) ||
        !text_field(t, "provider", spec.provider, 64, false, where, error) ||
        !text_field(t, "agent", spec.agent, 64, false, where, error) ||
        !text_field(t, "model", spec.model, 128, false, where, error) || !text_field(t, "effort", spec.effort, 16, false, where, error))
      return false;
    const Role* role = team.find(spec.role);
    if (spec.role == "orchestrator") { error = where + "the orchestrator role is yours; give the task another role"; return false; }
    if (!role) {
      std::string names;
      for (const Role& r : team.roles)
        if (r.name != "orchestrator") names += (names.empty() ? "" : ", ") + r.name;
      error = where + "there is no role " + visible(spec.role) + " (roles: " + names + ")";
      return false;
    }
    if (!spec.agent.empty() && !spec.provider.empty()) {
      error = where + "give it an agent or a provider, not both";
      return false;
    }
    if (!spec.provider.empty() && !role->agent.empty()) {
      error = where + "the " + role->name + " role runs on another agent, so it can't take a provider; use another role";
      return false;
    }
    if (const Value* files = t.find("files")) {
      if (!files->is_array()) { error = where + "\"files\" must be an array of paths"; return false; }
      if (files->size() && !writes(*role)) {
        error = where + "the " + role->name + " role can't change files, so it can't be given any";
        return false;
      }
      for (const Value& f : files->items()) {
        if (!f.is_string() || f.as_str().empty() || f.as_str().find('\0') != std::string::npos) {
          error = where + "each entry of \"files\" must be a path";
          return false;
        }
        const std::string path = canonical(f.as_str(), root);
        if (path.empty() || path == root || !inside(path, root)) {
          error = where + visible(f.as_str()) + " isn't inside the working directory";
          return false;
        }
        spec.files.push_back(path);
        spec.shown.push_back(f.as_str());
      }
    }
    for (const TaskSpec& other : out.tasks)
      for (size_t i = 0; i < other.files.size(); ++i)
        for (size_t j = 0; j < spec.files.size(); ++j)
          if (inside(other.files[i], spec.files[j]) || inside(spec.files[j], other.files[i])) {
            error = "tasks " + other.id + " and " + spec.id + " would both change " + visible(other.shown[i]) +
                    (other.files[i] == spec.files[j] ? "" : " / " + visible(spec.shown[j])) +
                    "; give each file to one task";
            return false;
          }
    out.tasks.push_back(std::move(spec));
  }
  return true;
}

std::string task_agent(const TaskSpec& task, const Role& role) {
  return !task.agent.empty() ? task.agent : role.agent;
}

std::string task_brief(const TaskRequest& request, const TaskSpec& task, const Role& role, bool external) {
  std::string b = "You are a " + role.name + " agent. An orchestrating agent gave you one task; it will review your work. "
                  "Nobody else will read your messages, so don't ask questions: do the task, then reply with a short report.\n";
  if (!role.instructions.empty()) b += "\nInstructions for your role:\n" + role.instructions + "\n";
  if (!request.title.empty()) b += "\nThe work as a whole: " + request.title + "\n";
  if (!request.contract.empty()) b += "\nContract that every task follows:\n" + request.contract + "\n";
  b += "\nYour task (" + task.id + (task.title.empty() ? "" : ": " + task.title) + "):\n" + task.prompt + "\n\n";
  if (task.files.empty()) {
    b += "You may not change any files.\n";
  } else {
    b += external ? "Create or change only these (changes to anything else are thrown away):"
                  : "You may create or change only these (other writes are refused):";
    for (const std::string& f : task.shown) b += "\n- " + f;
    b += "\n";
  }
  if (external)
    b += "You are in a private copy of the project, made for this task, so you can build and test here. Stay inside it: use "
         "paths relative to the current folder. Files git ignores, such as installed dependencies and .env, aren't in the "
         "copy. Leave your changes in the files: don't commit, push or open pull requests. Other tasks are being done at "
         "the same time in other copies, so you won't see their changes.\n\n";
  else
    b += "Shell commands may only read: no builds, tests that write files, installs or redirects. Other tasks are running "
         "at the same time in other files, so files outside yours may change while you work.\n\n";
  b +=
       "Your final message is your report. Say what you did, what you checked and how, and anything unfinished, uncertain "
       "or needed from outside your files. Keep it short.";
  return b;
}

ToolResult run_task_group(const TaskRequest& request, const TeamConfig& team, const Config& orchestrator, Frontend& fe,
                          const std::atomic<bool>& cancel, Usage& used) {
  // Everything is checked before any child starts.
  std::vector<std::unique_ptr<Child>> children;
  for (const TaskSpec& t : request.tasks) {
    auto c = std::make_unique<Child>();
    c->spec = &t;
    const Role& role = *team.find(t.role);
    std::string error;
    if (const std::string agent = task_agent(t, role); !agent.empty()) {
      AgentTask a;
      if (!child_agent(agent, a.agent, error)) return {"Not run: task " + t.id + ": " + error, true, Value()};
      const bool own = agent == role.agent;  // the role's model is for its own agent
      a.model = !t.model.empty() ? t.model : own ? role.model : "";
      a.effort = !t.effort.empty() ? t.effort : own ? role.effort : "";
      a.brief = task_brief(request, t, role, true);
      a.cwd = canonical(orchestrator.cwd, orchestrator.cwd);
      a.files = t.files;
      a.approvals = orchestrator.approvals;
      c->runs_on = a.agent.label + (a.model.empty() ? "" : " " + a.model);
      c->label = "task " + t.id + " (" + role.name + ", " + c->runs_on + ")";
      a.hooks = orchestrator.hooks;
      a.role = t.role;
      c->agent = std::move(a);
      children.push_back(std::move(c));
      continue;
    }
    if (!child_config(orchestrator, role, t.provider, t.model, t.effort, c->cfg, error))
      return {"Not run: task " + t.id + ": " + error, true, Value()};
    c->runs_on = c->cfg.provider + "/" + c->cfg.model;
    auto policy = std::make_shared<ToolPolicy>();
    policy->task = t.id;
    for (const std::string& tool : role.tools)
      if (!t.files.empty() || !is_file_write_tool(tool)) policy->tools.insert(tool);
    policy->files = t.files;
    c->cfg.policy = policy;
    c->brief = task_brief(request, t, role);
    c->label = "task " + t.id + " (" + role.name + ", " + c->runs_on + ")";
    children.push_back(std::move(c));
  }

  Broker broker;
  std::atomic<size_t> next{0};
  const size_t workers = std::min(children.size(), static_cast<size_t>(std::max(1, team.max_parallel)));
  for (const auto& c : children) fe.notice(Frontend::Level::Info, visible(c->label) + ": started");
  std::vector<std::thread> threads;
  for (size_t w = 0; w < workers; ++w)
    threads.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < children.size();) {
        Child& c = *children[i];
        if (!c.cancel.load()) {
          broker.post([&fe, &c] { fe.task_start(c.spec->id, visible(c.spec->title)); });
          run_child(c, broker, fe);
          broker.post([&fe, &c] { fe.task_end(c.spec->id); });
        } else {
          c.stop = "cancelled";
        }
        const std::string line = c.label + ": " + (c.stop == "end_turn" ? "done" : c.stop) + " in " +
                                 std::to_string(static_cast<long>(c.seconds)) + " s";
        broker.post([&fe, line] { fe.notice(Frontend::Level::Info, visible(line)); });
        broker.finished();
      }
    });
  broker.serve(children.size(), [&] {
    if (cancel.load())
      for (auto& c : children) c->cancel.store(true);
  });
  for (auto& t : threads) t.join();

  size_t done = 0;
  for (const auto& c : children) done += c->stop == "end_turn";
  std::string out = "Task group" + (request.title.empty() ? "" : " \"" + request.title + "\"") + ": " +
                    std::to_string(done) + " of " + std::to_string(children.size()) + " finished.\n";
  size_t budget = kMaxReports;
  for (const auto& c : children) {
    used += c->usage;
    const std::string status = c->stop == "end_turn" ? "done" : c->stop == "max_turns" ? "stopped at its turn limit"
                               : c->stop == "denied" ? "stopped early, after an action was declined" : c->stop;
    const std::string used_up = !c->agent ? tokens(c->usage.input + c->usage.cache_read + c->usage.cache_write) + " in / " +
                                                tokens(c->usage.output) + " out, "
                                : c->cost.empty() ? "" : c->cost + ", ";
    out += "\n## " + c->spec->id + " — " + status + "\n" + c->spec->role + ", " + c->runs_on + ", " + used_up +
           std::to_string(static_cast<long>(c->seconds)) + " s\n";
    if (!c->notes.empty()) out += "[pikachu] " + clip_text(c->notes, 2000) + "\n";
    std::string report = c->failure.empty() ? c->report : "error: " + c->failure + (c->report.empty() ? "" : "\n\n" + c->report);
    if (report.empty()) report = "(no report)";
    const size_t cap = std::min(kMaxReport, budget);
    if (report.size() > cap) report = clip_text(report, cap) + "\n[report cut off]";
    budget -= std::min(budget, report.size());
    out += "\n" + report + "\n";
  }
  if (cancel.load()) out += "\nThe user interrupted the group. Tasks that didn't finish may have changed some of their files.";
  return {out, done == 0, Value()};
}

}  // namespace ax
