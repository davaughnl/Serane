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
#include "util.hpp"

namespace ax {

namespace {
constexpr size_t kMaxMessage = 300, kMaxTitle = 150;  // bytes; the protocol takes 2048 and 192
constexpr size_t kMaxResume = 2048, kMaxArgs = 64;    // what every terminal has to take
constexpr const char* kApp = "serane";

// The first line of `s` that says something, without control characters.
std::string one_line(const std::string& s, size_t max) {
  const size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return "";
  const size_t begin = s.rfind('\n', first) + 1;  // 0 when there is no line before
  std::string line = visible(s.substr(begin, s.find('\n', first) - begin));
  std::replace_if(line.begin(), line.end(), [](char c) { return c == '\t' || c == '\r'; }, ' ');
  line.erase(0, std::min(line.size(), line.find_first_not_of(' ')));
  line.erase(line.find_last_not_of(' ') + 1);
  return line.size() > max ? clip_text(line, max - 3) + "…" : line;
}

bool has_control(std::string_view s) {
  unsigned char before = 0;
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (c < 0x20 || c == 0x7f) return true;
    if (before == 0xC2 && c < 0xA0) return true;  // U+0080 to U+009F
    before = c;
  }
  return false;
}

// ":key=<base64>" for text that has something to say, else nothing.
std::string text_field(const char* key, const std::string& text, size_t max) {
  const std::string line = one_line(text, max);
  return line.empty() ? "" : std::string(":") + key + "=" + base64(line);
}

// The arguments as the protocol lists them, or "" if one can't be sent.
std::string encoded_argv(const std::vector<std::string>& argv) {
  std::string out;
  for (const std::string& arg : argv) {
    if (has_control(arg)) return "";
    if (&arg != &argv.front()) out += ",";
    out += base64(arg);
  }
  return out;
}

constexpr const char* kStates[] = {"idle", "working", "done", "blocked", "error"};  // as ProgramStatus::State
constexpr const char* kKinds[] = {"", "permission", "question", "auth"};           // as ProgramStatus::Kind

// OSC 7577 with the hash that shows it comes from a program this terminal started.
std::string sealed(const std::string& body, const std::string& token) {
  return "\x1b]7577;" + body + ":mac=" + hex_encode(sha256(body + ":" + token)) + "\x1b\\";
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

namespace {

std::string value_of(const EnvLookup& env, const char* name) {
  const char* v = env(name);
  return v ? v : "";
}

// Whether to report status: as $SERANE_STATUS says, else only straight to a terminal known to take it.
bool wants_status(const EnvLookup& env, const std::string& choice, bool inside_multiplexer) {
  if (choice == "on" || choice == "off") return choice == "on";
  return !inside_multiplexer && (value_of(env, "TERM_PROGRAM") == "rex" || !value_of(env, "REX_BLOCK").empty());
}

}  // namespace

std::unique_ptr<TerminalHost> make_terminal_host(const EnvLookup& env, std::string token, TerminalWriter write) {
  const std::string choice = value_of(env, "SERANE_STATUS");
  // Inside tmux or screen the variables are those of the terminal around it, which isn't the one reading this.
  const bool inside = !value_of(env, "TMUX").empty() || !value_of(env, "STY").empty();
  if (inside || choice == "off") token.clear();
  const bool status = wants_status(env, choice, inside);
  if (!status && token.empty()) return std::make_unique<TerminalHost>();
  return std::make_unique<OscHost>(status, std::move(token), std::move(write));
}

std::string program_to_resume(const std::string& argv0, const std::string& cwd) {
  if (argv0.empty() || argv0[0] == '-') return "serane";
  if (argv0.find('/') == std::string::npos) return argv0;  // found on PATH, now and then
  // Links are kept: an update may point them at another version.
  const std::filesystem::path path(argv0);
  return (path.is_absolute() ? path : std::filesystem::path(cwd) / path).lexically_normal().string();
}

std::string status_sequence(const ProgramStatus& s) {
  std::string out = "\x1b]7501;state=";
  out += kStates[static_cast<int>(s.state)];
  if (!s.id.empty()) out += ":id=" + s.id;
  if (s.state == ProgramStatus::State::Blocked && s.kind != ProgramStatus::Kind::None)
    out += std::string(":kind=") + kKinds[static_cast<int>(s.kind)];
  out += std::string(":app=") + kApp;
  out += text_field("title", s.title, kMaxTitle);
  out += text_field("msg", s.message, kMaxMessage);
  return out + "\x1b\\";
}

std::string clear_status_sequence(const std::string& id) {
  return "\x1b]7501;state=clear" + (id.empty() ? "" : ":id=" + id) + "\x1b\\";
}

std::string resume_sequence(const ResumeCommand& command, long pid, int64_t time, const std::string& token) {
  const bool sendable = !command.empty() && command.argv.size() <= kMaxArgs && !command.argv[0].empty();
  if (!sendable || has_control(command.cwd)) return "";
  const std::string argv = encoded_argv(command.argv);
  if (argv.empty()) return "";
  std::string body = owner(pid, time) + ":argv=" + argv;
  if (!command.cwd.empty()) body += ":cwd=" + base64(command.cwd);
  std::string out = sealed(body, token);
  return out.size() <= kMaxResume ? out : "";
}

std::string forget_resume_sequence(long pid, int64_t time, const std::string& token) {
  return sealed(owner(pid, time) + ":clear=1", token);
}

}  // namespace ax
