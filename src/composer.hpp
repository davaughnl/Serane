// The message box at the bottom of the terminal while a turn runs, to queue messages or send them at once.
// Output scrolls in the rows above the box (a scroll region), so scrollback works, and the box is drawn
// without moving the output's cursor. While it is open its thread is the only reader of stdin, and close()
// stops that thread before returning, so nothing typed into the box can answer an approval.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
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
  enum class Key { None, Enter, SendNow, TakeBack, Interrupt, Eof, Suspend, Woken };
  // Handles one byte. Keys that only change the draft return None.
  Key feed(char c);
  // Call when nothing followed an Esc, which was then just the Esc key.
  void escape_timeout() { state_ = State::Text; }
  bool in_escape() const { return state_ != State::Text; }
  // A backslash before Enter continues the message on another line: does that, if the draft ends in one.
  bool continue_line();

  std::string draft;
  bool eof_key = false;  // Ctrl-D on an empty draft is the end of input

 private:
  enum class State { Text, Escape, Csi, Ss3 };
  Key escaped(char c);  // a byte of a sequence that began with Esc
  Key csi(char last);
  Key typed(char c);
  void paste(char c);
  void insert(char c);
  void erase_character();
  void erase_word();
  State state_ = State::Text;
  std::string params_;
  bool pasting_ = false;
};

// Messages typed while a turn runs, oldest first. Some are commands, which serane runs itself.
class MessageQueue {
 public:
  explicit MessageQueue(bool (*is_command)(const std::string&)) : is_command_(is_command) {}

  bool empty() const { return messages_.empty(); }
  size_t size() const { return messages_.size(); }
  const std::string& front() const { return messages_.front(); }
  bool command_first() const { return !empty() && is_command_(front()); }
  void add(std::string message);  // unless it is blank
  // The messages before the first command.
  std::vector<std::string> take_messages();
  // Those joined into one prompt, or the command at the front. "" if empty.
  std::string take_next();
  // The queued messages and then the draft, one per line.
  std::string with(const std::string& draft) const;
  // Puts everything back in front of the draft.
  void return_to(std::string& draft);

 private:
  std::string pop();
  bool (*is_command_)(const std::string&);
  std::deque<std::string> messages_;
};

class Composer {
 public:
  // `is_command` says which messages serane runs itself. They wait until the turn ends.
  Composer(Term& term, bool (*is_command)(const std::string&)) : term_(term), queue_(is_command) {}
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
  // Keeps what is typed and not sent in `path`, and starts with what was left there.
  void keep_in(std::string path);
  // The idle prompt, read a key at a time so that the draft can be kept. False where the terminal can't.
  bool prompt(std::string& out, ReadResult& result, const IdleWait* wait);

 private:
  bool enter_terminal(bool signals);
  void leave_terminal();
  void run();
  DraftEditor::Key read_key();     // None if told to stop
  DraftEditor::Key pending_key();  // from the bytes already read, redrawing if they held none
  bool drain_wake();               // true if it says to stop
  void submit(bool now);
  void take_back();
  std::string status() const;
  void lay_out();
  void draw();
  void draw_inline();
  void suspend();
  void save();  // the unsent text, if it changed

  Term& term_;
  std::mutex mu_;  // the draft and the queue. Taken before the terminal's lock, never after
  DraftEditor editor_;
  MessageQueue queue_;
  std::string activity_;
  bool activity_changed_ = false;  // since it was drawn
  std::string pending_;            // bytes read but not handled yet
  bool open_ = false;
  bool signals_ = true;  // Ctrl-C sends SIGINT, rather than being read as a key
  int rows_ = 0, cols_ = 0;
  bool boxed_ = true;                // false at the idle prompt
  bool restored_ = false;            // the draft is from an earlier run: it goes in the idle prompt
  std::string shown_;                // of the draft, at the idle prompt
  const IdleWait* wait_ = nullptr;   // what else ends the idle prompt
  std::string path_, saved_;         // see keep_in()
  std::chrono::steady_clock::time_point saved_at_;
  int wake_[2] = {-1, -1};  // "a": redraw, "q": stop, "r": resized
  std::thread thread_;
};

// Puts the terminal back as it was if a box is open, for when serane is about to be ended by a signal.
void restore_terminal();

}  // namespace ax
