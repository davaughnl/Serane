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

namespace ax {
namespace {

constexpr size_t kHalf = 2 << 20;  // bytes kept from a command's start, and as many from its end

}  // namespace

ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel, const EnvList& env, const OutputSink& sink,
                       bool new_session, int stdin_fd, int stderr_fd) {
  ProcResult res;
  int fds[2];
  if (!make_pipe(fds)) {
    res.spawn_error = "pipe() failed";
    return res;
  }
  const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.cwd = cwd;
  spec.stdin_fd = stdin_fd >= 0 ? stdin_fd : devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = stderr_fd >= 0 ? stderr_fd : fds[1];
  spec.new_session = new_session;
  const pid_t pid = spawn_child(spec, res.spawn_error);
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    if (res.spawn_error.empty()) res.spawn_error = "spawn failed";
    return res;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

  std::string& out = res.output;  // the first half
  std::string tail;               // what follows; only its last half is kept
  auto trim_tail = [&](size_t slack) {
    if (tail.size() <= kHalf + slack) return;
    res.dropped += tail.size() - kHalf;
    tail.erase(0, tail.size() - kHalf);
  };
  bool stopped = false;  // by the sink
  bool exited = false;
  int status = 0;
  char buf[16384];
  const auto start = std::chrono::steady_clock::now();
  auto overdue = [&] {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() > timeout_ms;
  };
  auto cancelled = [&] { return cancel && cancel->load(); };

  // Wake when the child exits instead of finding out on a timer: it closes its output slightly before
  // it can be reaped, so a timer would delay most calls.
  pollfd exit_pfd{open_exit_fd(pid), POLLIN, 0};  // poll() ignores an fd of -1
  int backoff_ms = 1;                             // without an exit fd: 1, 2, 4... up to the usual wait
  auto wait_ms = [&](int max_ms) {
    if (exit_pfd.fd >= 0) return max_ms;
    const int ms = std::min(backoff_ms, max_ms);
    backoff_ms = std::min(backoff_ms * 2, 50);
    return ms;
  };
  auto reap = [&] {
    // The exit event can arrive just before the child can be reaped, so block for it then.
    const int flags = (exit_pfd.revents & POLLIN) ? 0 : WNOHANG;
    pid_t w;
    do w = waitpid(pid, &status, flags);
    while (w < 0 && errno == EINTR);
    if (w < 0) status = 127 << 8;  // status lost (SIGCHLD ignored by our parent): not a success
    return w != 0;
  };
  // Returns the last read() result: 0 once every writer has closed.
  auto drain = [&] {
    for (;;) {
      const ssize_t r = read(fds[0], buf, sizeof buf);
      if (r <= 0) return r;
      const size_t n = static_cast<size_t>(r);
      if (sink) {
        if (sink(std::string_view(buf, n))) continue;
        stopped = true;
        return r;
      }
      const size_t head = std::min(n, kHalf - out.size());
      out.append(buf, head);
      tail.append(buf + head, n - head);
      trim_tail(1 << 20);  // trimmed in large steps
    }
  };

  for (;;) {
    pollfd pfds[2] = {{fds[0], POLLIN, 0}, exit_pfd};
    poll(pfds, 2, wait_ms(50));
    exit_pfd.revents = pfds[1].revents;
    const ssize_t r = drain();
    if (stopped || r == 0) break;
    if (reap()) {
      // Background jobs may still hold the pipe: drain what is buffered instead of waiting for EOF.
      exited = true;
      poll(pfds, 1, 20);
      drain();
      break;
    }
    if (cancelled()) { res.interrupted = true; break; }
    if (overdue()) { res.timed_out = true; break; }
  }
  close(fds[0]);
  if (!exited) {
    if (res.timed_out || res.interrupted || stopped) kill(-pid, SIGKILL);
    // Output is closed but the child may still run: keep honoring timeout and cancel.
    backoff_ms = 1;
    while (!reap()) {
      if (!res.timed_out && overdue()) res.timed_out = true;
      if (!res.interrupted && cancelled()) res.interrupted = true;
      if (res.timed_out || res.interrupted) kill(-pid, SIGKILL);
      poll(&exit_pfd, 1, wait_ms(20));
    }
  }
  if (exit_pfd.fd >= 0) close(exit_pfd.fd);
  trim_tail(0);
  out += tail;
  res.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  return res;
}

}  // namespace ax
