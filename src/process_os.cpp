// System calls behind the process tool, and reading its input.
#include "process_internal.hpp"

namespace ax {

namespace process_detail {

bool write_fd(int fd, std::string_view s) {
  while (!s.empty()) {
    const ssize_t n = write(fd, s.data(), s.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    s.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

// Processes in a session. Whatever process group they are in, they share its id.
std::vector<pid_t> session_members(pid_t session) {
  std::vector<pid_t> out;
  auto check = [&](pid_t pid) {
    if (pid > 0 && pid != getpid() && getsid(pid) == session) out.push_back(pid);
  };
#if defined(__APPLE__)
  std::vector<pid_t> all(static_cast<size_t>(std::max(proc_listallpids(nullptr, 0), 0)) + 256);
  const int n = proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
  for (int i = 0; i < n; ++i) check(all[static_cast<size_t>(i)]);
#else
  if (DIR* d = opendir("/proc")) {
    while (const dirent* e = readdir(d)) check(static_cast<pid_t>(std::atol(e->d_name)));
    closedir(d);
  }
#endif
  return out;
}

void kill_session(pid_t session, int sig) {
  // The leader first, so a shell can't start the next command when its current one dies.
  kill(session, sig);
  for (pid_t pid : session_members(session))
    if (pid != session) kill(pid, sig);
}

// Whether the child has exited, without reaping it.
bool has_exited(pid_t pid, bool block, int& code) {
  siginfo_t si{};
  int rc;
  do rc = waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOWAIT | (block ? 0 : WNOHANG));
  while (rc < 0 && errno == EINTR);
  if (rc == 0 && si.si_pid == 0) return false;
  code = rc < 0 ? 127 : si.si_code == CLD_EXITED ? si.si_status : 128 + si.si_status;
  return true;
}

// A terminal: our end, and the program's end with its path. False on failure.
bool open_terminal(int& master, int& slave, std::string& path) {
  master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) return false;
  char name[256];
  if (grantpt(master) == 0 && unlockpt(master) == 0 && ptsname_r(master, name, sizeof name) == 0) {
    fcntl(master, F_SETFD, FD_CLOEXEC);
    slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave >= 0) {
      winsize ws{};
      ws.ws_row = 40;
      ws.ws_col = 120;
      ioctl(slave, TIOCSWINSZ, &ws);
      path = name;
      return true;
    }
  }
  close(master);
  return false;
}

// Parameters. Each returns false with `e` set if the value has the wrong type.
bool get_wait(const Value& in, long fallback, long& out, ToolResult& e) {
  const Value* v = in.find("wait_ms");
  out = fallback;
  if (!v || v->is_null()) return true;
  if (!v->is_number() || !std::isfinite(v->as_num())) {
    e = err("parameter 'wait_ms' must be a number");
    return false;
  }
  out = static_cast<long>(std::clamp(v->as_num(), 0.0, static_cast<double>(kMaxWaitMs)));
  return true;
}

bool get_flag(const Value& in, const char* key, bool& out, ToolResult& e) {
  const Value* v = in.find(key);
  out = false;
  if (!v || v->is_null()) return true;
  if (!v->is_bool()) {
    e = err(std::string("parameter '") + key + "' must be true or false");
    return false;
  }
  out = v->as_bool();
  return true;
}

int get_id(const Value& in) {
  const double id = in["id"].as_num(0);
  return id >= 1 && id <= 1e9 && id == std::floor(id) ? static_cast<int>(id) : 0;
}

std::string short_command(const std::string& cmd) {
  std::string s = cmd.substr(0, cmd.find('\n'));
  if (s.size() > 80) {
    s.resize(80);
    s.resize(s.size() - unfinished_utf8(s));
  }
  return s.size() < cmd.size() ? s + "…" : s;
}

}  // namespace process_detail

}  // namespace ax
