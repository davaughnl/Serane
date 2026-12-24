#include "terminal_host.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <utility>

#include "digest.hpp"
#include "media.hpp"  // base64
#include "tools.hpp"  // visible, clip_text

namespace ax {

namespace {
constexpr size_t kMaxMessage = 300, kMaxTitle = 150;  // bytes; the protocol takes 2048 and 192
constexpr size_t kMaxResume = 2048, kMaxArgs = 64;    // what every terminal has to take
constexpr const char* kApp = "pikachu";

// The first line of `s` that says something, without control characters.
std::string one_line(const std::string& s, size_t max) {
  std::string line;
  for (size_t at = 0; at < s.size() && line.empty();) {
    const size_t end = std::min(s.find('\n', at), s.size());
    line = s.substr(at, end - at);
    if (line.find_first_not_of(" \t\r") == std::string::npos) line.clear();
    at = end + 1;
  }
  line = visible(line);
  std::replace_if(line.begin(), line.end(), [](char c) { return c == '\t' || c == '\r'; }, ' ');
  line.erase(0, std::min(line.size(), line.find_first_not_of(' ')));
  line.erase(line.find_last_not_of(' ') + 1);
  return line.size() > max ? clip_text(line, max - 3) + "…" : line;
}

bool has_control(std::string_view s) {
  for (size_t i = 0; i < s.size(); ++i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7f) return true;
    if (c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) < 0xA0) return true;  // U+0080 to U+009F
  }
  return false;
}

const char* name(ProgramStatus::State s) {
  switch (s) {
    case ProgramStatus::State::Idle: return "idle";
    case ProgramStatus::State::Working: return "working";
    case ProgramStatus::State::Done: return "done";
    case ProgramStatus::State::Blocked: return "blocked";
    case ProgramStatus::State::Error: return "error";
  }
  return "idle";
}

const char* name(ProgramStatus::Kind k) {
  switch (k) {
    case ProgramStatus::Kind::None: return "";
    case ProgramStatus::Kind::Permission: return "permission";
    case ProgramStatus::Kind::Question: return "question";
    case ProgramStatus::Kind::Auth: return "auth";
  }
  return "";
}

// OSC 7577 with the hash that shows it comes from a program this terminal started.
std::string sealed(const std::string& body, const std::string& token) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  for (const char c : sha256(body + ":" + token)) {
    hex += kHex[static_cast<unsigned char>(c) >> 4];
    hex += kHex[static_cast<unsigned char>(c) & 15];
  }
  return "\x1b]7577;" + body + ":mac=" + hex + "\x1b\\";
}

std::string owner(long pid, int64_t time) { return "pid=" + std::to_string(pid) + ":time=" + std::to_string(time); }

class OscHost : public TerminalHost {
 public:
  OscHost(bool status, std::string token, TerminalWriter write)
      : status_(status), token_(std::move(token)), write_(std::move(write)) {}

  void status(const ProgramStatus& s) override {
    if (status_) send(status_sequence(s));
  }
  void clear_status(const std::string& id) override {
    if (status_) send(clear_status_sequence(id));
  }
  void resume_with(const ResumeCommand& command) override {
    if (token_.empty()) return;
    const std::string sequence = resume_sequence(command, getpid(), std::time(nullptr), token_);
    // One that can't be reported mustn't leave the one before it in place.
    if (sequence.empty()) forget_resume();
    else send(sequence);
  }
  void forget_resume() override {
    if (!token_.empty()) send(forget_resume_sequence(getpid(), std::time(nullptr), token_));
  }

 private:
  void send(const std::string& sequence) {
    if (!sequence.empty()) write_(sequence);
  }
  bool status_;
  std::string token_;
  TerminalWriter write_;
};
}  // namespace

std::string take_resume_token() {
  const char* v = std::getenv("OSC7577_TOKEN");
  std::string token = v ? v : "";
  unsetenv("OSC7577_TOKEN");
  return token;
}

std::unique_ptr<TerminalHost> make_terminal_host(const EnvLookup& env, std::string token, TerminalWriter write) {
  auto value = [&](const char* name) {
    const char* v = env(name);
    return std::string(v ? v : "");
  };
  const std::string choice = value("PIKACHU_STATUS");
  // Inside tmux or screen the variables are those of the terminal around it, which isn't the one reading this.
  const bool inside = !value("TMUX").empty() || !value("STY").empty();
  const bool rex = !inside && (value("TERM_PROGRAM") == "rex" || !value("REX_BLOCK").empty());
  if (inside || choice == "off") token.clear();
  const bool status = choice == "on" || (choice != "off" && rex);
  if (!status && token.empty()) return std::make_unique<TerminalHost>();
  return std::make_unique<OscHost>(status, std::move(token), std::move(write));
}

std::string program_to_resume(const std::string& argv0, const std::string& cwd) {
  if (argv0.empty() || argv0[0] == '-') return "pikachu";
  if (argv0.find('/') == std::string::npos) return argv0;  // found on PATH, now and then
  // Links are kept: an update may point them at another version.
  const std::filesystem::path path(argv0);
  return (path.is_absolute() ? path : std::filesystem::path(cwd) / path).lexically_normal().string();
}

std::string status_sequence(const ProgramStatus& s) {
  std::string out = "\x1b]7501;state=" + std::string(name(s.state));
  if (!s.id.empty()) out += ":id=" + s.id;
  if (s.state == ProgramStatus::State::Blocked && s.kind != ProgramStatus::Kind::None) out += ":kind=" + std::string(name(s.kind));
  out += ":app=" + std::string(kApp);
  if (const std::string title = one_line(s.title, kMaxTitle); !title.empty()) out += ":title=" + base64(title);
  if (const std::string message = one_line(s.message, kMaxMessage); !message.empty()) out += ":msg=" + base64(message);
  return out + "\x1b\\";
}

std::string clear_status_sequence(const std::string& id) {
  return "\x1b]7501;state=clear" + (id.empty() ? "" : ":id=" + id) + "\x1b\\";
}

std::string resume_sequence(const ResumeCommand& command, long pid, int64_t time, const std::string& token) {
  if (command.empty() || command.argv.size() > kMaxArgs || command.argv[0].empty() || has_control(command.cwd)) return "";
  std::string argv;
  for (const std::string& arg : command.argv) {
    if (has_control(arg)) return "";
    argv += (argv.empty() ? "" : ",") + base64(arg);
  }
  std::string body = owner(pid, time) + ":argv=" + argv;
  if (!command.cwd.empty()) body += ":cwd=" + base64(command.cwd);
  const std::string out = sealed(body, token);
  return out.size() <= kMaxResume ? out : "";
}

std::string forget_resume_sequence(long pid, int64_t time, const std::string& token) {
  return sealed(owner(pid, time) + ":clear=1", token);
}

}  // namespace ax
