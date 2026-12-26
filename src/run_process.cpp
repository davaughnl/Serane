// Spawns in its own process group, so timeout and cancel can kill the whole tree.
#include "run_process.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <string>
#include <string_view>

namespace ax {
namespace {

constexpr size_t kHalf = 2 << 20;  // bytes kept from a command's start, and as many from its end

// Keeps the start and the end of what a command prints, unless a sink takes it all.
class Capture {
 public:
  Capture(ProcResult& result, const OutputSink& sink) : result_(result), sink_(sink) {}

  bool stopped() const { return stopped_; }  // by the sink

  // Reads what is there, at most about 1 MB so that the caller can check the time between. Returns the last read() result: 0 once every writer has closed.
  ssize_t drain(int fd) {
    for (size_t got = 0;;) {
      const ssize_t r = read(fd, buffer_, sizeof buffer_);
      if (r <= 0 || !add({buffer_, static_cast<size_t>(r)})) return r;
      got += static_cast<size_t>(r);
      if (got >= 1 << 20) return r;  // a program that never stops printing would otherwise never time out
    }
  }

  void finish() {
    trim_tail(0);
    result_.output += tail_;
  }

 private:
  bool add(std::string_view chunk) {
    if (sink_) {
      stopped_ = !sink_(chunk);
      return !stopped_;
    }
    const size_t head = std::min(chunk.size(), kHalf - result_.output.size());
    result_.output.append(chunk.substr(0, head));
    tail_.append(chunk.substr(head));
    trim_tail(1 << 20);  // trimmed in large steps
    return true;
  }

  void trim_tail(size_t slack) {
    if (tail_.size() <= kHalf + slack) return;
    result_.dropped += tail_.size() - kHalf;
    tail_.erase(0, tail_.size() - kHalf);
  }

  ProcResult& result_;
  const OutputSink& sink_;
  std::string tail_;  // what follows the start; only its last half is kept
  bool stopped_ = false;
  char buffer_[16384];
};

// A spawned child, waited for so that its exit, a timeout and a cancel are all noticed promptly.
class Child {
 public:
  Child(pid_t pid, long timeout_ms, const std::atomic<bool>* cancel)
      : pid_(pid), timeout_ms_(timeout_ms), cancel_(cancel), exit_{open_exit_fd(pid), POLLIN, 0} {}
  ~Child() {
    if (exit_.fd >= 0) close(exit_.fd);
  }
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;

  bool reaped() const { return reaped_; }
  int code() const { return WIFEXITED(status_) ? WEXITSTATUS(status_) : 128 + (WIFSIGNALED(status_) ? WTERMSIG(status_) : 0); }
  void kill_group() const { kill(-pid_, SIGKILL); }
  bool overdue() const {
    const auto elapsed = std::chrono::steady_clock::now() - start_;
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() > timeout_ms_;
  }
  bool cancelled() const { return cancel_ && cancel_->load(); }

  // Waits up to 50 ms for output or the exit. Wakes when the child exits instead of finding out on a timer:
  // it closes its output slightly before it can be reaped, so a timer would delay most calls.
  void wait_for_output(pollfd (&fds)[2]) {
    fds[1] = exit_;  // poll() ignores an fd of -1
    poll(fds, 2, wait_ms(50));
    exit_.revents = fds[1].revents;
  }

  bool reap() {
    // The exit event can arrive just before the child can be reaped, so block for it then.
    const int flags = (exit_.revents & POLLIN) ? 0 : WNOHANG;
    pid_t w;
    do w = waitpid(pid_, &status_, flags);
    while (w < 0 && errno == EINTR);
    if (w < 0) status_ = 127 << 8;  // status lost (SIGCHLD ignored by our parent): not a success
    reaped_ = w != 0;
    return reaped_;
  }

  // Output is closed but the child may still run: keep honoring timeout and cancel.
  void wait_out(ProcResult& result) {
    backoff_ms_ = 1;
    while (!reap()) {
      if (!result.timed_out && overdue()) result.timed_out = true;
      if (!result.interrupted && cancelled()) result.interrupted = true;
      if (result.timed_out || result.interrupted) kill_group();
      poll(&exit_, 1, wait_ms(20));
    }
  }

 private:
  // Without an exit fd: 1, 2, 4... up to the usual wait.
  int wait_ms(int max_ms) {
    if (exit_.fd >= 0) return max_ms;
    const int ms = std::min(backoff_ms_, max_ms);
    backoff_ms_ = std::min(backoff_ms_ * 2, 50);
    return ms;
  }

  const pid_t pid_;
  const long timeout_ms_;
  const std::atomic<bool>* cancel_;
  pollfd exit_;
  const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
  int backoff_ms_ = 1, status_ = 0;
  bool reaped_ = false;
};

// Reads until the output closes, the child exits, or it has to be stopped.
void follow(Child& child, int out, Capture& capture, ProcResult& result) {
  for (;;) {
    pollfd fds[2] = {{out, POLLIN, 0}, {}};
    child.wait_for_output(fds);
    const ssize_t r = capture.drain(out);
    if (capture.stopped() || r == 0) return;
    if (child.reap()) {
      // Background jobs may still hold the pipe: drain what is buffered instead of waiting for EOF.
      poll(fds, 1, 20);
      capture.drain(out);
      return;
    }
    if (child.cancelled()) {
      result.interrupted = true;
      return;
    }
    if (child.overdue()) {
      result.timed_out = true;
      return;
    }
  }
}

// Starts the program with its output in a pipe, and returns the pid and the end to read, or -1.
pid_t start(SpawnSpec spec, int stdin_fd, int stderr_fd, int& out, std::string& error) {
  int fds[2];
  if (!make_pipe(fds)) {
    error = "pipe() failed";
    return -1;
  }
  const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  spec.stdin_fd = stdin_fd >= 0 ? stdin_fd : devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = stderr_fd >= 0 ? stderr_fd : fds[1];
  const pid_t pid = spawn_child(spec, error);
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    if (error.empty()) error = "spawn failed";
    return -1;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
  out = fds[0];
  return pid;
}

}  // namespace

ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel, const EnvList& env, const OutputSink& sink,
                       bool new_session, int stdin_fd, int stderr_fd) {
  ProcResult res;
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.cwd = cwd;
  spec.new_session = new_session;
  int out = -1;
  const pid_t pid = start(spec, stdin_fd, stderr_fd, out, res.spawn_error);
  if (pid < 0) return res;

  Capture capture(res, sink);
  Child child(pid, timeout_ms, cancel);
  follow(child, out, capture, res);
  close(out);
  if (!child.reaped()) {
    if (res.timed_out || res.interrupted || capture.stopped()) child.kill_group();
    child.wait_out(res);
  }
  capture.finish();
  res.code = child.code();
  return res;
}

}  // namespace ax
