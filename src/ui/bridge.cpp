#include "ui/bridge.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>

#include "repl.hpp"
#include "roles.hpp"
#include "tools.hpp"
#include "turn_summary.hpp"
#include "ui/view.hpp"
#include "wakes.hpp"

namespace ax::ui {

namespace {
Tone tone_of(const char* style) {
  if (!style) return Tone::Plain;
  if (!std::strcmp(style, ansi::dim)) return Tone::Muted;
  if (!std::strcmp(style, ansi::yellow)) return Tone::Warn;
  if (!std::strcmp(style, ansi::red)) return Tone::Error;
  if (!std::strcmp(style, ansi::green)) return Tone::Good;
  if (!std::strcmp(style, ansi::bold)) return Tone::Strong;
  return Tone::Plain;
}

// What a turn that didn't finish normally says, or "" if it says nothing more.
std::string why(const std::string& stop) {
  if (stop == "end_turn" || stop == "error" || stop == "denied" || stop == "blocked") return "";  // errors are reported as they happen
  if (stop == "cancelled") return "stopped";
  if (stop == "max_tokens") return "the reply was cut off: it hit max_tokens";
  if (stop == "model_context_window_exceeded") return "the reply was cut off: the context window is full";
  if (stop == "max_turns") return "stopped after --max-turns requests";
  return "stopped: " + stop;
}

std::string first_line(const std::string& s) { return s.substr(0, s.find('\n')); }
}  // namespace

void Bridge::turn_end(const TurnStats& stats) {
  if (!stats.requests) return;
  std::vector<Styled> line{{short_turn_summary(stats), Tone::Faint}};
  if (stats.generation_requests) {
    char label[128];
    std::snprintf(label, sizeof label, "%.1f tok/s mean · %d measured", stats.generation_rate_sum / stats.generation_requests,
                  stats.generation_requests);
    line.push_back({" · " + std::string(label), Tone::Good});
  }
  post([line](Screen& s) { s.note(line); });
}

Bridge::Bridge(Repl& repl)
    : repl_(repl), cwd_(repl.agent().config().cwd), index_(std::make_unique<FileIndex>(cwd_)) {
  if (pipe(wake_) == 0)
    for (int fd : wake_) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK), fcntl(fd, F_SETFD, FD_CLOEXEC);
  refresh();
  repl_.present_choices = [this](Choices choices) {
    post([choices = std::move(choices)](Screen& screen) mutable { screen.choose(std::move(choices)); });
  };
  repl_.dialog = this;
}

Bridge::~Bridge() {
  stop();
  repl_.dialog = nullptr;
  repl_.present_choices = {};
  for (int fd : wake_)
    if (fd >= 0) close(fd);
}

void Bridge::start(std::function<void()> first) {
  if (thread_.joinable()) return;
  first_ = std::move(first);
  updater_.check();
  thread_ = std::thread([this] { work(); });
}

void Bridge::stop() {
  stopping_ = true;
  g_cancel.store(true);
  asked_.notify_all();
  wake_up();
  if (thread_.joinable()) thread_.join();
  index_.reset();
  std::lock_guard<std::mutex> g(screen_mu_);
  view_ = nullptr;
}

std::shared_ptr<const std::vector<std::string>> Bridge::files() {
  if (!index_) return nullptr;
  return index_->files([this] { wake_screen(); });
}

void Bridge::wake_screen() {
  std::lock_guard<std::mutex> g(screen_mu_);
  if (view_) view_->post([](Screen&) {});
}

void Bridge::wake_up() {
  if (wake_[1] >= 0) (void)!::write(wake_[1], "x", 1);
}

void Bridge::post(std::function<void(Screen&)> f) {
  flush();  // what was printed before this comes before it
  if (view_) view_->post(std::move(f));
}

void Bridge::print(std::string_view text, const char* style) {
  if (style && !std::strcmp(style, ansi::markdown))
    return post([t = std::string(text)](Screen& s) { s.reply(t); });  // post() puts what came before first
  std::lock_guard<std::mutex> g(mu_);
  const Tone t = tone_of(style);
  if (!printed_.empty() && printed_.back().tone == t) printed_.back().text += text;
  else printed_.push_back({std::string(text), t});
}

void Bridge::flush() {
  std::vector<Styled> pieces;
  {
    std::lock_guard<std::mutex> g(mu_);
    pieces.swap(printed_);
  }
  if (pieces.empty() || !view_) return;
  if (in_command_) view_->post([pieces](Screen& s) { s.command_output(pieces); });
  else view_->post([pieces](Screen& s) { s.note(pieces); });
}

void Bridge::refresh() {
  const Config& cfg = repl_.agent().config();
  std::lock_guard<std::mutex> g(mu_);
  name_ = cfg.provider;
  model_ = cfg.model;
  current_ = repl_.agent().session_id();
  detail_ = cfg.effort == "default" || cfg.model.empty() ? "" : cfg.effort;
  if (cfg.model.empty()) model_ = "no model yet";
  if (cfg.team) detail_ += (detail_.empty() ? "" : " · ") + std::string("team of ") + std::to_string(cfg.team->roles.size());
}

std::vector<std::string> Bridge::unsent() {
  std::lock_guard<std::mutex> g(mu_);
  std::vector<std::string> out(queue_.begin(), queue_.end());
  queue_.clear();
  return out;
}

// ---- the interface's thread ----

std::string Bridge::name() const {
  std::lock_guard<std::mutex> g(mu_);
  return name_;
}

std::string Bridge::model() const {
  std::lock_guard<std::mutex> g(mu_);
  return model_;
}

std::string Bridge::detail() const {
  std::lock_guard<std::mutex> g(mu_);
  return detail_;
}

std::vector<Command> Bridge::commands() const {
  std::vector<Command> out;
  for (const CommandInfo& c : session_commands()) out.push_back({c.name, c.about});
  return out;
}

void Bridge::submit(const std::string& text) {
  {
    std::lock_guard<std::mutex> g(mu_);
    queue_.push_back(text);
  }
  wake_up();
}

std::vector<std::string> Bridge::queued() const {
  std::lock_guard<std::mutex> g(mu_);
  return {queue_.begin(), queue_.end()};
}

std::vector<std::string> Bridge::take_back() { return unsent(); }

void Bridge::answer(Answer a, const std::string& feedback) {
  {
    std::lock_guard<std::mutex> g(ask_mu_);
    answered_ = true;
    answer_ = a;
    feedback_ = feedback;
  }
  asked_.notify_all();
}

void Bridge::reply(std::optional<std::string> answer) {
  {
    std::lock_guard<std::mutex> g(ask_mu_);
    replied_ = true;
    reply_ = std::move(answer);
  }
  asked_.notify_all();
}

std::optional<std::string> Bridge::wait_for_reply(std::function<void(Screen&)> show) {
  std::unique_lock<std::mutex> lk(ask_mu_);
  replied_ = false;
  refresh();  // what the command changed so far
  post(std::move(show));
  asked_.wait(lk, [&] { return replied_ || g_cancel.load() || stopping_.load(); });
  if (!replied_) return {};
  replied_ = false;
  return std::exchange(reply_, std::nullopt);
}

std::optional<std::string> Bridge::pick(Choices choices) {
  const SessionStatus::Asking asking(&repl_.status(), ProgramStatus::Kind::Question, choices.title);
  choices.replies = true;
  return wait_for_reply([choices = std::move(choices)](Screen& s) mutable { s.choose(std::move(choices)); });
}

std::optional<std::string> Bridge::ask(const Question& question) {
  const SessionStatus::Asking asking(&repl_.status(), question.secret ? ProgramStatus::Kind::Auth : ProgramStatus::Kind::Question,
                                     question.title);
  return wait_for_reply([question](Screen& s) { s.ask(question); });
}

void Bridge::busy(const std::string& title, const std::string& detail) {
  post([title, detail](Screen& s) { s.busy(title, detail); });
}

void Bridge::cancel() {
  g_cancel.store(true);
  asked_.notify_all();
}

void Bridge::typing() {
  if (!typing_.exchange(true)) wake_up();
}

// ---- the agent's thread ----

void Bridge::work() {
  if (first_) first_();
  repl_.status().waiting();
  flush();
  post([](Screen& s) { s.status(); });
  if (const std::string setup = repl_.setup_command(); !setup.empty()) handle(setup);
  else if (const std::string prompt = repl_.take_message(); !prompt.empty()) handle(prompt);
  while (!stopping_) {
    std::string input;
    if (next(input)) {
      handle(input);
      continue;
    }
    if (typing_.exchange(false) && repl_.setup_command().empty()) repl_.agent().expect_prompt();
    // Looked up each time: /resume, /fork and /handoff replace the agent, and its rules with it.
    WakeHub* hub = repl_.agent().wakes();
    if (hub && hub->has_fired() && (hub->may_wake() || hub->just_paused())) {
      if (!hub->may_wake()) {
        post([n = repl_.agent().config().max_wakes](Screen& s) {
          s.note({{"wake rules fired, but " + std::to_string(n) + " woken turns ran in a row: they wait for your next message",
                   Tone::Warn}});
        });
        continue;
      }
      const std::string note = hub->take_fired();
      if (note.empty()) continue;
      const std::string what = first_line(note.substr(std::min<size_t>(2, note.size())));
      hub->woke();
      turn("↻ woken: " + what + (note.find('\n') == std::string::npos ? "" : " (and more)"),
           [&] { return repl_.run_woken_turn(note); });
      continue;
    }
    wait(hub);
  }
}

void Bridge::wait(WakeHub* hub) {
  pollfd fds[2] = {{wake_[0], POLLIN, 0}, {hub ? hub->fd() : -1, POLLIN, 0}};
  const long timeout = hub ? hub->timeout_ms() : -1;
  if (hub && hub->has_fired()) return;  // the timeout may have made something due
  poll(fds, 2, timeout < 0 || timeout > INT_MAX ? -1 : static_cast<int>(timeout));
  char buf[64];
  for (const pollfd& p : fds)
    if (p.fd >= 0 && (p.revents & POLLIN))
      while (::read(p.fd, buf, sizeof buf) > 0) {}
}

bool Bridge::next(std::string& out) {
  std::lock_guard<std::mutex> g(mu_);
  out.clear();
  while (!queue_.empty()) {
    const bool command = is_command(queue_.front());
    if (command && !out.empty()) break;
    out += (out.empty() ? "" : "\n\n") + queue_.front();
    queue_.pop_front();
    if (command) break;
  }
  return !out.empty();
}

void Bridge::handle(const std::string& input) {
  if (!is_command(input)) {
    const std::string setup = repl_.setup_command();
    if (setup.empty()) return turn(input, [&] { return repl_.run_user_turn(input); });
    post([input](Screen& s) {
      s.note({{"not sent: connect a provider and choose a model first", Tone::Warn}});
      s.draft(input);
    });
    return handle(setup);
  }
  const bool clear = input == "/clear";
  if (!clear) post([input](Screen& s) { s.command_start(input); });
  bool quit = false;
  in_command_ = true;
  const std::string before = repl_.agent().session_id();
  repl_.command(input, quit);
  // A conversation opened with /resume or /fork replaces the one on the screen.
  const std::string after = repl_.agent().session_id();
  const bool switched = !clear && !after.empty() && after != before && (input.rfind("/resume", 0) == 0 || input.rfind("/fork", 0) == 0);
  if (clear || switched) {
    std::lock_guard<std::mutex> g(mu_);
    printed_.clear();
  }
  flush();
  in_command_ = false;
  if (!stopping_) g_cancel.store(false);  // it stopped the command, not what comes next
  post([](Screen& s) { s.dialog_done(); });
  refresh();
  reload();
  if (switched) show_chat(after);
  post([clear, quit, used = repl_.agent().context_tokens(), size = repl_.agent().context_window()](Screen& s) {
    if (clear) s.cleared();
    s.context(used, size);
    s.status();
    if (quit) s.quit();
  });
  if (const std::string message = repl_.take_message(); !message.empty() && !quit)
    turn(message, [&] { return repl_.run_user_turn(message); });
}

void Bridge::turn(const std::string& shown, const std::function<std::string()>& run) {
  g_cancel.store(false);
  post([shown](Screen& s) {
    s.user(shown);
    s.turn_start();
  });
  const std::string stop = run();
  started_.clear();
  refresh();
  reload();
  std::string back;
  if (stop != "end_turn")  // nothing is sent by itself: what was waiting goes back in the prompt
    for (const std::string& m : unsent()) back += (back.empty() ? "" : "\n") + m;
  post([why = why(stop), back, used = repl_.agent().context_tokens(), size = repl_.agent().context_window()](Screen& s) {
    s.context(used, size);
    s.turn_end(why);
    s.draft(back);
  });
  g_cancel.store(false);
}

ToolCall Bridge::describe(const std::string& id, const std::string& name, const json::Value& input) const {
  ToolCall call{id, name, tool_summary(name, input), {}};
  std::string tool;
  json::Value tool_input;
  if (name == "read_file") call.verb = "read";
  else if (name == "bash") call.verb = "run";
  else if (name == "web_search") call.verb = "web";
  else if (name == "web_fetch") call.verb = "fetch";
  else if (name == "write_file" || name == "edit_file") {
    call.verb = name == "write_file" ? "write" : "edit";
    call.target = input["path"].as_str();
    call.diff = approval_details(name, input, cwd_);
  } else if (name == "apply_patch") {
    call.verb = "patch";
    call.target = tool_summary(name, input);
    call.diff = approval_details(name, input, cwd_);
  } else if (name == "mcp" && unwrap_mcp(name, input, tool, tool_input)) {
    call.verb = "mcp";
    call.target = tool;
  }
  return call;
}

void Bridge::task_start(const std::string& id, const std::string& title) { repl_.status().task_started(id, title); }

void Bridge::task_end(const std::string& id) { repl_.status().task_ended(id); }
void Bridge::thinking_delta(std::string_view text) {
  post([t = std::string(text)](Screen& s) { s.thinking(t); });
}

void Bridge::tool_writing(const Writing& progress) {
  post([what = ax::describe(progress)](Screen& s) { s.writing(what); });
}

void Bridge::tool_output(const std::string& id, std::string_view text) {
  constexpr size_t kTail = 4000;
  if (text.size() > kTail) text.remove_prefix(text.size() - kTail);
  bool first;
  {
    std::lock_guard<std::mutex> g(live_mu_);
    first = live_.find(id) == live_.end();
    std::string& tail = live_[id];
    tail += text;
    if (tail.size() > kTail) tail.erase(0, tail.size() - kTail);
    while (!tail.empty() && (static_cast<unsigned char>(tail[0]) & 0xC0) == 0x80) tail.erase(0, 1);  // half a character
  }
  // Once for all that arrives before the next frame, as a command can print far faster than that.
  if (first && view_)
    view_->post([this, id](Screen& s) {
      std::string tail;
      {
        std::lock_guard<std::mutex> g(live_mu_);
        tail = std::exchange(live_[id], "");
        live_.erase(id);
      }
      s.tool_output(id, tail);
    });
}

void Bridge::block_start(const std::string& type) {
  repl_.status().saved();  // a new conversation has been saved by now
  if (type == "compaction") post([](Screen& s) { s.note({{"compacting the conversation…", Tone::Faint}}); });
}

void Bridge::text_delta(std::string_view text) {
  flush();
  if (view_) view_->post_text(text);
}

void Bridge::block_stop(const json::Value& b) {
  if (b["type"].as_str() != "compaction") return;
  const bool skipped = b["content"].is_null();
  post([skipped](Screen& s) { s.note({{skipped ? "compaction skipped" : "context compacted", Tone::Faint}}); });
}

void Bridge::reply_discarded() {
  post([](Screen& s) { s.discard_reply(); });
}

void Bridge::tool_start(const std::string& id, const std::string& name, const json::Value& input) {
  started_[id] = std::chrono::steady_clock::now();
  repl_.status().tool_started(name, input);
  post([call = describe(id, name, input)](Screen& s) { s.tool_start(call); });
}

Frontend::Approval Bridge::approve(const std::string& id, const std::string& name, const json::Value& input,
                                   const std::string& about, std::string& feedback) {
  feedback.clear();
  std::vector<DiffLine> details;
  if (!is_file_write_tool(name)) {  // those already show their diff
    details = approval_details(name, input, cwd_);
    // A one-line command is shown in full already.
    if (name == "bash" && input["command"].as_str().find('\n') == std::string::npos) details.clear();
  }
  if (!about.empty()) details.insert(details.begin(), {'~', about});
  const SessionStatus::Asking asking(&repl_.status(), name, input, about);
  std::unique_lock<std::mutex> lk(ask_mu_);
  answered_ = false;
  post([id, always = always_label(name, input, cwd_), details](Screen& s) { s.approve(id, always, details); });
  asked_.wait(lk, [&] { return answered_ || g_cancel.load() || stopping_.load(); });
  if (!answered_) return Approval::Deny;
  answered_ = false;
  feedback = feedback_;
  return answer_ == Answer::Allow ? Approval::Allow : answer_ == Answer::Always ? Approval::AllowAlways : Approval::Deny;
}

void Bridge::tool_end(const std::string& id, const std::string&, const json::Value&, const ToolResult& r) {
  ToolDone done{r.is_error, 0, r.text};
  if (auto it = started_.find(id); it != started_.end()) {
    done.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second).count();
    started_.erase(it);
  }
  post([id, done](Screen& s) { s.tool_end(id, done); });
}

std::vector<std::string> Bridge::take_messages() {
  std::vector<std::string> out;
  {
    std::lock_guard<std::mutex> g(mu_);
    while (!queue_.empty() && !is_command(queue_.front())) out.push_back(queue_.front()), queue_.pop_front();
  }
  for (const std::string& m : out) post([m](Screen& s) { s.user(m); });
  return out;
}

void Bridge::notice(Level level, const std::string& message) {
  const Tone t = level == Level::Error ? Tone::Error : level == Level::Warn ? Tone::Warn : Tone::Faint;
  post([t, m = (level == Level::Error ? "error: " : "") + message](Screen& s) { s.note({{m, t}}); });
}

void Bridge::files_changed(size_t files) {
  reload();
  const std::string n = std::to_string(files) + (files == 1 ? " file" : " files");
  post([s = n + " changed · /undo puts " + (files == 1 ? "it" : "them") + " back"](Screen& sc) { sc.note({{s, Tone::Faint}}); });
}

}  // namespace ax::ui
