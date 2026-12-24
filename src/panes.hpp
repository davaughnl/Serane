// Panes beside pikachu's own, in a terminal that can be asked for them. Only ever at the user's request, and pikachu only
// touches the ones it opened. PaneHost is what a terminal has to offer; SessionPanes is what a session shows in them.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "terminal_host.hpp"  // EnvLookup

namespace ax {

struct Pane {
  enum class Side { Right, Below };
  std::string label;
  std::vector<std::string> argv;  // run without a shell; the pane closes when it ends
  std::string cwd;
  Side side = Side::Right;
  int percent = 50;     // of the space that is split
  bool focus = false;   // whether the user's keys go to it
  std::string beside;   // the pane to split, or "" for pikachu's own
};

class PaneHost {
 public:
  virtual ~PaneHost() = default;
  virtual std::string open(const Pane& pane, std::string& error) = 0;  // its id, or "" with `error`
  virtual bool has(const std::string& id) = 0;                         // the user may have closed it
  virtual void focus(const std::string& id) = 0;
  virtual void close(const std::string& id) = 0;
};

// Null if this terminal has none, or isn't the one reading what we write (tmux, screen).
std::unique_ptr<PaneHost> make_pane_host(const EnvLookup& env);

class SessionPanes {
 public:
  ~SessionPanes() { close_all(); }
  void set_host(std::unique_ptr<PaneHost> host) { host_ = std::move(host); }
  bool available() const { return host_ != nullptr; }

  // Follows a log (see follow_log). False with `error` if it can't. One that is open already is shown, not opened again.
  bool show_log(const std::string& path, const std::string& title, const std::string& cwd, std::string& error);
  // A file with colors, in a pager that takes the keyboard. Replaces the last one.
  bool show_text(const std::string& path, const std::string& title, const std::string& cwd, std::string& error);
  bool close_log(const std::string& path);  // false if it wasn't open
  size_t close_logs();                      // how many were open
  void close_all();

 private:
  std::unique_ptr<PaneHost> host_;
  std::map<std::string, std::string> logs_;  // log path to pane
  std::string last_log_, text_;
};

// What runs in a log's pane: prints the log as it grows, until the log or `owner` (a pikachu) is gone or the user types q.
// `<log>.end`, if it appears, says how the process ended.
int follow_log(const std::string& path, long owner, const std::string& title);

}  // namespace ax
