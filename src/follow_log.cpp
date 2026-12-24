// The program in a process's pane. It is pikachu itself, so it can show how the process ended, and leaves when the
// pikachu that opened it does, even one that crashed.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <string>

#include "panes.hpp"
#include "process_internal.hpp"
#include "tools.hpp"  // visible

namespace ax {

namespace {
constexpr off_t kShown = 256 << 10;  // of a log that is long already
constexpr int kPollMs = 100;

// Takes keys one at a time and unshown, and puts the terminal back.
class Keys {
 public:
  Keys() : ours_(tcgetattr(STDIN_FILENO, &before_) == 0) {
    if (!ours_) return;
    termios t = before_;
    t.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
  }
  ~Keys() {
    if (ours_) tcsetattr(STDIN_FILENO, TCSANOW, &before_);
  }
  // Waits a moment. True if the user wants to leave.
  bool quit() {
    pollfd p{open_ ? STDIN_FILENO : -1, POLLIN, 0};
    if (poll(&p, 1, kPollMs) <= 0) return false;
    char c = 0;
    const ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n == 0 || (n < 0 && errno != EINTR)) open_ = false;
    return n == 1 && (c == 'q' || c == 4);
  }

 private:
  termios before_{};
  bool ours_, open_ = true;
};

void say(const std::string& text) { write_fd(STDOUT_FILENO, "\x1b[2m" + visible(text) + "\x1b[0m\n"); }
}  // namespace

int follow_log(const std::string& path, long owner, const std::string& title) {
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0 || owner <= 0) return 1;
  Keys keys;
  say(title + " · q closes this pane, not the process");
  struct stat st{};
  std::string pending, buf(64 << 10, '\0');
  if (fstat(fd, &st) == 0 && st.st_size > kShown) {
    lseek(fd, st.st_size - kShown, SEEK_SET);
    say("… the end of a longer log: " + path);
    for (char c = 0; read(fd, &c, 1) == 1 && c != '\n';) {}  // to the start of a line
  }
  bool ended = false, full = false;
  while (true) {
    // Looked at before reading, so all that was written by then is shown before how it ended.
    std::string end;
    if (!ended)
      if (const int f = open((path + ".end").c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC); f >= 0) {
        char text[200];
        if (const ssize_t n = read(f, text, sizeof text); n > 0) end.assign(text, static_cast<size_t>(n));
        close(f);
      }
    for (ssize_t n; (n = read(fd, buf.data(), buf.size())) > 0;) {
      pending.append(buf, 0, static_cast<size_t>(n));
      const size_t nl = pending.rfind('\n');
      if (nl == std::string::npos) continue;
      if (!write_fd(STDOUT_FILENO, visible(pending.substr(0, nl + 1)))) return 0;
      pending.erase(0, nl + 1);
    }
    if (!end.empty()) {
      if (!pending.empty()) write_fd(STDOUT_FILENO, visible(pending) + "\n");
      pending.clear();
      say("[" + end + "]");
      ended = true;
    }
    if (fstat(fd, &st) != 0 || st.st_nlink == 0 || (kill(static_cast<pid_t>(owner), 0) != 0 && errno == ESRCH)) return 0;
    if (!full && !ended && st.st_size >= static_cast<off_t>(kMaxLog)) {
      say("[pikachu keeps the first " + std::to_string(kMaxLog >> 20) + " MB of a process's output; it goes on, but isn't shown here]");
      full = true;
    }
    if (keys.quit()) return 0;
  }
}

}  // namespace ax
