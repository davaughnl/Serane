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
#include <thread>

#include "provider.hpp"
#include "web.hpp"

extern char** environ;

namespace ax {

// ---------------------------------------------------------------- processes

void block_sigint() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

std::string expand_home(const std::string& path) {
  if (path.empty() || path[0] != '~') return path;
  // Set by `pikachu ssh`, so that nothing is left in the home folder of a server. The folder is still called .pikachu,
  // which is how path_policy.cpp knows it.
  constexpr std::string_view kState = "~/.pikachu";
  if (const char* state = std::getenv("PIKACHU_STATE_DIR"); state && *state == '/' && path.starts_with(kState) &&
      (path.size() == kState.size() || path[kState.size()] == '/'))
    return state + path.substr(kState.size());
  const char* home = std::getenv("HOME");
  if (!home) return path;
  if (path.size() == 1) return home;
  if (path[1] == '/') return std::string(home) + path.substr(1);
  return path;
}

std::string which(const std::string& raw) {
  std::string cmd = expand_home(raw);
  if (cmd.empty()) return "";
  if (cmd.find('/') != std::string::npos) return access(cmd.c_str(), X_OK) == 0 ? cmd : "";
  const char* path = std::getenv("PATH");
  std::string p = path ? path : "/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin";
  size_t start = 0;
  while (start <= p.size()) {
    size_t end = p.find(':', start);
    if (end == std::string::npos) end = p.size();
    std::string dir = p.substr(start, end - start);
    if (!dir.empty()) {
      std::string full = dir + "/" + cmd;
      struct stat sb {};
      if (stat(full.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) && access(full.c_str(), X_OK) == 0) return full;
    }
    start = end + 1;
  }
  return "";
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
// $PIKACHU_PASS_KEYS, separated by commas or spaces.
std::vector<std::string> withheld_keys() {
  std::vector<std::string> keys = provider_keys();
  keys.push_back(web_backend().key_env());
  const char* allowed = std::getenv("PIKACHU_PASS_KEYS");
  const std::string list = allowed ? allowed : "";
  for (size_t pos = 0; (pos = list.find_first_not_of(", \t", pos)) != std::string::npos;) {
    const size_t end = std::min(list.find_first_of(", \t", pos), list.size());
    keys.erase(std::remove(keys.begin(), keys.end(), list.substr(pos, end - pos)), keys.end());
    pos = end;
  }
  keys.push_back("PIKACHU_RELAY");
  return keys;
}

std::vector<std::string> build_env(const EnvList& extra, bool keep_keys) {
  const std::vector<std::string> withheld = keep_keys ? std::vector<std::string>() : withheld_keys();
  std::vector<std::string> envs;
  for (char** e = environ; e && *e; ++e) {
    std::string kv = *e;
    if (kv.rfind("PIKACHU_CALLS=", 0) == 0) continue;  // it was for this process; see calls.hpp
    if (std::find(withheld.begin(), withheld.end(), kv.substr(0, kv.find('='))) != withheld.end()) continue;
    bool overridden = false;
    for (const auto& [k, v] : extra)
      if (kv.compare(0, k.size() + 1, k + "=") == 0) overridden = true;
    if (!overridden) envs.push_back(kv);
  }
  for (const auto& [k, v] : extra) envs.push_back(k + "=" + v);
  return envs;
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
  std::vector<std::string> envs = build_env(spec.env, spec.keep_keys);
  std::vector<char*> cargv, cenv;
  for (const auto& a : spec.argv) cargv.push_back(const_cast<char*>(a.c_str()));
  cargv.push_back(nullptr);
  for (auto& e : envs) cenv.push_back(e.data());
  cenv.push_back(nullptr);
  const int std_fds[3] = {spec.stdin_fd, spec.stdout_fd, spec.stderr_fd};

#if defined(__APPLE__)
  // posix_spawn with CLOEXEC_DEFAULT: the child gets exactly fds 0-2, no
  // matter what other threads have open, and it is faster than fork().
  posix_spawn_file_actions_t fa;
  posix_spawnattr_t attr;
  posix_spawn_file_actions_init(&fa);
  posix_spawnattr_init(&attr);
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
  sigaddset(&def, SIGINT);
  sigaddset(&def, SIGPIPE);
  sigaddset(&def, SIGTERM);
  posix_spawnattr_setsigdefault(&attr, &def);
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&attr, &none);  // helper threads block SIGINT; children must not
  pid_t pid = -1;
  int rc = posix_spawn(&pid, exe.c_str(), &fa, &attr, cargv.data(), cenv.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  if (rc != 0) {
    error = std::string("spawn ") + spec.argv[0] + ": " + std::strerror(rc);
    return -1;
  }
  return pid;
#else
  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
  pid_t pid = fork();
  if (pid < 0) {
    error = std::string("fork: ") + std::strerror(errno);
    return -1;
  }
  if (pid == 0) {
    if (spec.new_session) setsid();
    else if (spec.new_process_group) setpgid(0, 0);
    signal(SIGINT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    for (int i = 0; i < 3; ++i)
      if (std_fds[i] >= 0) dup2(std_fds[i], i);
    if (spec.new_session && !spec.tty.empty()) ioctl(0, TIOCSCTTY, 0);
    for (long fd = 3; fd < max_fd; ++fd) close(static_cast<int>(fd));
    if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) _exit(126);
    execve(exe.c_str(), cargv.data(), cenv.data());
    _exit(127);
  }
  if (spec.new_process_group && !spec.new_session) setpgid(pid, pid);
  return pid;
#endif
}

bool spawn_process(const std::vector<std::string>& argv, const EnvList& env, const std::string& cwd,
                   Process& p, std::string& error, bool keep_keys) {
  int in[2], out[2], err[2];
  if (!make_pipe(in) || !make_pipe(out) || !make_pipe(err)) {
    error = std::string("pipe: ") + std::strerror(errno);
    return false;
  }
  SpawnSpec spec{argv, env, cwd, in[0], out[1], err[1], true};
  spec.keep_keys = keep_keys;
  pid_t pid = spawn_child(spec, error);
  close(in[0]);
  close(out[1]);
  close(err[1]);
  if (pid < 0) {
    close(in[1]);
    close(out[0]);
    close(err[0]);
    return false;
  }
  p.pid = pid;
  p.in = in[1];
  p.out = out[0];
  p.err = err[0];
  return true;
}

void terminate_process(Process& p, int grace_ms) {
  if (p.in >= 0) close(p.in);
  p.in = -1;
  if (p.pid > 0) {
    auto reaped = [&] {
      int st;
      return waitpid(p.pid, &st, WNOHANG) == p.pid;
    };
    bool done = false;
    for (int waited = 0; waited < grace_ms && !(done = reaped()); waited += 20) usleep(20000);
    if (!done) {
      kill(-p.pid, SIGTERM);
      for (int waited = 0; waited < 1000 && !(done = reaped()); waited += 20) usleep(20000);
    }
    if (!done) {
      kill(-p.pid, SIGKILL);
      int st;
      waitpid(p.pid, &st, 0);
    }
    p.pid = -1;
  }
  // stdout/stderr are left to their reader threads, which close them at EOF.
}

std::shared_ptr<StderrTail> StderrTail::start(int fd, size_t max_lines) {
  auto t = std::make_shared<StderrTail>();
  t->max_ = max_lines;
  std::thread([t, fd] {
    block_sigint();
    std::string buf;
    char chunk[4096];
    for (;;) {
      ssize_t r = read(fd, chunk, sizeof chunk);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break;
      buf.append(chunk, static_cast<size_t>(r));
      size_t nl;
      while ((nl = buf.find('\n')) != std::string::npos) {
        std::lock_guard<std::mutex> g(t->mu_);
        t->lines_.push_back(buf.substr(0, nl));
        if (t->lines_.size() > t->max_) t->lines_.pop_front();
        buf.erase(0, nl + 1);
      }
    }
    close(fd);
    {
      std::lock_guard<std::mutex> g(t->mu_);
      if (!buf.empty()) t->lines_.push_back(buf);  // it needn't end its last line
      if (t->lines_.size() > t->max_) t->lines_.pop_front();
      t->ended_ = true;
    }
    t->cv_.notify_all();
  }).detach();
  return t;
}

std::string StderrTail::text(size_t last_n, bool gone) const {
  std::unique_lock<std::mutex> g(mu_);
  if (gone) cv_.wait_for(g, std::chrono::milliseconds(500), [&] { return ended_; });
  std::string out;
  size_t start = lines_.size() > last_n ? lines_.size() - last_n : 0;
  for (size_t i = start; i < lines_.size(); ++i) {
    if (!out.empty()) out += "\n";
    out += lines_[i];
  }
  return out;
}

// ---------------------------------------------------------------- JSON-RPC

struct RpcPeer::State {
  int rfd, wfd;
  std::mutex write_mu;
  std::mutex mu;
  std::condition_variable cv;
  std::map<int64_t, std::shared_ptr<Reply>> done;  // replies not yet collected
  std::map<int64_t, bool> waiting;                 // ids we still expect
  int64_t next_id = 1;
  bool closed = false;
  Handler handler;
  std::function<void()> on_close;
};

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
  std::string buf;
  char chunk[65536];
  auto dispatch = [&](std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    if (line.empty()) return;
    json::Value msg;
    if (!json::try_parse(line, msg) || !msg.is_object()) return;  // ignore non-JSON noise
    const json::Value* id = msg.find("id");
    bool is_response = id && !msg.find("method") && (msg.find("result") || msg.find("error"));
    if (is_response) {
      if (!id->is_number()) return;
      auto rid = static_cast<int64_t>(id->as_num());
      auto r = std::make_shared<Reply>();
      if (const json::Value* res = msg.find("result")) {
        r->ok = true;
        r->result = *res;
      } else {
        const json::Value& e = msg["error"];
        r->code = static_cast<int>(e["code"].as_num());
        r->message = e["message"].as_str();
        r->data = e["data"];
      }
      std::lock_guard<std::mutex> g(st->mu);
      if (st->waiting.erase(rid)) {
        st->done[rid] = std::move(r);
        st->cv.notify_all();
      }
      return;
    }
    if (st->handler) st->handler(msg);
  };
  for (;;) {
    ssize_t r = read(st->rfd, chunk, sizeof chunk);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    buf.append(chunk, static_cast<size_t>(r));
    size_t start = 0, nl;
    while ((nl = buf.find('\n', start)) != std::string::npos) {
      dispatch(std::string_view(buf).substr(start, nl - start));
      start = nl + 1;
    }
    buf.erase(0, start);
  }
  if (!buf.empty()) dispatch(buf);
  if (st->rfd > STDERR_FILENO) close(st->rfd);
  {
    std::lock_guard<std::mutex> g(st->mu);
    st->closed = true;
    st->cv.notify_all();
  }
  if (st->on_close) st->on_close();
}

void RpcPeer::send(const json::Value& msg) {
  std::string line = msg.dump();
  line.push_back('\n');
  std::lock_guard<std::mutex> g(st_->write_mu);
  const char* p = line.data();
  size_t left = line.size();
  while (left > 0) {
    ssize_t w = write(st_->wfd, p, left);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return;  // peer gone; the reader will notice EOF
    p += w;
    left -= static_cast<size_t>(w);
  }
}

int64_t RpcPeer::begin(const std::string& method, json::Value params) {
  int64_t id;
  {
    std::lock_guard<std::mutex> g(st_->mu);
    id = st_->next_id++;
    st_->waiting[id] = true;
  }
  json::Object m{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
  if (!params.is_null()) m.emplace_back("params", std::move(params));
  send(json::Value(std::move(m)));
  return id;
}

bool RpcPeer::wait(int64_t id, int ms, Reply& out) {
  std::unique_lock<std::mutex> lk(st_->mu);
  auto ready = [&] { return st_->done.count(id) || st_->closed; };
  if (ms < 0) st_->cv.wait(lk, ready);
  else if (!st_->cv.wait_for(lk, std::chrono::milliseconds(ms), ready)) return false;
  auto it = st_->done.find(id);
  if (it != st_->done.end()) {
    out = std::move(*it->second);
    st_->done.erase(it);
  } else {
    out = Reply{};
    out.message = "connection closed";
    st_->waiting.erase(id);
  }
  return true;
}

void RpcPeer::forget(int64_t id) {
  std::lock_guard<std::mutex> g(st_->mu);
  st_->waiting.erase(id);
  st_->done.erase(id);
}

RpcPeer::Reply RpcPeer::call(const std::string& method, json::Value params, int timeout_ms,
                             const std::atomic<bool>* cancel) {
  int64_t id = begin(method, std::move(params));
  Reply r;
  auto start = std::chrono::steady_clock::now();
  for (;;) {
    if (wait(id, 50, r)) return r;
    if (cancel && cancel->load()) {
      forget(id);
      r = Reply{};
      r.code = -32800;
      r.message = "cancelled";
      r.data = json::Value(id);
      return r;
    }
    if (timeout_ms >= 0 &&
        std::chrono::steady_clock::now() - start > std::chrono::milliseconds(timeout_ms)) {
      forget(id);
      r = Reply{};
      r.message = "timed out";
      r.data = json::Value(id);
      return r;
    }
  }
}

void RpcPeer::notify(const std::string& method, json::Value params) {
  json::Object m{{"jsonrpc", "2.0"}, {"method", method}};
  if (!params.is_null()) m.emplace_back("params", std::move(params));
  send(json::Value(std::move(m)));
}

void RpcPeer::respond(const json::Value& id, json::Value result) {
  send(json::Value(json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}));
}

void RpcPeer::respond_error(const json::Value& id, int code, const std::string& message) {
  send(json::Value(json::Object{
      {"jsonrpc", "2.0"},
      {"id", id},
      {"error", json::Value(json::Object{{"code", code}, {"message", message}})},
  }));
}

bool RpcPeer::closed() const {
  std::lock_guard<std::mutex> g(st_->mu);
  return st_->closed;
}

}  // namespace ax
