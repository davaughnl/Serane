// What an interactive session, or a single prompt, tells the terminal about itself (see terminal_host.hpp).
// Whoever shows the agent's work calls this as things happen. Used on the agent's thread.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "json.hpp"
#include "terminal_host.hpp"

namespace ax {

class SessionStatus {
 public:
  // Reports to nobody until there is a host.
  void set_host(std::unique_ptr<TerminalHost> host) { host_ = std::move(host); }
  // How to continue the conversation that is open now; empty if it can't be. Without it, none is reported.
  void set_resume(std::function<ResumeCommand()> command) { resume_ = std::move(command); }

  void waiting();  // for the user's next message
  void turn_started();
  // `stop`: why it ended, as Agent::run_user_turn() returns it. `reply`: the model's last one.
  void turn_ended(const std::string& stop, const std::string& reply);
  void tool_started(const std::string& name, const json::Value& input);
  void task_started(const std::string& id, const std::string& title);  // a child agent
  void task_ended(const std::string& id);
  // Reports how to continue the conversation, if that has changed.
  void saved();
  void closed();  // the user has ended the session, so there is nothing to show or bring back

  // While this exists, pikachu waits for the user: for an approval, or for the answer to a command's question.
  class Asking {
   public:
    Asking(SessionStatus* status, const std::string& name, const json::Value& input, const std::string& about);
    Asking(SessionStatus* status, ProgramStatus::Kind kind, const std::string& question);
    ~Asking();
    Asking(const Asking&) = delete;
    Asking& operator=(const Asking&) = delete;

   private:
    SessionStatus* status_;
    ProgramStatus before_;
  };

 private:
  void report(ProgramStatus status);

  std::unique_ptr<TerminalHost> host_ = std::make_unique<TerminalHost>();
  std::function<ResumeCommand()> resume_;
  std::optional<ProgramStatus> last_;
  ResumeCommand reported_;
  bool tasks_ = false;
};

}  // namespace ax
