// The bash tool's commands. One still running when its wait ends becomes a numbered process, which the process tool can
// check, wait for, type into (if it has a terminal) or stop.
//
// Each command gets its own session, so stopping it also finds jobs that changed process group. A thread per command
// reads its output, so writing never fails for lack of a reader. A command isn't reaped until its output closes, so its
// pid can't be reused while we may still signal it.
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "tools.hpp"
#include "verification.hpp"

namespace ax {

// Turns terminal output into plain text: drops escape sequences and applies backspaces and carriage returns, so a
// progress bar becomes one line.
class TtyCleaner {
 public:
  void feed(std::string_view in, std::string& out);  // adds finished lines to out
  void flush(std::string& out);                      // adds the unfinished line, such as a prompt
  const std::string& line() const { return line_; }
  void keep_crlf(bool on) { keep_crlf_ = on; }

 private:
  enum class State { Text, Escape, Charset, Csi, String, StringEscape };
  State state_ = State::Text;
  bool keep_crlf_ = false;
  bool cr_ = false;  // after \r, the next text replaces the line unless \n comes first
  std::string line_;
};

class Processes {
 public:
  Processes();
  ~Processes();  // stops everything
  Processes(const Processes&) = delete;
  Processes& operator=(const Processes&) = delete;

  ToolResult run(const json::Value& input, const ToolContext& ctx);  // bash
  ToolResult control(const json::Value& input, const std::atomic<bool>* cancel,
                     const std::atomic<bool>* stop_waiting = nullptr);  // process

  // Why a process call can't work ("" if it can), so the user isn't asked about it.
  std::string refuse(const json::Value& input) const;
  // For the approval: which process gets the input, and the last line it printed.
  std::string about(const json::Value& input) const;

  // What the model hasn't been told, such as a process that ended ("" if nothing).
  std::string news();
  std::vector<VerificationEvent> take_verification();
  void forget();  // the model lost track of its processes (compaction): the next news() lists them

  // Told about every process's output (as plain text) and exit, from its reader thread. For wakes.
  struct Listener {
    std::function<void(int id, std::string_view text)> output;
    std::function<void(int id, int code, const std::string& command)> exited;
  };
  void set_listener(Listener listener);  // for processes started from now on
  bool running(int id) const;            // a background process the model knows by number, not ended yet
  bool told_exit(int id) const;          // the model has been told this process exited

  std::vector<std::string> list() const;  // running processes, for the user
  // The background processes and the last ones that ended, for showing them elsewhere. From then on, `<log>.end` says
  // how each ended.
  struct View {
    int id = 0;
    bool running = false;
    std::string command, status, log;  // `log`: its whole output, as plain text, or ""
  };
  std::vector<View> views();
  bool stop(int id);  // false if there is no such process
  size_t stop_all();  // also deletes the logs; returns how many were running
  // Lets running processes outlive serane, their output still going to their logs. Those with a terminal can't do without
  // us, so they stay. Returns a line for the user about each one left. Call before exiting.
  std::vector<std::string> leave_running();
  int last_id() const;  // the last number given out
  // Saves text for the model to search, like a command's output, and returns its path or "". Only the last 20 counted
  // files are kept.
  std::string keep(const std::string& text, bool counted = true);
  void number_after(int id);    // so a number the model has seen isn't used again
  std::string log_dir() const;  // symlinks resolved; "" until there is a log

 private:
  struct Proc;
  struct Logs;
  struct Reader;  // a command's reader thread
  struct Launch;  // one call of run()
  struct Ended {
    int id;
    std::string summary;  // "" for a command the model was never given the number of
    std::shared_ptr<Proc> proc;
  };
  friend void stop_all_processes();

  std::shared_ptr<Proc> find(int id) const;
  std::vector<std::shared_ptr<Proc>> snapshot() const;            // procs_, copied under mu_
  std::string verification(Proc& p, bool* recognized = nullptr);  // with p.mu held; reports once
  void retire(const std::shared_ptr<Proc>& p);                    // after it has ended
  void remember(Ended ended);
  std::string gone(int id, bool acting) const;
  std::string update(const std::shared_ptr<Proc>& p, bool announce);
  static void read_output(std::shared_ptr<Proc> p);
  static void stop_procs(const std::vector<std::shared_ptr<Proc>>& procs, int grace_ms);

  std::mutex verification_mu_;
  VerificationHistory verification_history_;
  std::vector<VerificationEvent> verification_events_;
  mutable std::mutex mu_;  // for everything below
  std::shared_ptr<const Listener> listener_;
  std::shared_ptr<Logs> logs_;
  std::vector<std::shared_ptr<Proc>> procs_;
  std::deque<Ended> ended_;       // the most recent; their logs are kept
  std::deque<std::string> kept_;  // the most recent files from keep()
  int next_kept_ = 1;
  int next_id_ = 1;
  bool closing_ = false;
  bool announce_ = false;
};

// Stops the processes of every Processes object, which then start no more. Call before exiting.
void stop_all_processes();

// On these signals, stops all processes and then lets the signal end ax. Ignored signals stay ignored. Call before
// starting any thread.
void stop_processes_on(std::vector<int> signals);

}  // namespace ax
