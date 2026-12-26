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

namespace {

// Calls `each` with the id of every process there is.
template <class Each>
void for_each_pid(Each each) {
#if defined(__APPLE__)
  std::vector<pid_t> all(static_cast<size_t>(std::max(proc_listallpids(nullptr, 0), 0)) + 256);
  const int n = proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
  for (int i = 0; i < n; ++i) each(all[static_cast<size_t>(i)]);
#else
  DIR* proc = opendir("/proc");
  if (!proc) return;
  while (const dirent* entry = readdir(proc)) each(static_cast<pid_t>(std::atol(entry->d_name)));
  closedir(proc);
#endif
}

// The path of the program's end of the terminal `master`, unlocked for use, or "".
std::string terminal_name(int master) {
  char name[256];
  const bool usable = grantpt(master) == 0 && unlockpt(master) == 0 && ptsname_r(master, name, sizeof name) == 0;
  return usable ? name : "";
}

}  // namespace

// Processes in a session. Whatever process group they are in, they share its id.
std::vector<pid_t> session_members(pid_t session) {
  std::vector<pid_t> members;
  const pid_t self = getpid();
  for_each_pid([&](pid_t pid) {
    if (pid > 0 && pid != self && getsid(pid) == session) members.push_back(pid);
  });
  return members;
}

void kill_session(pid_t session, int sig) {
  // The leader first, so a shell can't start the next command when its current one dies.
  kill(session, sig);
  for (pid_t pid : session_members(session))
    if (pid != session) kill(pid, sig);
}

// Whether the child has exited, without reaping it.
bool has_exited(pid_t pid, bool block, int& code) {
  const int options = WEXITED | WNOWAIT | (block ? 0 : WNOHANG);
  siginfo_t info{};
  int rc = -1;
  do rc = waitid(P_PID, static_cast<id_t>(pid), &info, options);
  while (rc < 0 && errno == EINTR);
  if (rc < 0) {
    code = 127;
    return true;
  }
  if (info.si_pid == 0) return false;
  // A signal counts as the shell reports it.
  code = info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
  return true;
}

// A terminal: our end, and the program's end with its path. False on failure.
bool open_terminal(int& master, int& slave, std::string& path) {
  master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) return false;
  const std::string name = terminal_name(master);
  slave = -1;
  if (!name.empty()) {
    fcntl(master, F_SETFD, FD_CLOEXEC);
    slave = open(name.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  }
  if (slave < 0) {
    close(master);
    return false;
  }
  winsize size{.ws_row = 40, .ws_col = 120, .ws_xpixel = 0, .ws_ypixel = 0};
  ioctl(slave, TIOCSWINSZ, &size);
  path = name;
  return true;
}

// Parameters. Each returns false with `e` set if the value has the wrong type; null counts as left out.
namespace {

const Value* given(const Value& in, const char* key) {
  const Value* v = in.find(key);
  return v && !v->is_null() ? v : nullptr;
}

bool wrong_type(const char* key, const char* expected, ToolResult& e) {
  e = err(std::string("parameter '") + key + "' must be " + expected);
  return false;
}

}  // namespace

bool get_wait(const Value& in, long fallback, long& out, ToolResult& e) {
  out = fallback;
  const Value* v = given(in, "wait_ms");
  if (!v) return true;
  if (!v->is_number() || !std::isfinite(v->as_num())) return wrong_type("wait_ms", "a number", e);
  out = static_cast<long>(std::clamp(v->as_num(), 0.0, static_cast<double>(kMaxWaitMs)));
  return true;
}

bool get_flag(const Value& in, const char* key, bool& out, ToolResult& e) {
  const Value* v = given(in, key);
  out = v && v->as_bool();
  return !v || v->is_bool() || wrong_type(key, "true or false", e);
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
