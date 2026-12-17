#include "wakes.hpp"

#include <fcntl.h>
#include <fnmatch.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace ax {
using json::Array;
using json::Object;
using json::Value;

namespace {
constexpr size_t kMaxText = 200, kMaxNote = 1000, kMaxPathsShown = 20;
constexpr int64_t kMaxSeconds = 7 * 24 * 3600;

Value prop(const char* type, const char* desc) { return Value(Object{{"type", type}, {"description", desc}}); }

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
}  // namespace

WakeHub::WakeHub(Clock clock) : clock_(clock ? std::move(clock) : Clock(steady_ms)) {
  if (::pipe(pipe_) == 0)
    for (int fd : pipe_) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
  if (const char* v = std::getenv("PIKACHU_WAKE_MIN_EVERY_S"))  // tests only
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
      {"input_schema",
       Value(Object{{"type", "object"},
                    {"properties",
                     Value(Object{
                         {"process", prop("integer", "A background process number: wake when it ends, or when it "
                                                      "prints `output`")},
                         {"output", prop("string", "With process: wake when it prints this exact text")},
                         {"files", prop("string", "Wake when files matching this glob change, such as src/*.py (* also "
                                                  "matches /). Only changes made while you are not working count")},
                         {"after_s", prop("integer", "Wake once, this many seconds from now")},
                         {"every_s", prop("integer", "Wake every this many seconds (at least 60)")},
                         {"note", prop("string", "What to do when woken; it is shown to you then")},
                         {"list", prop("boolean", "List the current rules instead")},
                         {"cancel", prop("integer", "Cancel the rule with this number instead")}})},
                    {"required", Value(Array{})}})},
  });
}

ToolResult WakeHub::handle(const Value& in, bool files, const std::string& why_no_files) {
  std::string problem;
  if (in["list"].as_bool()) {
    const auto lines = list();
    std::string out = lines.empty() ? "No wake rules." : "Wake rules:";
    for (const auto& l : lines) out += "\n" + l;
    return {out, false};
  }
  if (const int64_t id = whole(in, "cancel", 1, 1 << 30, problem); id > 0 || !problem.empty()) {
    if (!problem.empty()) return {problem, true};
    std::lock_guard<std::mutex> g(mu_);
    if (!rules_.erase(static_cast<int>(id))) return {"There is no wake rule " + std::to_string(id) + ".", true};
    return {"Wake rule " + std::to_string(id) + " cancelled.", false};
  }

  Rule r;
  const int64_t process = whole(in, "process", 1, 1 << 30, problem);
  const int64_t after = whole(in, "after_s", 1, kMaxSeconds, problem);
  const int64_t every = whole(in, "every_s", min_every_s_, kMaxSeconds, problem);
  if (!problem.empty()) return {problem, true};
  const std::string output = in["output"].as_str(), glob = in["files"].as_str();
  r.note = in["note"].as_str();
  const int triggers = (process > 0) + !glob.empty() + (after > 0) + (every > 0);
  if (triggers != 1) return {"Give exactly one of process, files, after_s or every_s.", true};
  if (!output.empty() && process <= 0) return {"'output' goes with 'process'.", true};
  if (output.size() > kMaxText || glob.size() > kMaxText) return {"'output' and 'files' are limited to 200 characters.", true};
  if (r.note.size() > kMaxNote) return {"'note' is limited to 1000 characters.", true};
  if (!glob.empty() && !files) return {"File wakes aren't available here: " + why_no_files, true};

  if (process > 0) {
    r.kind = output.empty() ? Kind::Exit : Kind::Output;
    r.process = static_cast<int>(process);
    r.text = output;
  } else if (!glob.empty()) {
    r.kind = Kind::Files;
    r.text = glob;
  } else if (after > 0) {
    r.kind = Kind::After;
    r.due = now() + after * 1000;
  } else {
    r.kind = Kind::Every;
    r.period = every * 1000;
    r.due = now() + r.period;
  }
  std::lock_guard<std::mutex> g(mu_);
  if (rules_.size() >= static_cast<size_t>(kMaxRules))
    return {"There are already " + std::to_string(kMaxRules) + " wake rules; cancel one first.", true};
  r.id = next_id_++;
  const std::string text = "Wake rule " + std::to_string(r.id) + ": " + describe(r) + ".";
  rules_[r.id] = std::move(r);
  signal();  // the idle prompt's timeout may change
  return {text, false};
}

std::string WakeHub::describe(const Rule& r) const {
  const std::string p = "process " + std::to_string(r.process);
  switch (r.kind) {
    case Kind::Exit: return "when " + p + " ends";
    case Kind::Output: return "when " + p + " prints \"" + visible(r.text) + "\"";
    case Kind::Files: return "when files matching " + visible(r.text) + " change";
    case Kind::After: return "in " + seconds(r.due - now());
    case Kind::Every: return "every " + seconds(r.period) + ", next in " + seconds(r.due - now());
  }
  return "";
}

void WakeHub::signal() {
  if (pipe_[1] < 0) return;
  const ssize_t n = ::write(pipe_[1], "x", 1);  // a full pipe means it is signalled already
  (void)n;
}

void WakeHub::fire(const std::string& line, const Rule& r) {
  fired_.push_back("- " + line + (r.note.empty() ? "" : ". Your note: " + r.note));
  signal();
}

void WakeHub::process_output(int id, std::string_view chunk) {
  std::lock_guard<std::mutex> g(mu_);
  for (auto it = rules_.begin(); it != rules_.end();) {
    Rule& r = it->second;
    if (r.kind != Kind::Output || r.process != id) {
      ++it;
      continue;
    }
    std::string hay = r.tail;
    hay.append(chunk);
    if (hay.find(r.text) != std::string::npos) {
      fire("rule " + std::to_string(r.id) + ": process " + std::to_string(id) + " printed \"" + r.text + "\"", r);
      it = rules_.erase(it);
      continue;
    }
    r.tail = hay.substr(hay.size() - std::min(hay.size(), r.text.size() - 1));
    ++it;
  }
}

void WakeHub::process_exited(int id, int code, const std::string& command) {
  std::lock_guard<std::mutex> g(mu_);
  for (auto it = rules_.begin(); it != rules_.end();) {
    const Rule& r = it->second;
    if ((r.kind != Kind::Exit && r.kind != Kind::Output) || r.process != id) {
      ++it;
      continue;
    }
    std::string line = "rule " + std::to_string(r.id) + ": process " + std::to_string(id) + " (`" + command +
                       "`) ended, exit " + std::to_string(code);
    if (r.kind == Kind::Output) line += ", without printing \"" + r.text + "\"";
    line += r.note.empty() ? "" : ". Your note: " + r.note;
    if (idle_) {
      fired_.push_back("- " + line);
      signal();
    } else {
      fired_while_busy_.push_back({id, "- " + line});
    }
    it = rules_.erase(it);
  }
}

void WakeHub::path_touched(const std::string& rel) {
  std::lock_guard<std::mutex> g(mu_);
  if (!idle_) return;  // what happens during a turn is the turn's own doing, and reported in it
  bool matched = false;
  for (const auto& [id, r] : rules_)
    if (r.kind == Kind::Files && fnmatch(r.text.c_str(), rel.c_str(), 0) == 0) {
      touched_rules_.insert(id);
      matched = true;
    }
  if (!matched) return;
  touched_.insert(rel);
  quiet_due_ = now() + kQuietMs;
  signal();  // the timeout changes
}

void WakeHub::set_idle(bool idle, const std::function<bool(int)>& told) {
  std::lock_guard<std::mutex> g(mu_);
  idle_ = idle;
  if (!idle) {  // the user's message or a woken turn takes over: changes so far are its to look at
    touched_.clear();
    touched_rules_.clear();
    quiet_due_ = -1;
    return;
  }
  for (auto& [id, line] : fired_while_busy_) {
    if (told && told(id)) {
      notices_ += (notices_.empty() ? "" : "\n") + std::string("Wake ") + line.substr(2) +
                  " during your turn, and you were told then, so it won't wake you.";
    } else {
      fired_.push_back(std::move(line));
      signal();
    }
  }
  fired_while_busy_.clear();
}

long WakeHub::timeout_ms() {
  std::lock_guard<std::mutex> g(mu_);
  const int64_t t = now();
  for (auto it = rules_.begin(); it != rules_.end();) {
    Rule& r = it->second;
    if ((r.kind == Kind::After || r.kind == Kind::Every) && r.due <= t) {
      fire("rule " + std::to_string(r.id) + ": " + (r.kind == Kind::After ? "the time came" : "every " + seconds(r.period)), r);
      if (r.kind == Kind::Every) {
        while (r.due <= t) r.due += r.period;  // a missed beat isn't made up
      } else {
        it = rules_.erase(it);
        continue;
      }
    }
    ++it;
  }
  if (quiet_due_ >= 0 && quiet_due_ <= t) {
    std::string paths;
    size_t shown = 0;
    for (const auto& p : touched_)
      if (shown++ < kMaxPathsShown) paths += (paths.empty() ? "" : ", ") + p;
    if (touched_.size() > kMaxPathsShown) paths += ", and " + std::to_string(touched_.size() - kMaxPathsShown) + " more";
    for (int id : touched_rules_)
      if (auto it = rules_.find(id); it != rules_.end()) {
        fire("rule " + std::to_string(id) + ": files matching " + it->second.text + " changed: " + paths, it->second);
        rules_.erase(it);
      }
    touched_.clear();
    touched_rules_.clear();
    quiet_due_ = -1;
  }
  if (!fired_.empty()) return 0;
  int64_t next = quiet_due_;
  for (const auto& [id, r] : rules_)
    if ((r.kind == Kind::After || r.kind == Kind::Every) && (next < 0 || r.due < next)) next = r.due;
  return next < 0 ? -1 : static_cast<long>(std::max<int64_t>(0, next - t));
}

bool WakeHub::has_fired() {
  std::lock_guard<std::mutex> g(mu_);
  return !fired_.empty();
}

std::string WakeHub::take_fired() {
  char buf[64];
  while (pipe_[0] >= 0 && ::read(pipe_[0], buf, sizeof buf) > 0) {}
  std::lock_guard<std::mutex> g(mu_);
  if (fired_.empty()) return "";
  std::string out;
  for (const auto& line : fired_) out += (out.empty() ? "" : "\n") + line;
  fired_.clear();
  return out;
}

std::string WakeHub::take_notices() {
  std::lock_guard<std::mutex> g(mu_);
  std::string out;
  out.swap(notices_);
  return out;
}

bool WakeHub::may_wake() { return chain_ < max_chain_; }

bool WakeHub::just_paused() {
  if (may_wake() || paused_told_) return false;
  paused_told_ = true;
  return true;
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
  fired_while_busy_.clear();
  touched_.clear();
  touched_rules_.clear();
  quiet_due_ = -1;
  return n;
}

bool WakeHub::has_file_rules() {
  std::lock_guard<std::mutex> g(mu_);
  for (const auto& [id, r] : rules_)
    if (r.kind == Kind::Files) return true;
  return false;
}

bool WakeHub::empty() {
  std::lock_guard<std::mutex> g(mu_);
  return rules_.empty();
}

}  // namespace ax
