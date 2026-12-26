#include "wakes.hpp"

#include <fcntl.h>
#include <fnmatch.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace ax {
using json::Array;
using json::Object;
using json::Value;

namespace {
constexpr size_t kMaxText = 200, kMaxNote = 1000, kMaxPathsShown = 20;
constexpr int64_t kMaxSeconds = 7 * 24 * 3600;

Value wake_schema() {
  struct Field { const char *name, *type, *about; };
  static constexpr Field kFields[] = {
      {"process", "integer", "A background process number: wake when it ends, or when it prints `output`"},
      {"output", "string", "With process: wake when it prints this exact text"},
      {"files", "string", "Wake when files matching this glob change, such as src/*.py (* also matches /). Only changes made while "
                          "you are not working count"},
      {"after_s", "integer", "Wake once, this many seconds from now"},
      {"every_s", "integer", "Wake every this many seconds (at least 60)"},
      {"note", "string", "What to do when woken; it is shown to you then"},
      {"list", "boolean", "List the current rules instead"},
      {"cancel", "integer", "Cancel the rule with this number instead"},
  };
  Object properties;
  for (const Field& f : kFields)
    properties.emplace_back(f.name, Value(Object{{"type", f.type}, {"description", f.about}}));
  return Value(Object{{"type", "object"}, {"properties", Value(std::move(properties))}, {"required", Value(Array{})}});
}

int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A whole number in [low, high] at key, or -1 if absent; a message in `problem` if it is there but wrong.
int64_t whole(const Value& in, const char* key, int64_t low, int64_t high, std::string& problem) {
  const Value* v = in.find(key);
  if (!v || v->is_null()) return -1;
  const double n = v->as_num(NAN);
  if (!v->is_number() || n != std::floor(n) || n < static_cast<double>(low) || n > static_cast<double>(high)) {
    problem = std::string("'") + key + "' must be a whole number from " + std::to_string(low) + " to " + std::to_string(high);
    return -1;
  }
  return static_cast<int64_t>(n);
}

std::string seconds(int64_t ms) {
  const int64_t s = std::max<int64_t>(0, (ms + 999) / 1000);
  if (s < 120) return std::to_string(s) + " s";
  if (s < 7200) return std::to_string(s / 60) + " min";
  return std::to_string(s / 3600) + " h";
}
// The line that tells the model why it was woken.
std::string report(int rule, const std::string& what, const std::string& note) {
  return "- rule " + std::to_string(rule) + ": " + what + (note.empty() ? "" : ". Your note: " + note);
}
}  // namespace

WakeHub::WakeHub(Clock clock) : clock_(clock ? std::move(clock) : Clock(steady_ms)) {
  if (::pipe(pipe_) == 0)
    for (int fd : pipe_) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
  if (const char* v = std::getenv("SERANE_WAKE_MIN_EVERY_S"))  // tests only
    min_every_s_ = std::max(1, std::atoi(v));
}

WakeHub::~WakeHub() {
  for (int fd : pipe_)
    if (fd >= 0) ::close(fd);
}

Value WakeHub::tool_definition() {
  return Value(Object{
      {"name", "wake"},
      {"description",
       "Be woken later, while the user hasn't written anything new: when a background process ends or prints "
       "some text, when files change, after some time, or repeatedly. Then a turn starts by itself with a note "
       "saying what happened and your note. Use it instead of waiting, for example after starting a long build "
       "with bash. Give exactly one of process, files, after_s or every_s. The user can see and cancel the rules."},
      {"eager_input_streaming", true},
      {"input_schema", wake_schema()},
  });
}

ToolResult WakeHub::handle(const Value& in, bool files, const std::string& why_no_files) {
  if (in["list"].as_bool()) {
    std::string out;
    for (const std::string& line : list()) out += "\n" + line;
    return {out.empty() ? "No wake rules." : "Wake rules:" + out, false};
  }
  std::string problem;
  const int64_t cancelled = whole(in, "cancel", 1, 1 << 30, problem);
  if (!problem.empty()) return {problem, true};
  if (cancelled > 0) return cancel(static_cast<int>(cancelled));

  const int64_t process = whole(in, "process", 1, 1 << 30, problem);
  const int64_t after = whole(in, "after_s", 1, kMaxSeconds, problem);
  const int64_t every = whole(in, "every_s", min_every_s_, kMaxSeconds, problem);
  if (!problem.empty()) return {problem, true};
  const std::string output = in["output"].as_str(), glob = in["files"].as_str(), note = in["note"].as_str();
  if ((process > 0) + !glob.empty() + (after > 0) + (every > 0) != 1)
    return {"Give exactly one of process, files, after_s or every_s.", true};
  if (!output.empty() && process <= 0) return {"'output' goes with 'process'.", true};
  if (output.size() > kMaxText || glob.size() > kMaxText) return {"'output' and 'files' are limited to 200 characters.", true};
  if (note.size() > kMaxNote) return {"'note' is limited to 1000 characters.", true};
  if (!glob.empty() && !files) return {"File wakes aren't available here: " + why_no_files, true};

  if (process > 0) return add({OnProcess{static_cast<int>(process), output, ""}, note});
  if (!glob.empty()) return add({OnFiles{glob}, note});
  const int64_t wait = (after > 0 ? after : every) * 1000;
  return add({OnTime{now() + wait, after > 0 ? 0 : wait}, note});
}

ToolResult WakeHub::cancel(int id) {
  std::lock_guard<std::mutex> g(mu_);
  if (!rules_.erase(id)) return {"There is no wake rule " + std::to_string(id) + ".", true};
  return {"Wake rule " + std::to_string(id) + " cancelled.", false};
}

ToolResult WakeHub::add(Rule rule) {
  std::lock_guard<std::mutex> g(mu_);
  if (rules_.size() >= static_cast<size_t>(kMaxRules))
    return {"There are already " + std::to_string(kMaxRules) + " wake rules; cancel one first.", true};
  const int id = next_id_++;
  const std::string text = "Wake rule " + std::to_string(id) + ": " + describe(rule) + ".";
  rules_.emplace(id, std::move(rule));
  signal();  // the idle prompt's timeout may change
  return {text, false};
}

std::string WakeHub::describe(const Rule& r) const {
  if (const auto* p = std::get_if<OnProcess>(&r.when)) {
    const std::string process = "when process " + std::to_string(p->process);
    return p->text.empty() ? process + " ends" : process + " prints \"" + visible(p->text) + "\"";
  }
  if (const auto* f = std::get_if<OnFiles>(&r.when)) return "when files matching " + visible(f->glob) + " change";
  const OnTime& t = std::get<OnTime>(r.when);
  const std::string left = seconds(t.due - now());
  return t.period ? "every " + seconds(t.period) + ", next in " + left : "in " + left;
}

void WakeHub::signal() {
  if (pipe_[1] < 0) return;
  const ssize_t n = ::write(pipe_[1], "x", 1);  // a full pipe means it is signalled already
  (void)n;
}

void WakeHub::fire(std::string line) {
  fired_.push_back(std::move(line));
  signal();
}

void WakeHub::process_output(int id, std::string_view chunk) {
  std::lock_guard<std::mutex> g(mu_);
  std::erase_if(rules_, [&](auto& entry) {
    auto& [number, rule] = entry;
    auto* on = std::get_if<OnProcess>(&rule.when);
    if (!on || on->text.empty() || on->process != id) return false;
    const std::string seen = on->tail + std::string(chunk);
    if (seen.find(on->text) == std::string::npos) {
      on->tail = seen.substr(seen.size() - std::min(seen.size(), on->text.size() - 1));
      return false;
    }
    fire(report(number, "process " + std::to_string(id) + " printed \"" + on->text + "\"", rule.note));
    return true;
  });
}

void WakeHub::process_exited(int id, int code, const std::string& command) {
  std::lock_guard<std::mutex> g(mu_);
  std::erase_if(rules_, [&](const auto& entry) {
    const auto& [number, rule] = entry;
    const auto* on = std::get_if<OnProcess>(&rule.when);
    if (!on || on->process != id) return false;
    std::string what = "process " + std::to_string(id) + " (`" + command + "`) ended, exit " + std::to_string(code);
    if (!on->text.empty()) what += ", without printing \"" + on->text + "\"";
    std::string line = report(number, what, rule.note);
    if (idle_) fire(std::move(line));
    else held_.push_back({id, std::move(line)});
    return true;
  });
}

void WakeHub::path_touched(const std::string& rel) {
  std::lock_guard<std::mutex> g(mu_);
  if (!idle_) return;  // what happens during a turn is the turn's own doing, and reported in it
  bool matched = false;
  for (const auto& [id, rule] : rules_)
    if (const auto* on = std::get_if<OnFiles>(&rule.when); on && fnmatch(on->glob.c_str(), rel.c_str(), 0) == 0) {
      changes_.rules.insert(id);
      matched = true;
    }
  if (!matched) return;
  changes_.paths.insert(rel);
  changes_.due = now() + kQuietMs;
  signal();  // the timeout changes
}

void WakeHub::set_idle(bool idle, const std::function<bool(int)>& told) {
  std::lock_guard<std::mutex> g(mu_);
  idle_ = idle;
  if (!idle) {  // the user's message or a woken turn takes over: changes so far are its to look at
    changes_ = {};
    return;
  }
  for (HeldExit& exit : held_) {
    if (told && told(exit.process))
      notices_ += (notices_.empty() ? "" : "\n") + std::string("Wake ") + exit.line.substr(2) +
                  " during your turn, and you were told then, so it won't wake you.";
    else
      fire(std::move(exit.line));
  }
  held_.clear();
}

void WakeHub::fire_timers(int64_t time) {
  std::erase_if(rules_, [&](auto& entry) {
    auto& [id, rule] = entry;
    auto* on = std::get_if<OnTime>(&rule.when);
    if (!on || on->due > time) return false;
    fire(report(id, on->period ? "every " + seconds(on->period) : "the time came", rule.note));
    if (!on->period) return true;
    while (on->due <= time) on->due += on->period;  // a missed beat isn't made up
    return false;
  });
}

void WakeHub::fire_changes(int64_t time) {
  if (changes_.due < 0 || changes_.due > time) return;
  std::string paths;
  size_t shown = 0;
  for (const std::string& path : changes_.paths) {
    if (shown++ == kMaxPathsShown) break;
    paths += (paths.empty() ? "" : ", ") + path;
  }
  if (changes_.paths.size() > kMaxPathsShown) paths += ", and " + std::to_string(changes_.paths.size() - kMaxPathsShown) + " more";
  for (const int id : changes_.rules)
    if (const auto found = rules_.find(id); found != rules_.end()) {
      const Rule& rule = found->second;
      fire(report(id, "files matching " + std::get<OnFiles>(rule.when).glob + " changed: " + paths, rule.note));
      rules_.erase(found);
    }
  changes_ = {};
}

long WakeHub::timeout_ms() {
  std::lock_guard<std::mutex> g(mu_);
  const int64_t time = now();
  fire_timers(time);
  fire_changes(time);
  if (!fired_.empty()) return 0;
  int64_t next = changes_.due;
  for (const auto& [id, rule] : rules_)
    if (const auto* on = std::get_if<OnTime>(&rule.when); on && (next < 0 || on->due < next)) next = on->due;
  return next < 0 ? -1 : static_cast<long>(std::max<int64_t>(0, next - time));
}

bool WakeHub::has_fired() {
  std::lock_guard<std::mutex> g(mu_);
  return !fired_.empty();
}

std::string WakeHub::take_fired() {
  char buf[64];
  while (pipe_[0] >= 0 && ::read(pipe_[0], buf, sizeof buf) > 0) {}
  std::lock_guard<std::mutex> g(mu_);
  std::string out;
  for (const std::string& line : fired_) out += (out.empty() ? "" : "\n") + line;
  fired_.clear();
  return out;
}

std::string WakeHub::take_notices() {
  std::lock_guard<std::mutex> g(mu_);
  return std::exchange(notices_, {});
}

bool WakeHub::may_wake() { return chain_ < max_chain_; }

bool WakeHub::just_paused() {
  if (may_wake() || paused_told_) return false;
  return paused_told_ = true;
}

std::vector<std::string> WakeHub::list() {
  std::lock_guard<std::mutex> g(mu_);
  std::vector<std::string> out;
  for (const auto& [id, r] : rules_)
    out.push_back(std::to_string(id) + ": " + describe(r) + (r.note.empty() ? "" : " (" + visible(r.note) + ")"));
  return out;
}

size_t WakeHub::cancel_all() {
  std::lock_guard<std::mutex> g(mu_);
  const size_t n = rules_.size();
  rules_.clear();
  fired_.clear();
  held_.clear();
  changes_ = {};
  return n;
}

bool WakeHub::has_file_rules() {
  std::lock_guard<std::mutex> g(mu_);
  return std::any_of(rules_.begin(), rules_.end(), [](const auto& entry) { return std::holds_alternative<OnFiles>(entry.second.when); });
}

bool WakeHub::empty() {
  std::lock_guard<std::mutex> g(mu_);
  return rules_.empty();
}

}  // namespace ax
