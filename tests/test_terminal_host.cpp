#include "terminal_host.hpp"

#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>

#include "media.hpp"
#include "session_status.hpp"

using namespace ax;
using State = ProgramStatus::State;

static void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

static void status_sequences() {
  check(status_sequence({State::Idle}) == "\x1b]7501;state=idle:app=pikachu\x1b\\", "idle");
  ProgramStatus s{State::Blocked, ProgramStatus::Kind::Permission};
  s.message = "\n  Allow bash make?\nmore";
  check(status_sequence(s) == "\x1b]7501;state=blocked:kind=permission:app=pikachu:msg=" + base64("Allow bash make?") + "\x1b\\",
        "blocked: the first line that says something");
  s.state = State::Working;
  check(!has(status_sequence(s), "kind="), "kind only with blocked");
  s.message = "a\x1b]0;x\a\tb";
  check(has(status_sequence(s), base64("a\\x1b]0;x\\x07 b")), "control characters are shown, not sent");
  s.message.clear();
  for (int i = 0; i < 2000; ++i) s.message += "é";
  s.title = s.message;
  check(status_sequence(s).size() < 1024, "long text is cut");
  s = {State::Working};
  s.id = "team/engine", s.title = "Engine";
  check(status_sequence(s) == "\x1b]7501;state=working:id=team/engine:app=pikachu:title=" + base64("Engine") + "\x1b\\", "a child");
  check(clear_status_sequence("") == "\x1b]7501;state=clear\x1b\\", "clear all");
  check(clear_status_sequence("team") == "\x1b]7501;state=clear:id=team\x1b\\", "clear under an id");
}

static void resume_sequences() {
  // The example of the specification.
  const ResumeCommand nvim{{"nvim", "-S", "/home/user/.local/state/nvim/sessions/8f2c1d.vim"}, ""};
  check(resume_sequence(nvim, 74877, 1795543200, "dummy-token-replace-me") ==
            "\x1b]7577;pid=74877:time=1795543200:argv=bnZpbQ==,LVM=,"
            "L2hvbWUvdXNlci8ubG9jYWwvc3RhdGUvbnZpbS9zZXNzaW9ucy84ZjJjMWQudmlt:mac="
            "9dbb99bfb856749a87563839d7ce9062818d78cf25909db93f309e0cd3b1909b\x1b\\",
        "matches the specification's example");
  const std::string out = resume_sequence({{"pikachu"}, "/a b"}, 1, 2, "secret-token");
  check(has(out, ":cwd=" + base64("/a b") + ":mac=") && !has(out, "secret-token"), "the folder, and never the token");
  check(resume_sequence({{"pikachu", "a\nb"}, ""}, 1, 2, "t").empty(), "control characters can't be reported");
  check(resume_sequence({{"pikachu"}, "/a\xc2\x85"}, 1, 2, "t").empty(), "nor can C1 ones");
  check(resume_sequence({{"pikachu", std::string(2000, 'x')}, ""}, 1, 2, "t").empty(), "nor a command that is too long");
  check(resume_sequence({}, 1, 2, "t").empty(), "nor none");
  check(has(forget_resume_sequence(1, 2, "t"), "pid=1:time=2:clear=1:mac="), "forget");
}

static std::string sent(std::map<std::string, std::string> env, const std::string& token) {
  std::string out;
  auto look = [&](const char* name) { auto it = env.find(name); return it == env.end() ? nullptr : it->second.c_str(); };
  auto host = make_terminal_host(look, token, [&](const std::string& s) { out += s; });
  host->status({State::Working});
  host->resume_with({{"pikachu"}, ""});
  return out;
}

static void hosts() {
  check(sent({}, "").empty(), "an unknown terminal is told nothing");
  check(sent({{"TERM_PROGRAM", "ghostty"}}, "").empty(), "nor one that isn't known to take it");
  const std::string rex = sent({{"TERM_PROGRAM", "rex"}}, "tok");
  check(has(rex, "]7501;") && has(rex, "]7577;"), "Rex gets both");
  check(has(sent({{"REX_BLOCK", "b1"}}, ""), "]7501;"), "Rex, by its pane");
  const std::string other = sent({}, "tok");
  check(!has(other, "]7501;") && has(other, "]7577;"), "any terminal with a token gets how to resume");
  check(sent({{"REX_BLOCK", "b1"}, {"TMUX", "x"}}, "tok").empty(), "not from inside tmux");
  check(sent({{"REX_BLOCK", "b1"}, {"PIKACHU_STATUS", "off"}}, "tok").empty(), "off");
  check(has(sent({{"PIKACHU_STATUS", "on"}}, ""), "]7501;"), "on, anywhere");

  setenv("OSC7577_TOKEN", "abc", 1);
  check(take_resume_token() == "abc" && !std::getenv("OSC7577_TOKEN"), "the token is taken out of the environment");
}

static void programs() {
  check(program_to_resume("pikachu", "/w") == "pikachu", "a name is looked up again");
  check(program_to_resume("./build/pikachu", "/w") == "/w/build/pikachu", "a path is made absolute");
  check(program_to_resume("/opt/bin/pikachu", "/w") == "/opt/bin/pikachu", "an absolute one is kept");
  check(program_to_resume("-pikachu", "/w") == "pikachu", "a login shell's name isn't used");
}

struct Log : TerminalHost {
  std::vector<std::string>& out;
  explicit Log(std::vector<std::string>& o) : out(o) {}
  void status(const ProgramStatus& s) override {
    static const char* names[] = {"idle", "working", "done", "blocked", "error"};
    out.push_back(std::string(names[static_cast<int>(s.state)]) + (s.id.empty() ? "" : " " + s.id) + (s.message.empty() ? "" : ": " + s.message));
  }
  void clear_status(const std::string& id) override { out.push_back("clear " + id); }
  void resume_with(const ResumeCommand& c) override { out.push_back("resume " + c.argv.back()); }
  void forget_resume() override { out.push_back("forget"); }
};

static void session() {
  std::vector<std::string> out;
  auto took = [&](std::vector<std::string> want, const std::string& what) {
    std::string got;
    for (const auto& s : out) got += "[" + s + "]";
    check(out == want, what + ": " + got);
    out.clear();
  };
  std::string id;
  SessionStatus s;
  s.waiting();  // without a host, nothing happens
  s.set_host(std::make_unique<Log>(out));
  s.set_resume([&] { return id.empty() ? ResumeCommand{} : ResumeCommand{{"pikachu", id}, ""}; });
  s.turn_started();
  took({"working"}, "a turn");
  id = "one";
  const json::Value input(json::Object{{"command", "make"}});
  s.tool_started("bash", input);
  s.tool_started("bash", input);
  took({"working: bash make", "resume one"}, "a tool, told once, and the new conversation");
  { const SessionStatus::Asking asking(&s, "bash", input, ""); took({"blocked: Allow bash make?"}, "an approval"); }
  took({"working: bash make"}, "answered");
  s.turn_ended("end_turn", "Yes.");
  out.clear();
  { const SessionStatus::Asking asking(&s, ProgramStatus::Kind::Auth, "Groq API key"); took({"blocked: Groq API key"}, "a question"); }
  took({"idle"}, "answered: what was done isn't reported again");
  { const SessionStatus::Asking nobody(nullptr, "bash", input, ""); }
  s.task_started("ui", "");
  s.task_ended("ui");
  s.turn_ended("end_turn", "Built it.");
  took({"working team/ui", "clear team/ui", "clear team", "done: Built it."}, "child agents");
  s.turn_started(), s.turn_ended("cancelled", "x");
  took({"working", "idle"}, "interrupted");
  s.turn_started(), s.turn_ended("error", "x");
  took({"working", "error: Stopped by an error"}, "an error");
  id = "two", s.saved();
  took({"resume two"}, "another conversation");
  id.clear(), s.saved();
  took({"forget"}, "/clear");
  id = "three", s.saved(), out.clear(), s.closed();
  took({"clear ", "forget"}, "quitting");
}

int main() {
  try {
    status_sequences();
    resume_sequences();
    hosts();
    programs();
    session();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "terminal host tests passed\n";
}
