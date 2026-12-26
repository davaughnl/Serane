#include "terminal_host.hpp"

#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "media.hpp"
#include "session_status.hpp"

using namespace ax;
using State = ProgramStatus::State;
using Kind = ProgramStatus::Kind;

namespace {

void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
std::string osc(const std::string& body) { return "\x1b]" + body + "\x1b\\"; }
std::string repeated(const std::string& text, int times) {
  std::string out;
  while (times-- > 0) out += text;
  return out;
}

void status_sequences() {
  check(status_sequence({State::Idle}) == osc("7501;state=idle:app=serane"), "idle");
  ProgramStatus blocked{State::Blocked, Kind::Permission};
  blocked.message = "\n  Allow bash make?\nmore";
  check(status_sequence(blocked) == osc("7501;state=blocked:kind=permission:app=serane:msg=" + base64("Allow bash make?")),
        "blocked: the first line that says something");

  ProgramStatus working = blocked;
  working.state = State::Working;
  check(!has(status_sequence(working), "kind="), "kind only with blocked");
  working.message = "a\x1b]0;x\a\tb";
  check(has(status_sequence(working), base64("a\\x1b]0;x\\x07 b")), "control characters are shown, not sent");
  working.message = working.title = repeated("é", 2000);
  check(status_sequence(working).size() < 1024, "long text is cut");

  ProgramStatus child{State::Working};
  child.id = "team/engine";
  child.title = "Engine";
  check(status_sequence(child) == osc("7501;state=working:id=team/engine:app=serane:title=" + base64("Engine")), "a child");
  for (const auto& [id, body, what] : std::initializer_list<std::tuple<const char*, const char*, const char*>>{
           {"", "7501;state=clear", "clear all"}, {"team", "7501;state=clear:id=team", "clear under an id"}})
    check(clear_status_sequence(id) == osc(body), what);
}

void resume_sequences() {
  // The example of the specification.
  const ResumeCommand nvim{{"nvim", "-S", "/home/user/.local/state/nvim/sessions/8f2c1d.vim"}, ""};
  check(resume_sequence(nvim, 74877, 1795543200, "dummy-token-replace-me") ==
            osc("7577;pid=74877:time=1795543200:argv=bnZpbQ==,LVM=,"
                "L2hvbWUvdXNlci8ubG9jYWwvc3RhdGUvbnZpbS9zZXNzaW9ucy84ZjJjMWQudmlt:mac="
                "9dbb99bfb856749a87563839d7ce9062818d78cf25909db93f309e0cd3b1909b"),
        "matches the specification's example");
  const std::string out = resume_sequence({{"serane"}, "/a b"}, 1, 2, "secret-token");
  check(has(out, ":cwd=" + base64("/a b") + ":mac=") && !has(out, "secret-token"), "the folder, and never the token");
  for (const auto& [command, what] : std::initializer_list<std::pair<ResumeCommand, const char*>>{
           {{{"serane", "a\nb"}, ""}, "control characters can't be reported"},
           {{{"serane"}, "/a\xc2\x85"}, "nor can C1 ones"},
           {{{"serane", std::string(2000, 'x')}, ""}, "nor a command that is too long"},
           {{}, "nor none"}})
    check(resume_sequence(command, 1, 2, "t").empty(), what);
  check(has(forget_resume_sequence(1, 2, "t"), "pid=1:time=2:clear=1:mac="), "forget");
}

// What a terminal with these variables and this token is sent for a status and a resume command.
void hosts() {
  struct Terminal {
    std::map<std::string, std::string> env;
    const char* token;
    bool status, resume;  // which of the two it is sent
    const char* what;
  };
  for (const Terminal& t : std::initializer_list<Terminal>{
           {{}, "", false, false, "an unknown terminal is told nothing"},
           {{{"TERM_PROGRAM", "ghostty"}}, "", false, false, "nor one that isn't known to take it"},
           {{{"TERM_PROGRAM", "rex"}}, "tok", true, true, "Rex gets both"},
           {{{"REX_BLOCK", "b1"}}, "", true, false, "Rex, by its pane"},
           {{}, "tok", false, true, "any terminal with a token gets how to resume"},
           {{{"REX_BLOCK", "b1"}, {"TMUX", "x"}}, "tok", false, false, "not from inside tmux"},
           {{{"REX_BLOCK", "b1"}, {"SERANE_STATUS", "off"}}, "tok", false, false, "off"},
           {{{"SERANE_STATUS", "on"}}, "", true, false, "on, anywhere"}}) {
    std::string sent;
    const auto look = [&](const char* name) {
      const auto found = t.env.find(name);
      return found == t.env.end() ? nullptr : found->second.c_str();
    };
    const auto host = make_terminal_host(look, t.token, [&](const std::string& s) { sent += s; });
    host->status({State::Working});
    host->resume_with({{"serane"}, ""});
    check(has(sent, "]7501;") == t.status && has(sent, "]7577;") == t.resume && sent.empty() == !(t.status || t.resume), t.what);
  }
  setenv("OSC7577_TOKEN", "abc", 1);
  check(take_resume_token() == "abc" && !std::getenv("OSC7577_TOKEN"), "the token is taken out of the environment");
}

void programs() {
  for (const auto& [argv0, run, what] : std::initializer_list<std::tuple<const char*, const char*, const char*>>{
           {"serane", "serane", "a name is looked up again"},
           {"./build/serane", "/w/build/serane", "a path is made absolute"},
           {"/opt/bin/serane", "/opt/bin/serane", "an absolute one is kept"},
           {"-serane", "serane", "a login shell's name isn't used"}})
    check(program_to_resume(argv0, "/w") == run, what);
}

// A host that writes down what it is told.
struct Log : TerminalHost {
  std::vector<std::string>& out;
  explicit Log(std::vector<std::string>& o) : out(o) {}
  void status(const ProgramStatus& s) override {
    static const char* names[] = {"idle", "working", "done", "blocked", "error"};
    std::string line = names[static_cast<int>(s.state)];
    if (!s.id.empty()) line += " " + s.id;
    if (!s.message.empty()) line += ": " + s.message;
    out.push_back(line);
  }
  void clear_status(const std::string& id) override { out.push_back("clear " + id); }
  void resume_with(const ResumeCommand& c) override { out.push_back("resume " + c.argv.back()); }
  void forget_resume() override { out.push_back("forget"); }
};

void session() {
  std::vector<std::string> out;
  std::string id;
  SessionStatus s;
  const auto took = [&](const std::vector<std::string>& want, const std::string& what) {
    std::string got;
    for (const auto& line : out) got += "[" + line + "]";
    check(out == want, what + ": " + got);
    out.clear();
  };
  const auto turn = [&](const char* stop, const char* reply) {
    s.turn_started();
    s.turn_ended(stop, reply);
  };
  const auto saved_as = [&](const char* next) {
    id = next;
    s.saved();
  };
  s.waiting();  // without a host, nothing happens
  s.set_host(std::make_unique<Log>(out));
  s.set_resume([&] { return id.empty() ? ResumeCommand{} : ResumeCommand{{"serane", id}, ""}; });
  s.turn_started();
  took({"working"}, "a turn");
  id = "one";
  const json::Value input(json::Object{{"command", "make"}});
  for (int call = 0; call < 2; ++call) s.tool_started("bash", input);
  took({"working: bash make", "resume one"}, "a tool, told once, and the new conversation");
  {
    const SessionStatus::Asking asking(&s, "bash", input, "");
    took({"blocked: Allow bash make?"}, "an approval");
  }
  took({"working: bash make"}, "answered");
  s.turn_ended("end_turn", "Yes.");
  out.clear();
  {
    const SessionStatus::Asking asking(&s, Kind::Auth, "Groq API key");
    took({"blocked: Groq API key"}, "a question");
  }
  took({"idle"}, "answered: what was done isn't reported again");
  { const SessionStatus::Asking nobody(nullptr, "bash", input, ""); }
  s.task_started("ui", "");
  s.task_ended("ui");
  s.turn_ended("end_turn", "Built it.");
  took({"working team/ui", "clear team/ui", "clear team", "done: Built it."}, "child agents");
  turn("cancelled", "x");
  took({"working", "idle"}, "interrupted");
  turn("error", "x");
  took({"working", "error: Stopped by an error"}, "an error");
  saved_as("two");
  took({"resume two"}, "another conversation");
  saved_as("");
  took({"forget"}, "/clear");
  saved_as("three");
  out.clear();
  s.closed();
  took({"clear ", "forget"}, "quitting");
}

}  // namespace

int main() {
  try {
    for (void (*test)() : {status_sequences, resume_sequences, hosts, programs, session}) test();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "terminal host tests passed\n";
}
