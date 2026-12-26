#include "rpc.hpp"

#include <fcntl.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

#include "provider.hpp"
#include "web.hpp"

extern char** environ;

namespace ax {
namespace {

// Calls visit for each non-empty piece of `text` between any of the separators.
template <class Visit>
void for_each_piece(std::string_view text, std::string_view separators, Visit visit) {
  for (size_t pos = 0; (pos = text.find_first_not_of(separators, pos)) != text.npos;) {
    const size_t end = std::min(text.find_first_of(separators, pos), text.size());
    visit(text.substr(pos, end - pos));
    pos = end;
  }
}

// read() that carries on after a signal.
ssize_t read_some(int fd, char* data, size_t size) {
  for (;;) {
    const ssize_t n = read(fd, data, size);
    if (n >= 0 || errno != EINTR) return n;
  }
}

// Writes all of `data`, unless the other end is gone.
void write_fully(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = write(fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    data.remove_prefix(static_cast<size_t>(n));
  }
}

// Reads `fd` to its end, calling line() for every line, the last one even without a newline.
template <class Line>
void for_each_line(int fd, Line line) {
  std::string pending;  // a line that has arrived only in part
  char chunk[65536];
  for (ssize_t n; (n = read_some(fd, chunk, sizeof chunk)) > 0;) {
    std::string_view rest(chunk, static_cast<size_t>(n));
    for (size_t end; (end = rest.find('\n')) != std::string_view::npos; rest.remove_prefix(end + 1)) {
      if (pending.empty()) {
        line(rest.substr(0, end));
        continue;
      }
      pending += rest.substr(0, end);
      line(std::string_view(pending));
      pending.clear();
    }
    pending += rest;
  }
  if (!pending.empty()) line(std::string_view(pending));
}

bool is_program(const std::string& path) {
  struct stat sb {};
  return stat(path.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) && access(path.c_str(), X_OK) == 0;
}

// `path` moved to $SERANE_STATE_DIR if it is in ~/.serane and that is set, else "".
std::string in_state_dir(const std::string& path) {
  // Set by `serane ssh`, so that nothing is left in the home folder of a server. The folder is still called .serane,
  // which is how path_policy.cpp knows it.
  constexpr std::string_view kState = "~/.serane";
  const char* state = std::getenv("SERANE_STATE_DIR");
  if (!state || *state != '/' || !path.starts_with(kState)) return "";
  if (path.size() != kState.size() && path[kState.size()] != '/') return "";
  return state + path.substr(kState.size());
}

// A $NAME=value entry's name.
std::string_view env_name(std::string_view entry) { return entry.substr(0, entry.find('=')); }

}  // namespace

void block_sigint() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

std::string expand_home(const std::string& path) {
  if (path.empty() || path.front() != '~') return path;
  if (std::string moved = in_state_dir(path); !moved.empty()) return moved;
  const char* home = std::getenv("HOME");
  const bool own_home = path.size() == 1 || path[1] == '/';  // not ~someone
  return home && own_home ? home + path.substr(1) : path;
}

std::string which(const std::string& raw) {
  const std::string cmd = expand_home(raw);
  if (cmd.empty()) return "";
  if (cmd.find('/') != std::string::npos) return access(cmd.c_str(), X_OK) == 0 ? cmd : "";
  const char* path = std::getenv("PATH");
  std::string found;
  for_each_piece(path ? path : "/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin", ":", [&](std::string_view folder) {
    if (!found.empty()) return;
    std::string full = std::string(folder) + "/" + cmd;
    if (is_program(full)) found = std::move(full);
  });
  return found;
}

int open_exit_fd(pid_t pid) {
#if defined(__APPLE__)
  int kq = kqueue();  // pollable itself; not inherited by children
  if (kq < 0) return -1;
  struct kevent ev;
  EV_SET(&ev, pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
  if (kevent(kq, &ev, 1, nullptr, 0, nullptr) == 0) return kq;
  close(kq);
  return -1;
#elif defined(__linux__) && defined(SYS_pidfd_open)
  return static_cast<int>(syscall(SYS_pidfd_open, pid, 0));  // close-on-exec
#else
  (void)pid;
  return -1;
#endif
}

bool make_pipe(int fds[2]) {
#if defined(__linux__)
  return pipe2(fds, O_CLOEXEC) == 0;
#else
  // macOS has no pipe2; spawn_child uses POSIX_SPAWN_CLOEXEC_DEFAULT, so the
  // window between pipe() and fcntl() cannot leak into children.
  if (pipe(fds) != 0) return false;
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  return true;
#endif
}

// Providers' keys that child processes don't get: all but those the user names in
// $SERANE_PASS_KEYS, separated by commas or spaces.
std::vector<std::string> withheld_keys() {
  std::vector<std::string> keys = provider_keys();
  keys.push_back(web_backend().key_env());
  auto withhold = [&keys](std::string_view name) {
    keys.erase(std::remove(keys.begin(), keys.end(), name), keys.end());
  };
  if (const char* allowed = std::getenv("SERANE_PASS_KEYS")) for_each_piece(allowed, ", \t", withhold);
  keys.push_back("SERANE_RELAY");
  return keys;
}

// Ours, without what the child mustn't see or `extra` sets anew, followed by `extra`.
std::vector<std::string> build_env(const EnvList& extra, bool keep_keys) {
  std::set<std::string, std::less<>> withheld, replaced{"SERANE_CALLS"};  // that one was for this process; see calls.hpp
  if (!keep_keys)
    for (std::string& key : withheld_keys()) withheld.insert(std::move(key));
  for (const auto& entry : extra) replaced.insert(entry.first);
  const auto passed_on = [&](std::string_view entry) {
    const std::string_view name = env_name(entry);
    const bool has_value = name.size() < entry.size();
    return !withheld.count(name) && !(has_value && replaced.count(name));
  };

  std::vector<std::string> result;
  for (char** e = environ; e && *e; ++e)
    if (passed_on(*e)) result.emplace_back(*e);
  for (const auto& [name, value] : extra) result.push_back(name + "=" + value);
  return result;
}

std::string own_path() {
  char buf[4096];
#if defined(__APPLE__)
  uint32_t size = sizeof buf;
  return _NSGetExecutablePath(buf, &size) == 0 ? buf : "";
#else
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf);
  return n > 0 && static_cast<size_t>(n) < sizeof buf ? std::string(buf, static_cast<size_t>(n)) : "";
#endif
}

namespace {

// What exec takes: the program, and argument and environment arrays that point into strings held here.
class Command {
 public:
  Command(std::string exe, const SpawnSpec& spec) : exe(std::move(exe)), env_(build_env(spec.env, spec.keep_keys)) {
    for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    for (auto& e : env_) envp.push_back(e.data());
    envp.push_back(nullptr);
  }
  Command(const Command&) = delete;

  const std::string exe;
  std::vector<char*> argv, envp;

 private:
  std::vector<std::string> env_;
};

#if defined(__APPLE__)
// posix_spawn with CLOEXEC_DEFAULT: the child gets exactly fds 0-2, no
// matter what other threads have open, and it is faster than fork().
pid_t start_child(const Command& command, const SpawnSpec& spec, std::string& error) {
  posix_spawn_file_actions_t fa;
  posix_spawnattr_t attr;
  posix_spawn_file_actions_init(&fa);
  posix_spawnattr_init(&attr);
  const int std_fds[3] = {spec.stdin_fd, spec.stdout_fd, spec.stderr_fd};
  for (int i = 0; i < 3; ++i) {
    // A session leader gets its controlling terminal by opening one.
    if (i == 0 && spec.new_session && !spec.tty.empty())
      posix_spawn_file_actions_addopen(&fa, 0, spec.tty.c_str(), O_RDWR, 0);
    else if (std_fds[i] >= 0) posix_spawn_file_actions_adddup2(&fa, std_fds[i], i);
    else posix_spawn_file_actions_addinherit_np(&fa, i);
  }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // _np form also works on macOS < 26
  if (!spec.cwd.empty()) posix_spawn_file_actions_addchdir_np(&fa, spec.cwd.c_str());
#pragma clang diagnostic pop
  short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
  if (spec.new_session) {
    flags |= POSIX_SPAWN_SETSID;
  } else if (spec.new_process_group) {
    flags |= POSIX_SPAWN_SETPGROUP;
    posix_spawnattr_setpgroup(&attr, 0);
  }
  posix_spawnattr_setflags(&attr, flags);
  sigset_t def, none;
  sigemptyset(&def);
  for (const int sig : {SIGINT, SIGPIPE, SIGTERM}) sigaddset(&def, sig);
  posix_spawnattr_setsigdefault(&attr, &def);
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&attr, &none);  // helper threads block SIGINT; children must not
  pid_t pid = -1;
  const int rc = posix_spawn(&pid, command.exe.c_str(), &fa, &attr, command.argv.data(), command.envp.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  if (rc != 0) {
    error = std::string("spawn ") + spec.argv[0] + ": " + std::strerror(rc);
    return -1;
  }
  return pid;
}
#else
// The three functions below run between fork and exec: only what is safe there.
void default_signals() {
  for (const int sig : {SIGINT, SIGPIPE, SIGTERM}) signal(sig, SIG_DFL);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, nullptr);
}

void set_up_fds(const SpawnSpec& spec, long max_fd) {
  const int std_fds[3] = {spec.stdin_fd, spec.stdout_fd, spec.stderr_fd};
  for (int i = 0; i < 3; ++i)
    if (std_fds[i] >= 0) dup2(std_fds[i], i);
  if (spec.new_session && !spec.tty.empty()) ioctl(0, TIOCSCTTY, 0);
  for (long fd = 3; fd < max_fd; ++fd) close(static_cast<int>(fd));
}

[[noreturn]] void exec_in_child(const Command& command, const SpawnSpec& spec, long max_fd) {
  if (spec.new_session) setsid();
  else if (spec.new_process_group) setpgid(0, 0);
  default_signals();
  set_up_fds(spec, max_fd);
  if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) _exit(126);
  execve(command.exe.c_str(), command.argv.data(), command.envp.data());
  _exit(127);
}

pid_t start_child(const Command& command, const SpawnSpec& spec, std::string& error) {
  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
  const pid_t pid = fork();
  if (pid < 0) {
    error = std::string("fork: ") + std::strerror(errno);
    return -1;
  }
  if (pid == 0) exec_in_child(command, spec, max_fd);
  if (spec.new_process_group && !spec.new_session) setpgid(pid, pid);
  return pid;
}
#endif

// Reaps `pid` if it ends within about ms.
bool exited_within(pid_t pid, int ms) {
  for (int waited = 0; waited < ms; waited += 20) {
    int status;
    if (waitpid(pid, &status, WNOHANG) == pid) return true;
    usleep(20000);
  }
  return false;
}

}  // namespace

pid_t spawn_child(const SpawnSpec& spec, std::string& error) {
  if (spec.argv.empty()) {
    error = "empty command";
    return -1;
  }
  std::string exe = which(spec.argv[0]);
  if (exe.empty()) {
    error = "command not found: " + spec.argv[0];
    return -1;
  }
  return start_child(Command(std::move(exe), spec), spec, error);
}

namespace {

// The pipes for a child's stdin, stdout and stderr. Closes what hasn't been taken over.
class StdPipes {
 public:
  StdPipes() = default;
  StdPipes(const StdPipes&) = delete;
  ~StdPipes() {
    for (auto& pipe : fds_)
      for (int fd : pipe)
        if (fd >= 0) close(fd);
  }
  bool open() {
    for (auto& pipe : fds_)
      if (!make_pipe(pipe)) return false;
    return true;
  }
  // The child reads stdin and writes the other two.
  int child_end(int i) const { return fds_[i][i == 0 ? 0 : 1]; }
  int take_parent_end(int i) { return std::exchange(fds_[i][i == 0 ? 1 : 0], -1); }

 private:
  int fds_[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
};

}  // namespace

bool spawn_process(const std::vector<std::string>& argv, const EnvList& env, const std::string& cwd,
                   Process& p, std::string& error, bool keep_keys) {
  StdPipes pipes;
  if (!pipes.open()) {
    error = std::string("pipe: ") + std::strerror(errno);
    return false;
  }
  SpawnSpec spec{argv, env, cwd, pipes.child_end(0), pipes.child_end(1), pipes.child_end(2), true};
  spec.keep_keys = keep_keys;
  const pid_t pid = spawn_child(spec, error);
  if (pid < 0) return false;
  p.pid = pid;
  p.in = pipes.take_parent_end(0);
  p.out = pipes.take_parent_end(1);
  p.err = pipes.take_parent_end(2);
  return true;
}

void terminate_process(Process& p, int grace_ms) {
  // stdout/stderr are left to their reader threads, which close them at EOF.
  if (const int in = std::exchange(p.in, -1); in >= 0) close(in);
  if (p.pid <= 0) return;
  // Each step gives the child a while to end before the next, stronger one.
  const std::pair<int, int> steps[] = {{0, grace_ms}, {SIGTERM, 1000}};
  for (const auto& [sig, ms] : steps) {
    if (sig) kill(-p.pid, sig);
    if (exited_within(p.pid, ms)) {
      p.pid = -1;
      return;
    }
  }
  kill(-p.pid, SIGKILL);
  int status;
  waitpid(p.pid, &status, 0);
  p.pid = -1;
}

void StderrTail::add(std::string_view line) {
  std::lock_guard<std::mutex> g(mu_);
  lines_.emplace_back(line);
  if (lines_.size() > max_) lines_.pop_front();
}

void StderrTail::end() {
  {
    std::lock_guard<std::mutex> g(mu_);
    ended_ = true;
  }
  cv_.notify_all();
}

std::shared_ptr<StderrTail> StderrTail::start(int fd, size_t max_lines) {
  auto tail = std::make_shared<StderrTail>();
  tail->max_ = max_lines;
  std::thread([tail, fd] {
    block_sigint();
    for_each_line(fd, [&](std::string_view line) { tail->add(line); });
    close(fd);
    tail->end();
  }).detach();
  return tail;
}

std::string StderrTail::text(size_t last_n, bool gone) const {
  std::unique_lock<std::mutex> g(mu_);
  if (gone) cv_.wait_for(g, std::chrono::milliseconds(500), [&] { return ended_; });
  std::string out;
  const auto first = lines_.end() - static_cast<std::ptrdiff_t>(std::min(last_n, lines_.size()));
  for (auto it = first; it != lines_.end(); ++it) {
    if (!out.empty()) out += "\n";
    out += *it;
  }
  return out;
}

void read_response(const json::Value& message, RpcPeer::Reply& reply) {
  if (const json::Value* result = message.find("result")) {
    reply.ok = true;
    reply.result = *result;
    return;
  }
  const json::Value& error = message["error"];
  reply.code = static_cast<int>(error["code"].as_num());
  reply.message = error["message"].as_str();
  reply.data = error["data"];
}

struct RpcPeer::State {
  int rfd, wfd;
  std::mutex write_mu;
  std::mutex mu;  // for the rest, up to the handlers
  std::condition_variable cv;
  std::map<int64_t, Reply> done;  // replies not yet collected
  std::set<int64_t> waiting;      // ids we still expect
  int64_t next_id = 1;
  bool closed = false;
  Handler handler;
  std::function<void()> on_close;

  // One line from the peer: a reply to one of our requests, or something for the handler.
  void receive(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    if (line.empty()) return;
    json::Value msg;
    if (!json::try_parse(line, msg) || !msg.is_object()) return;  // ignore non-JSON noise
    const json::Value* id = msg.find("id");
    const bool reply = id && !msg.find("method") && (msg.find("result") || msg.find("error"));
    if (!reply) {
      if (handler) handler(msg);
    } else if (id->is_number()) {
      Reply answer;
      read_response(msg, answer);
      settle(static_cast<int64_t>(id->as_num()), std::move(answer));
    }
  }

  // Replies nobody waits for any more are dropped.
  void settle(int64_t id, Reply reply) {
    std::lock_guard<std::mutex> g(mu);
    if (!waiting.erase(id)) return;
    done[id] = std::move(reply);
    cv.notify_all();
  }

  // The peer has closed its end: nothing more will be answered.
  void close_down() {
    std::lock_guard<std::mutex> g(mu);
    closed = true;
    cv.notify_all();
  }

  // An id for a new request, which is waited for from now on.
  int64_t expect() {
    std::lock_guard<std::mutex> g(mu);
    const int64_t id = next_id++;
    waiting.insert(id);
    return id;
  }

  // As RpcPeer::wait().
  bool collect(int64_t id, int ms, Reply& out) {
    std::unique_lock<std::mutex> lock(mu);
    const auto ready = [&] { return done.count(id) || closed; };
    if (ms < 0) cv.wait(lock, ready);
    else if (!cv.wait_for(lock, std::chrono::milliseconds(ms), ready)) return false;
    if (auto node = done.extract(id)) {
      out = std::move(node.mapped());
    } else {
      out = Reply{};
      out.message = "connection closed";
      waiting.erase(id);
    }
    return true;
  }

  void drop(int64_t id) {
    std::lock_guard<std::mutex> g(mu);
    waiting.erase(id);
    done.erase(id);
  }
};

namespace {

json::Object envelope() { return {{"jsonrpc", "2.0"}}; }

// A request, or without an id a notification.
json::Value method_message(const int64_t* id, const std::string& method, json::Value params) {
  json::Object m = envelope();
  if (id) m.emplace_back("id", *id);
  m.emplace_back("method", method);
  if (!params.is_null()) m.emplace_back("params", std::move(params));
  return json::Value(std::move(m));
}

json::Value answer_message(const json::Value& id, const char* key, json::Value value) {
  json::Object m = envelope();
  m.emplace_back("id", id);
  m.emplace_back(key, std::move(value));
  return json::Value(std::move(m));
}

// The reply for a request that is given up on.
RpcPeer::Reply abandoned(int64_t id, bool cancelled) {
  RpcPeer::Reply r;
  if (cancelled) r.code = -32800;
  r.message = cancelled ? "cancelled" : "timed out";
  r.data = json::Value(id);
  return r;
}

}  // namespace

RpcPeer::RpcPeer(int read_fd, int write_fd) : st_(std::make_shared<State>()) {
  st_->rfd = read_fd;
  st_->wfd = write_fd;
}

RpcPeer::~RpcPeer() = default;

void RpcPeer::start(Handler handler, std::function<void()> on_close) {
  st_->handler = std::move(handler);
  st_->on_close = std::move(on_close);
  std::thread(reader, st_).detach();
}

void RpcPeer::reader(std::shared_ptr<State> st) {
  block_sigint();
  for_each_line(st->rfd, [&](std::string_view line) { st->receive(line); });
  if (st->rfd > STDERR_FILENO) close(st->rfd);
  st->close_down();
  if (st->on_close) st->on_close();
}

void RpcPeer::send(const json::Value& msg) {
  const std::string line = msg.dump() + '\n';
  std::lock_guard<std::mutex> g(st_->write_mu);
  write_fully(st_->wfd, line);  // if the peer is gone, the reader will notice EOF
}

int64_t RpcPeer::begin(const std::string& method, json::Value params) {
  const int64_t id = st_->expect();
  send(method_message(&id, method, std::move(params)));
  return id;
}

bool RpcPeer::wait(int64_t id, int ms, Reply& out) { return st_->collect(id, ms, out); }

void RpcPeer::forget(int64_t id) { st_->drop(id); }

RpcPeer::Reply RpcPeer::call(const std::string& method, json::Value params, int timeout_ms,
                             const std::atomic<bool>* cancel) {
  using Clock = std::chrono::steady_clock;
  const int64_t id = begin(method, std::move(params));
  const auto start = Clock::now();
  const auto late = [&] { return timeout_ms >= 0 && Clock::now() - start > std::chrono::milliseconds(timeout_ms); };
  for (Reply reply;;) {
    if (wait(id, 50, reply)) return reply;
    const bool cancelled = cancel && cancel->load();
    if (cancelled || late()) {
      forget(id);
      return abandoned(id, cancelled);
    }
  }
}

void RpcPeer::notify(const std::string& method, json::Value params) {
  send(method_message(nullptr, method, std::move(params)));
}

void RpcPeer::respond(const json::Value& id, json::Value result) {
  send(answer_message(id, "result", std::move(result)));
}

void RpcPeer::respond_error(const json::Value& id, int code, const std::string& message) {
  send(answer_message(id, "error", json::Value(json::Object{{"code", code}, {"message", message}})));
}

bool RpcPeer::closed() const {
  std::lock_guard<std::mutex> g(st_->mu);
  return st_->closed;
}

}  // namespace ax
