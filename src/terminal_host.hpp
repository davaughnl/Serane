// What pikachu tells the terminal it runs in, beyond what it draws: what it is doing, and how to start it again.
// A terminal shows that where it likes (tabs, a list of sessions). Nothing else here depends on which one it is:
// the rest of pikachu uses SessionStatus, which uses a TerminalHost.
//
// Rex takes both as escape sequences: the Program Status Protocol (OSC 7501) and the Program Resume Protocol
// (OSC 7577), https://www.superlogical.com/rex/docs/build/program-status and .../program-resume.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ax {

struct ProgramStatus {
  enum class State { Idle, Working, Done, Blocked, Error };
  enum class Kind { None, Permission, Question, Auth };  // what it is blocked on
  State state = State::Idle;
  Kind kind = Kind::None;
  std::string id;       // "" for pikachu itself, or a path such as "team/engine"
  std::string title;    // what a record with an id is called
  std::string message;  // one line; anything else in it is left out
  bool operator==(const ProgramStatus&) const = default;
};

// How to bring pikachu back: a command and the folder to run it in.
struct ResumeCommand {
  std::vector<std::string> argv;
  std::string cwd;
  bool operator==(const ResumeCommand&) const = default;
  bool empty() const { return argv.empty(); }
};

class TerminalHost {
 public:
  virtual ~TerminalHost() = default;
  virtual void status(const ProgramStatus&) {}
  virtual void clear_status(const std::string& /*id*/) {}  // and everything under it; "" for all
  virtual void resume_with(const ResumeCommand&) {}
  virtual void forget_resume() {}
};

using EnvLookup = std::function<const char*(const char*)>;
using TerminalWriter = std::function<void(const std::string&)>;

// The terminal's secret for OSC 7577, taken out of the environment so that no command pikachu runs can use it to
// have the terminal run something later. Call before any thread or process starts.
std::string take_resume_token();

// The host for this terminal; one that does nothing if it isn't known to take any of this. `token` is what
// take_resume_token() gave. $PIKACHU_STATUS is on or off to decide whatever the terminal is.
std::unique_ptr<TerminalHost> make_terminal_host(const EnvLookup& env, std::string token, TerminalWriter write);

// How to run this program again, from its argv[0].
std::string program_to_resume(const std::string& argv0, const std::string& cwd);

// The sequences. A report that the protocol wouldn't allow is "".
std::string status_sequence(const ProgramStatus& status);
std::string clear_status_sequence(const std::string& id);
std::string resume_sequence(const ResumeCommand& command, long pid, int64_t time, const std::string& token);
std::string forget_resume_sequence(long pid, int64_t time, const std::string& token);

}  // namespace ax
