// Waking an idle agent (SPEC.md, "Wakes"): with the `wake` tool the model asks to be woken when a background
// process ends or prints something, when files change, or at a time, and a firing rule starts a turn.
//
// Sources call in from any thread (process reader threads, the FSEvents queue): everything is behind
// one mutex, and a rule that fires writes a byte to a pipe the idle prompt polls. Deadlines (timers,
// the quiet period of file changes) set the poll's timeout, so nothing polls while none is pending.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "json.hpp"
#include "tools.hpp"

namespace ax {

class WakeHub {
 public:
  using Clock = std::function<int64_t()>;  // milliseconds, monotonic
  static constexpr int kMaxRules = 16;
  static constexpr int64_t kQuietMs = 2000;  // files wake once they have been quiet this long
  static constexpr int kMinEverySeconds = 60;

  explicit WakeHub(Clock clock = {});
  ~WakeHub();
  WakeHub(const WakeHub&) = delete;
  WakeHub& operator=(const WakeHub&) = delete;

  // The tool. files: whether file rules can work here; if not, `why_no_files` says why.
  static json::Value tool_definition();
  ToolResult handle(const json::Value& input, bool files, const std::string& why_no_files);

  // Sources, from any thread.
  void process_output(int id, std::string_view chunk);
  void process_exited(int id, int code, const std::string& command);
  void path_touched(const std::string& rel);

  // The main thread, at turn boundaries and while idle.
  int fd() const { return pipe_[0]; }  // readable when something fired
  // serane waits for the user (true) or runs a turn (false). Ending a turn settles what fired during it:
  // told(id) says whether the model already heard that process end, and then its rule is dropped.
  void set_idle(bool idle, const std::function<bool(int)>& told = {});
  // Milliseconds until the next deadline (-1: none). Moves rules that are due into what fired.
  long timeout_ms();
  bool has_fired();
  // What fired, one "- rule N: ..." line each, or "". Empties it.
  std::string take_fired();
  // Notices for the model's next turn, such as rules dropped because it already knew ("" if none).
  std::string take_notices();

  // The chain limit: woken turns in a row without a message from the user.
  void set_max_chain(int n) { max_chain_ = n; }
  bool may_wake();       // false once the limit is reached: rules pause until the user speaks
  bool just_paused();    // true once, when may_wake() first said no
  void woke() { ++chain_; }
  void user_spoke() { chain_ = 0; paused_told_ = false; }

  std::vector<std::string> list();  // for /wakes and the tool
  size_t cancel_all();
  bool empty();
  bool has_file_rules();

 private:
  // What a rule waits for.
  struct OnProcess {
    int process;
    std::string text;  // output to look for, or "" for only its end
    std::string tail;  // the end of the output so far, to find a match split across chunks
  };
  struct OnFiles { std::string glob; };
  struct OnTime { int64_t due, period; };  // period 0: once
  struct Rule {
    std::variant<OnProcess, OnFiles, OnTime> when;
    std::string note;
  };
  // Changed files that match a rule, waiting for the quiet period.
  struct Changes {
    std::set<std::string> paths;
    std::set<int> rules;
    int64_t due = -1;
  };
  struct HeldExit {  // a process that ended during a turn
    int process;
    std::string line;
  };

  ToolResult cancel(int id);
  ToolResult add(Rule rule);
  std::string describe(const Rule& r) const;
  void fire(std::string line);        // these three: with mu_ held
  void fire_timers(int64_t time);
  void fire_changes(int64_t time);
  void signal();
  int64_t now() const { return clock_(); }

  Clock clock_;
  int pipe_[2] = {-1, -1};
  std::mutex mu_;
  std::map<int, Rule> rules_;
  int next_id_ = 1;
  bool idle_ = true;
  std::vector<std::string> fired_;
  std::vector<HeldExit> held_;
  std::string notices_;
  Changes changes_;
  int min_every_s_ = kMinEverySeconds;
  int max_chain_ = 5, chain_ = 0;
  bool paused_told_ = false;
};

}  // namespace ax
