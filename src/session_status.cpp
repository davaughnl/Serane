#include "session_status.hpp"

#include <utility>

#include "tools.hpp"

namespace ax {

using State = ProgramStatus::State;

namespace {
constexpr const char* kTasks = "team";  // the record above those of child agents

std::string task_record(const std::string& id) { return std::string(kTasks) + "/" + id; }

std::string describe(const std::string& name, const json::Value& input) {
  const std::string what = tool_summary(name, input);
  return what.empty() ? name : name + " " + what;
}

// A reply that starts with a markdown heading, without its #s.
std::string without_heading(const std::string& reply) {
  const size_t text = reply.find_first_not_of("# \t\r\n");
  return text == std::string::npos ? "" : reply.substr(text);
}

ProgramStatus working(std::string message) {
  ProgramStatus s{State::Working};
  s.message = std::move(message);
  return s;
}

// What to report when a turn stops.
ProgramStatus ended(const std::string& stop, const std::string& reply) {
  ProgramStatus s;
  if (stop == "cancelled" || stop == "denied") {  // the user's own doing
    s.state = State::Idle;
  } else if (stop == "end_turn") {
    s.state = State::Done;
    s.message = without_heading(reply);
  } else {
    s.state = State::Error;
    s.message = stop == "error" ? "Stopped by an error" : "Stopped: " + stop;
  }
  return s;
}
}  // namespace

void SessionStatus::report(ProgramStatus status) {
  if (last_ == status) return;
  host_->status(status);
  last_ = std::move(status);
}

void SessionStatus::report_and_save(ProgramStatus status) {
  report(std::move(status));
  saved();
}

void SessionStatus::waiting() { report_and_save({State::Idle}); }

void SessionStatus::turn_started() { report_and_save({State::Working}); }

void SessionStatus::turn_ended(const std::string& stop, const std::string& reply) {
  if (std::exchange(tasks_, false)) host_->clear_status(kTasks);
  report_and_save(ended(stop, reply));
}

void SessionStatus::tool_started(const std::string& name, const json::Value& input) {
  report_and_save(working(describe(name, input)));
}

void SessionStatus::task_started(const std::string& id, const std::string& title) {
  tasks_ = true;
  ProgramStatus s{State::Working};
  s.id = task_record(id);
  s.title = title.empty() ? id : title;
  host_->status(s);
}

void SessionStatus::task_ended(const std::string& id) { host_->clear_status(task_record(id)); }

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
  status_->report_and_save(std::move(s));
}

SessionStatus::Asking::~Asking() {
  if (status_) status_->report(before_);
}

}  // namespace ax
