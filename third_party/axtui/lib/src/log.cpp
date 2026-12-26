#include "axtui/log.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace axtui {

namespace {
std::mutex g_mu;

int file() {
  static const int fd = [] {
    const char* path = std::getenv("AXTUI_LOG");
    return path && *path ? ::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
  }();
  return fd;
}

double seconds() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
}  // namespace

bool logging() { return file() >= 0; }

void log(const char* format, ...) {
  if (file() < 0) return;
  char line[2048];
  int n = std::snprintf(line, sizeof line, "%9.3f  ", seconds());
  va_list args;
  va_start(args, format);
  n += std::vsnprintf(line + n, sizeof line - static_cast<size_t>(n), format, args);
  va_end(args);
  n = std::min(n, static_cast<int>(sizeof line) - 2);
  line[n++] = '\n';
  std::lock_guard<std::mutex> g(g_mu);
  [[maybe_unused]] ssize_t w = ::write(file(), line, static_cast<size_t>(n));
}

void log_bytes(const char* what, std::string_view bytes) {
  if (file() < 0) return;
  std::string s;
  for (unsigned char c : bytes.substr(0, 400)) {
    if (c == 0x1b) s += "ESC";
    else if (c < 0x20 || c >= 0x7f) {
      char b[8];
      std::snprintf(b, sizeof b, "\\x%02x", c);
      s += b;
    } else s += static_cast<char>(c);
  }
  if (bytes.size() > 400) s += "… (" + std::to_string(bytes.size()) + " bytes)";
  log("%s: %s", what, s.c_str());
}

}  // namespace axtui
