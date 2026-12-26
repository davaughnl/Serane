// The message box at the bottom of the terminal while a turn runs, to queue messages or send them at once.
// Output scrolls in the rows above the box (a scroll region), so scrollback works, and the box is drawn
// without moving the output's cursor. While it is open its thread is the only reader of stdin, and close()
// stops that thread before returning, so nothing typed into the box can answer an approval.
#pragma once

#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "term_ui.hpp"

namespace ax {

// Turns what the terminal sends into edits to a draft. No I/O, so it can be tested alone.
class DraftEditor {
 public:
  enum class Key { None, Enter, SendNow, TakeBack, Interrupt, Eof, Suspend };
  // Handles one byte. Keys that only change the draft return None.
  Key feed(char c);
  // Call when nothing followed an Esc, which was then just the Esc key.
  void escape_timeout() { state_ = State::Text; }
  bool in_escape() const { return state_ != State::Text; }

  std::string draft;

 private:
  enum class State { Text, Escape, Csi, Ss3 };
  Key csi(char last);
  State state_ = State::Text;
  std::string params_;
  bool pasting_ = false;
};

class Composer {
 public:
  // `is_command` says which messages serane runs itself. They wait until the turn ends.
  Composer(Term& term, bool (*is_command)(const std::string&)) : term_(term), is_command_(is_command) {}
  ~Composer() { close(); }
  Composer(const Composer&) = delete;
  Composer& operator=(const Composer&) = delete;

  // Shows the box for a turn. Without a terminal that can have one, typing waits until the turn ends.
  void open();
  // Removes it and gives the terminal back as it was. The draft and queue are kept.
  void close();

  // Set when the user wants the queued messages sent now. take() and stopped() clear it.
  std::atomic<bool> send_now{false};
  // The queued messages the model can have now: those before the first command.
  std::vector<std::string> take();
  // What to do next between turns: messages as one prompt, or one command. False if nothing is queued.
  bool next(std::string& out);
  // What the model or a command is doing, for the box's status line; "" for nothing. Any thread.
  void set_activity(const std::string& what);
  // The turn didn't end normally, so nothing is sent by itself: puts the queue back in the draft.
  void stopped();
  // Lets the user finish an unfinished draft and returns true, with what read_prompt() would.
  bool finish_draft(std::string& out, ReadResult& result);

 private:
  bool enter_terminal(bool signals);
  void leave_terminal();
  void run();
  DraftEditor::Key read_key();  // None if told to stop
  void submit(bool now);
  void take_back();
  void lay_out();
  void draw();
  void suspend();

  Term& term_;
  bool (*is_command_)(const std::string&);
  std::mutex mu_;  // the draft and the queue. Taken before the terminal's lock, never after
  DraftEditor editor_;
  std::deque<std::string> queue_;
  std::string activity_;
  bool activity_changed_ = false;  // since it was drawn
  std::string pending_;            // bytes read but not handled yet
  bool open_ = false;
  bool signals_ = true;  // Ctrl-C sends SIGINT, rather than being read as a key
  int rows_ = 0, cols_ = 0;
  int wake_[2] = {-1, -1};  // "a": redraw, "q": stop, "r": resized
  std::thread thread_;
};

// Puts the terminal back as it was if a box is open, for when serane is about to be ended by a signal.
void restore_terminal();

}  // namespace ax
