// What the pixel interface needs from whatever does the work, and what it is told back.
// The view only draws and takes input; the backend decides what a message or a command does.
#pragma once
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tools.hpp"  // DiffLine
#include "choices.hpp"
#include "dialog.hpp"
#include "diff.hpp"
#include "git_changes.hpp"
#include "update.hpp"

namespace ax::ui {

struct ToolCall {
  std::string id, verb, target;  // such as "read" and "src/main.cpp"
  std::vector<DiffLine> diff;
};

struct ToolDone {
  bool failed = false;
  double seconds = 0;
  std::string output;
};

enum class Tone { Plain, Muted, Faint, Strong, Warn, Error, Good };
struct Styled {
  std::string text;
  Tone tone = Tone::Plain;
};

// What happens, as it happens. Called on the interface's thread: other threads use View::post().
class Screen {
 public:
  virtual ~Screen() = default;
  virtual void user(const std::string& text) = 0;  // a message the model now has
  // A command being run, and what it says. Output goes under the latest command.
  virtual void command_start(const std::string& text) = 0;
  virtual void command_output(const std::vector<Styled>& pieces) = 0;
  virtual void turn_start() = 0;
  virtual void text(const std::string& delta) = 0;
  virtual void reply(const std::string& text) = 0;  // a whole reply from before, such as a saved chat's
  virtual void thinking(const std::string& /*delta*/) {}
  // What the model is writing that isn't a reply, such as "writing app.ts · 120 lines". Each replaces the last.
  virtual void writing(const std::string& /*what*/) {}
  virtual void discard_reply() = 0;  // the reply so far was cut off, and is being asked for again
  virtual void tool_start(const ToolCall& call) = 0;
  // `always`: what answering "always" would cover, or "" if it can't be offered. `details`: everything
  // being approved, if the call's diff doesn't show it already.
  virtual void approve(const std::string& id, const std::string& always, const std::vector<DiffLine>& details) = 0;
  virtual void tool_output(const std::string& /*id*/, const std::string& /*text*/) {}  // more of what it prints
  virtual void tool_end(const std::string& id, const ToolDone& result) = 0;
  virtual void note(const std::vector<Styled>& pieces) = 0;
  virtual void context(long used, long size) = 0;
  virtual void turn_end(const std::string& why) = 0;  // "" if it finished normally
  virtual void draft(const std::string& text) = 0;    // put back in the prompt, as it wasn't sent
  virtual void cleared() = 0;                         // the conversation started again
  virtual void status() = 0;                          // what the backend says about itself changed
  virtual void choose(Choices choices) = 0;
  // For a command that asks as it goes: a line of text, or that it's working on something. Each replaces the last
  // question. dialog_done() comes when the command ends.
  virtual void ask(const Question&) {}
  virtual void busy(const std::string& /*title*/, const std::string& /*detail*/) {}
  virtual void dialog_done() {}
  virtual void quit() = 0;
};

enum class Answer { Allow, Always, Deny };

struct Command {
  std::string name, about;  // such as "/undo", "undo the last turn's changes"
};

// The saved conversations in this folder, for the sidebar.
struct Conversation {
  std::string id, title, detail;  // detail: such as the model
  std::time_t used = 0;
};
struct Conversations {
  std::vector<Conversation> items;  // the most recently used first
  std::string current;              // the id of the one open now, or "" if it isn't saved yet
};

class Backend {
 public:
  virtual ~Backend() = default;
  // For the header and footer. Read on the interface's thread.
  virtual std::string name() const = 0;   // who does the work, such as "anthropic"
  virtual std::string model() const = 0;
  virtual std::string detail() const = 0;  // such as the effort, or ""
  virtual std::vector<Command> commands() const = 0;
  // A message, or a command. While a turn runs it waits, and the model may get it during the turn.
  virtual void submit(const std::string& text) = 0;
  virtual std::vector<std::string> queued() const = 0;  // waiting, oldest first
  virtual std::vector<std::string> take_back() = 0;     // and forget them
  virtual void answer(Answer a, const std::string& feedback) = 0;
  virtual void cancel() = 0;
  virtual void typing() {}  // the user is writing a message, so one will be sent soon
  // The answer to ask(), or to choose() with Choices::replies. Nothing if the user went back.
  virtual void reply(std::optional<std::string>) {}
  // The folder's files, relative to it, for @ mentions: null while they're still being listed (the screen is
  // woken when they are). Read on the interface's thread.
  virtual std::shared_ptr<const std::vector<std::string>> files() { return nullptr; }

  // What the side panels show. Each is null until first read, and is read again in the background
  // after turns and commands, or when asked with reload(); the screen is woken when it's ready.
  // Read on the interface's thread.
  virtual std::shared_ptr<const Conversations> conversations() { return nullptr; }
  virtual std::shared_ptr<const GitChanges> changes() { return nullptr; }
  // One changed file's diff: null while it's being read, and asked for again when `file` is another one.
  virtual std::shared_ptr<const FileDiff> diff(const ChangedFile&) { return nullptr; }
  virtual void reload() {}

  // A new version of pikachu. The screen is woken when it changes. install_update() looks for one first.
  virtual UpdateState update() const { return {}; }
  virtual void install_update() {}
};

}  // namespace ax::ui
