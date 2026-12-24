// Running a program to completion and capturing its output.
#include "run_process.hpp"
#include "rpc.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr size_t kMaxCapture = 4 << 20;  // bytes kept from a command: half from the start, half from the end

}  // namespace

ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel_flag, const EnvList& env, const OutputSink& sink,
                       bool new_session, int stdin_fd, int stderr_fd) {
  static const std::atomic<bool> never{false};
  const std::atomic<bool>& cancel = cancel_flag ? *cancel_flag : never;
  ProcResult res;
  int fds[2];
  if (!make_pipe(fds)) {
    res.spawn_error = "pipe() failed";
    return res;
  }
  int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.cwd = cwd;
  spec.stdin_fd = stdin_fd >= 0 ? stdin_fd : devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = stderr_fd >= 0 ? stderr_fd : fds[1];
  spec.new_session = new_session;
  pid_t pid = spawn_child(spec, res.spawn_error);  // own process group: we kill the whole tree
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    if (res.spawn_error.empty()) res.spawn_error = "spawn failed";
    return res;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

  std::string& out = res.output;  // the first half of the limit
  std::string tail;               // what follows; only its last half-limit bytes are kept
  constexpr size_t kHalf = kMaxCapture / 2;
  bool stopped = false;  // by the sink
  auto start = std::chrono::steady_clock::now();
  bool exited = false;
  int status = 0;
  char buf[16384];

  // Wake when the child exits instead of finding out on a timer: it closes its
  // output slightly before it can be reaped, so a timer would delay most calls.
  pollfd exit_pfd{open_exit_fd(pid), POLLIN, 0};  // poll() ignores an fd of -1
  int backoff_ms = 1;                             // without an exit fd: 1, 2, 4... up to the usual wait
  auto wait_ms = [&](int max_ms) {
    if (exit_pfd.fd >= 0) return max_ms;
    int ms = std::min(backoff_ms, max_ms);
    backoff_ms = std::min(backoff_ms * 2, 50);
    return ms;
  };
  auto reap = [&] {
    // The exit event can arrive just before the child can be reaped, so wait for it then.
    const int flags = (exit_pfd.revents & POLLIN) ? 0 : WNOHANG;
    pid_t w;
    do w = waitpid(pid, &status, flags);
    while (w < 0 && errno == EINTR);
    if (w < 0) status = 127 << 8;  // status lost (SIGCHLD ignored by our parent): not a success
    return w != 0;
  };

  auto drain = [&] {
    for (;;) {
      ssize_t r = read(fds[0], buf, sizeof buf);
      if (r <= 0) return r;
      const size_t n = static_cast<size_t>(r);
      if (sink) {
        if (!sink(std::string_view(buf, n))) {
          stopped = true;
          return r;
        }
        continue;
      }
      const size_t take = std::min(n, kHalf - out.size());
      out.append(buf, take);
      tail.append(buf + take, n - take);
      if (tail.size() > kHalf + (1 << 20)) {
        res.dropped += tail.size() - kHalf;
        tail.erase(0, tail.size() - kHalf);
      }
    }
  };

  for (;;) {
    pollfd pfds[2] = {{fds[0], POLLIN, 0}, exit_pfd};
    poll(pfds, 2, wait_ms(50));
    exit_pfd.revents = pfds[1].revents;
    ssize_t r = drain();
    if (stopped) break;
    if (r == 0) break;  // EOF: every writer closed
    if (reap()) {
      // Child exited; background jobs may still hold the pipe, so drain what
      // is buffered and stop instead of waiting for EOF.
      exited = true;
      poll(pfds, 1, 20);
      drain();
      break;
    }
    if (cancel.load()) { res.interrupted = true; break; }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (ms > timeout_ms) { res.timed_out = true; break; }
  }
  close(fds[0]);
  if (!exited) {
    if (res.timed_out || res.interrupted || stopped) kill(-pid, SIGKILL);
    // Output closed but the child may still run; keep honoring timeout/cancel.
    backoff_ms = 1;
    while (!reap()) {
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      if (!res.timed_out && ms > timeout_ms) res.timed_out = true;
      if (!res.interrupted && cancel.load()) res.interrupted = true;
      if (res.timed_out || res.interrupted) kill(-pid, SIGKILL);
      poll(&exit_pfd, 1, wait_ms(20));
    }
  }
  if (exit_pfd.fd >= 0) close(exit_pfd.fd);
  if (tail.size() > kHalf) {
    res.dropped += tail.size() - kHalf;
    tail.erase(0, tail.size() - kHalf);
  }
  out += tail;
  res.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  return res;
}

}  // namespace ax
