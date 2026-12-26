// Child processes and newline-delimited JSON-RPC 2.0, for MCP over stdio and both sides of ACP.
#pragma once

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ax {

using EnvList = std::vector<std::pair<std::string, std::string>>;

struct Process {
  pid_t pid = -1;
  int in = -1;   // write end of the child's stdin
  int out = -1;  // read end of the child's stdout
  int err = -1;  // read end of the child's stderr
};

// Blocks SIGINT in the calling thread so Ctrl-C is always delivered to the main thread.
void block_sigint();

// Finds an executable on PATH (or checks an explicit path). Expands a leading ~.
std::string which(const std::string& cmd);
std::string expand_home(const std::string& path);

// The program that is running, or "".
std::string own_path();

struct SpawnSpec {
  std::vector<std::string> argv;  // argv[0] is looked up on PATH
  EnvList env;                    // added to (or overriding) the current environment, less providers' keys
  std::string cwd;                // empty: inherit
  int stdin_fd = -1, stdout_fd = -1, stderr_fd = -1;  // -1: inherit ours
  bool new_process_group = true;
  bool new_session = false;  // no controlling terminal; also a new process group
  std::string tty;           // with new_session: the terminal to control. The fds must be open on it
  // Also pass on providers' API keys. Only for programs that sign in with them: anything else could
  // leak them. Without this, only the ones in `env` or named in $SERANE_PASS_KEYS are passed on.
  bool keep_keys = false;
};

// The child gets fds 0-2 only (nothing else leaks), default signal handling and
// an empty signal mask. Returns the pid, or -1 with `error` set.
pid_t spawn_child(const SpawnSpec& spec, std::string& error);
// A descriptor that poll() reports readable once our child `pid` exits, or -1
// if there is none (old kernel, no free descriptors, or it has already exited).
int open_exit_fd(pid_t pid);
// pipe() with both ends close-on-exec.
bool make_pipe(int fds[2]);

// Providers' keys and other variables that child processes don't get.
std::vector<std::string> withheld_keys();

// Spawns argv with pipes for stdin/stdout/stderr, in its own process group.
bool spawn_process(const std::vector<std::string>& argv, const EnvList& env, const std::string& cwd,
                   Process& p, std::string& error, bool keep_keys = false);
// Closes stdin, waits up to grace_ms, then SIGTERM, then SIGKILL (whole group).
void terminate_process(Process& p, int grace_ms = 1500);

// Keeps the last N lines a child wrote to stderr (adapters explain failures there).
class StderrTail {
 public:
  static std::shared_ptr<StderrTail> start(int fd, size_t max_lines = 40);
  // If the child has `gone`, waits until its last words are read, which can be after its stdout
  // closes. Not for long, since something it started may still have stderr open.
  std::string text(size_t last_n, bool gone) const;

 private:
  void add(std::string_view line);
  void end();  // stderr has closed

  mutable std::mutex mu_;
  mutable std::condition_variable cv_;
  bool ended_ = false;
  std::deque<std::string> lines_;
  size_t max_ = 40;
};

class RpcPeer {
 public:
  struct Reply {
    bool ok = false;          // true when a result arrived
    json::Value result;
    int code = 0;             // JSON-RPC error code, or 0 for transport problems
    std::string message;      // error message
    json::Value data;         // error data
  };
  using Handler = std::function<void(const json::Value& msg)>;  // requests + notifications

  // Takes ownership of neither fd; the reader runs on a detached thread.
  RpcPeer(int read_fd, int write_fd);
  ~RpcPeer();
  RpcPeer(const RpcPeer&) = delete;
  RpcPeer& operator=(const RpcPeer&) = delete;

  void start(Handler handler, std::function<void()> on_close = {});

  // Sends a request and returns its id; collect the reply with wait().
  int64_t begin(const std::string& method, json::Value params);
  // Waits up to ms (-1 = forever). Returns true when the reply is in `out`.
  bool wait(int64_t id, int ms, Reply& out);
  void forget(int64_t id);
  // begin + wait with a timeout and an optional cancel flag (polled every 50 ms).
  Reply call(const std::string& method, json::Value params, int timeout_ms = -1,
             const std::atomic<bool>* cancel = nullptr);

  void notify(const std::string& method, json::Value params);
  void respond(const json::Value& id, json::Value result);
  void respond_error(const json::Value& id, int code, const std::string& message);
  bool closed() const;

 private:
  struct State;
  void send(const json::Value& msg);
  static void reader(std::shared_ptr<State> st);

  std::shared_ptr<State> st_;
};

// Takes the result or the error of a JSON-RPC response into `reply`.
void read_response(const json::Value& message, RpcPeer::Reply& reply);

}  // namespace ax
