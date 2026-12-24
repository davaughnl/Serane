// Questions a command asks the user while it runs, one after another, such as adding a teammate or a provider's key.
// Each waits for the answer, so a command with several steps reads from top to bottom. The text interface asks in the
// terminal (TerminalDialog); the pixel one draws the questions (ui/bridge.hpp).
#pragma once

#include <optional>
#include <string>

#include "choices.hpp"

namespace ax {

class SessionStatus;

struct Question {
  std::string title, subtitle;
  std::string placeholder;  // shown while nothing is typed
  std::string text;         // to start from
  bool secret = false;      // never shown, kept or printed
  bool optional = false;    // an empty answer is one too
};

class Dialog {
 public:
  virtual ~Dialog() = default;
  // The chosen item's command, or nothing if the user went back.
  virtual std::optional<std::string> pick(Choices choices) = 0;
  // What was typed, without spaces around it, or nothing if the user went back.
  virtual std::optional<std::string> ask(const Question& question) = 0;
  // Says what is going on until the next question. The user can stop it, which sets g_cancel.
  virtual void busy(const std::string& title, const std::string& detail) = 0;
};

class TerminalDialog : public Dialog {
 public:
  explicit TerminalDialog(Term& term, SessionStatus* status = nullptr) : term_(term), status_(status) {}
  std::optional<std::string> pick(Choices choices) override;
  std::optional<std::string> ask(const Question& question) override;
  void busy(const std::string& title, const std::string& detail) override;

 private:
  Term& term_;
  SessionStatus* status_;  // told that the user is being asked
};

// Without spaces and newlines around it.
std::string trim(const std::string& s);

}  // namespace ax
