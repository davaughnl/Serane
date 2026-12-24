#include "session_status.hpp"

#include "tools.hpp"

namespace ax {

using State = ProgramStatus::State;

namespace {
constexpr const char* kTasks = "team";  // the record above those of child agents

std::string describe(const std::string& name, const json::Value& input) {
  const std::string what = tool_summary(name, input);
  return what.empty() ? name : name + " " + what;
}

// A reply that starts with a markdown heading, without its #s.
std::string without_heading(const std::string& reply) {
  const size_t text = reply.find_first_not_of("# \t\r\n");
  return text == std::string::npos ? "" : reply.substr(text);
}
}  // namespace

void SessionStatus::report(ProgramStatus status) {
  if (last_ == status) return;
  host_->status(status);
  last_ = std::move(status);
}

void SessionStatus::waiting() {
  report({State::Idle});
  saved();
}

void SessionStatus::turn_started() {
  report({State::Working});
  saved();
}

void SessionStatus::turn_ended(const std::string& stop, const std::string& reply) {
  if (std::exchange(tasks_, false)) host_->clear_status(kTasks);
  ProgramStatus s;
  if (stop == "end_turn") s.state = State::Done, s.message = without_heading(reply);
  else if (stop == "cancelled" || stop == "denied") s.state = State::Idle;  // the user's own doing
  else s.state = State::Error, s.message = stop == "error" ? "Stopped by an error" : "Stopped: " + stop;
  report(std::move(s));
  saved();
}

void SessionStatus::tool_started(const std::string& name, const json::Value& input) {
  ProgramStatus s{State::Working};
  s.message = describe(name, input);
  report(std::move(s));
  saved();
}

void SessionStatus::task_started(const std::string& id, const std::string& title) {
  tasks_ = true;
  ProgramStatus s{State::Working};
  s.id = std::string(kTasks) + "/" + id;
  s.title = title.empty() ? id : title;
  host_->status(s);
}

void SessionStatus::task_ended(const std::string& id) { host_->clear_status(std::string(kTasks) + "/" + id); }

void SessionStatus::saved() {
  if (!resume_) return;
  ResumeCommand now = resume_();
  if (now == reported_) return;
  if (now.empty()) host_->forget_resume();
  else host_->resume_with(now);
  reported_ = std::move(now);
}

void SessionStatus::closed() {
  host_->clear_status("");
  if (!reported_.empty()) host_->forget_resume();
  last_.reset();
  reported_ = {};
}

SessionStatus::Asking::Asking(SessionStatus* status, const std::string& name, const json::Value& input, const std::string& about)
    : Asking(status, ProgramStatus::Kind::Permission,
             "Allow " + describe(name, input) + "?" + (about.empty() ? "" : " (" + about + ")")) {}

SessionStatus::Asking::Asking(SessionStatus* status, ProgramStatus::Kind kind, const std::string& question) : status_(status) {
  if (!status_) return;
  // What was finished before a command asks something has been seen by now, so it isn't reported again.
  if (status_->last_ && status_->last_->state == State::Working) before_ = *status_->last_;
  ProgramStatus s{State::Blocked, kind};
  s.message = question;
  status_->report(std::move(s));
  status_->saved();
}

SessionStatus::Asking::~Asking() {
  if (status_) status_->report(before_);
}

}  // namespace ax
