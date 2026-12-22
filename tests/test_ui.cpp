// The pixel interface, drawn without a terminal, against a backend that does what it's told.
// PIKACHU_SHOTS=<folder> saves each scene as a PNG there.
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include "axtui/png.hpp"
#include "display_path.hpp"
#include "ui/logo.hpp"
#include "ui/prompt_layout.hpp"
#include "ui/view.hpp"

using namespace ax::ui;
using ax::Choices;
using axtui::Event;
using axtui::Key;

namespace {
int failures = 0;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
      ++failures;                                                   \
    }                                                               \
  } while (0)

class Fake : public Backend {
 public:
  std::string name() const override { return "anthropic"; }
  std::string model() const override { return "claude-opus-5-5"; }
  std::string detail() const override { return "high"; }
  std::vector<Command> commands() const override { return {{"/undo", "undo the last turn's changes"}, {"/history", "saved conversations"}}; }
  void submit(const std::string& text) override { queue.push_back(text); }
  std::vector<std::string> queued() const override { return waiting; }
  std::vector<std::string> take_back() override {
    auto out = waiting;
    waiting.clear();
    return out;
  }
  void answer(Answer a, const std::string& f) override { answers.push_back(a), feedback = f; }
  void cancel() override { ++cancels; }
  void reply(std::optional<std::string> a) override { replies.push_back(a.value_or("(back)")); }
  std::shared_ptr<const std::vector<std::string>> files() override { return paths; }
  std::shared_ptr<const Conversations> conversations() override { return chats; }
  std::shared_ptr<const ax::GitChanges> changes() override { return git; }
  std::shared_ptr<const ax::FileDiff> diff(const ax::ChangedFile& f) override {
    asked_diff = f.path;
    auto d = std::make_shared<ax::FileDiff>();
    d->path = f.path;
    d->lines = {{'~', "@@ -10,4 +10,5 @@"}, {' ', "void View::key(const Event& e) {"}, {'-', "  if (choices_) return;"},
                {'+', "  if (choices_ && approval_.empty()) return;"}, {'+', "  if (panel_key(e)) return;"}, {' ', "}"}};
    return d;
  }
  void reload() override { ++reloads; }
  ax::UpdateState update() const override { return release; }
  void install_update() override { ++installs; }

  std::vector<std::string> queue, waiting, replies;
  std::shared_ptr<const Conversations> chats;
  std::shared_ptr<const ax::GitChanges> git;
  std::string asked_diff;
  int reloads = 0, installs = 0;
  ax::UpdateState release;
  std::vector<Answer> answers;
  std::string feedback;
  int cancels = 0;
  std::shared_ptr<const std::vector<std::string>> paths;
};

struct Scene {
  Fake fake;
  View view{fake, {"~/Desktop/x/ax", "", false, std::nullopt}};
  axtui::TermSize size{110, 36, 17, 36};
  axtui::Canvas canvas{size.width(), size.height()};
  double now = 0;

  explicit Scene(int cols = 110, int rows = 36) : size{cols, rows, 17, 36}, canvas{size.width(), size.height()} {
    view.resize(size, std::nullopt);
  }
  void ctrl(char c) {
    Event e;
    e.key = Key::Char;
    e.text = std::string(1, c);
    e.ctrl = true;
    view.event(e, now);
  }
  void play(double s) {
    for (const double end = now + s; now < end;) view.frame(canvas, now += 1 / 60.0);
  }
  void type(const std::string& s) {
    for (char c : s) {
      Event e;
      e.key = Key::Char;
      e.text = std::string(1, c);
      view.event(e, now);
    }
  }
  void press(Key k) {
    Event e;
    e.key = k;
    view.event(e, now);
  }
  void shot(const char* name) {
    play(0.1);
    if (const char* dir = std::getenv("PIKACHU_SHOTS")) CHECK(axtui::write_png(canvas, std::string(dir) + "/" + name + ".png"));
  }
};

void logo_is_drawn() {
  CHECK(logo::kCols == 41 && logo::kRows == 7);
  CHECK(logo::ink(0, 0) && logo::ink(0, 6));  // P's stem
  CHECK(!logo::ink(4, 0) && !logo::ink(5, 0));  // P's corner and letter gap
  CHECK(logo::ink(8, 3) && logo::ink(40, 3));  // I and U
  CHECK(!logo::ink(-1, 0) && !logo::ink(0, logo::kRows) && !logo::ink(logo::kCols, 0));  // outside
}

void start_screen() {
  Scene s;
  s.play(3);
  s.shot("start");
  CHECK(s.view.transcript().empty());
}

void terminal_backgrounds() {
  Scene s;
  for (const auto bg : {axtui::rgb(0x000000), axtui::rgb(0xfaf1e7), axtui::rgb(0x183448)}) {
    s.view.resize(s.size, bg);
    s.play(0.1);
    // The splash reaches the top edge; sample the clear margin below the prompt.
    const auto* top = s.canvas.row(0);
    CHECK(top[0] != bg.r || top[1] != bg.g || top[2] != bg.b);
    const auto* p = s.canvas.row(s.canvas.height() - 1);
    CHECK(p[0] == bg.r && p[1] == bg.g && p[2] == bg.b);
  }
  s.view.resize(s.size, axtui::rgb(0xfaf1e7));
  s.shot("light");
}

// A command that asks as it goes: its lists and questions answer it, and aren't commands themselves.
void dialogs() {
  Scene s;
  auto team = [] {
    ax::Choices c{"Your team"};
    c.subtitle = "The lead splits up your request, teammates work at the same time, and the lead checks the result.";
    c.replies = true;
    c.items = {{"Team mode", "on", "switch"}, {"lead", "gpt-6.3-astra · the model you talk to", "lead"},
               {"frontend", "Claude Code, model opus · can edit files", "role:frontend"},
               {"reviewer", "Codex · read-only", "role:reviewer"},
               {"worker", "lyber/kimi-k31-pro-abliterated · can edit files", "role:worker"}, {"+ Add a teammate", "", "add"}};
    return c;
  };
  s.type("half a mess");
  s.view.command_start("/team");
  s.view.choose(team());
  s.shot("team");
  s.press(Key::Down);
  s.press(Key::Enter);
  CHECK(s.fake.replies.back() == "lead" && s.fake.queue.empty());
  s.view.choose(team());
  s.press(Key::Escape);
  CHECK(s.fake.replies.back() == "(back)");
  CHECK(s.view.transcript().find("/team") != std::string::npos);  // it's still running
  s.view.dialog_done();
  CHECK(s.view.transcript().find("/team") == std::string::npos);  // it changed nothing, so it leaves nothing

  // Typing searches a long list, by what is in the label and the detail. Pinned items stay.
  ax::Choices models{"Select model"};
  models.search = models.replies = true;
  for (int i = 0; i < 12; ++i) models.items.push_back({"gpt-" + std::to_string(i), "ChatGPT plan", "g" + std::to_string(i)});
  models.items.push_back({"kimi-k31-pro", "Lyber", "kimi"});
  models.items.push_back({"ergo", "Lyber", "ergo"});
  models.items.push_back({"+ Connect a provider", "", "connect", 0, true});
  s.view.choose(models);
  s.shot("models");
  s.type("lyb KIMI");
  s.shot("models-search");
  s.press(Key::Enter);
  CHECK(s.fake.replies.back() == "kimi");
  s.view.choose(models);
  s.type("lyber");
  s.press(Key::Down);
  s.press(Key::Enter);
  CHECK(s.fake.replies.back() == "ergo");
  s.view.choose(models);
  s.type("zzz");
  s.press(Key::Enter);  // only the pinned one is left
  CHECK(s.fake.replies.back() == "connect");
  s.view.choose(models);
  s.type("ergo");
  const size_t replies = s.fake.replies.size();
  s.press(Key::Escape);  // clears the search first
  CHECK(s.fake.replies.size() == replies);
  s.type("2");
  CHECK(s.fake.replies.back() == "g1");

  // A secret is never on the screen, in the earlier prompts, or copied.
  ax::Question key{"Lyber API key", "Kept in ~/.pikachu/keys.json, readable only by you.", "paste the key", "", true};
  s.view.command_start("/login");
  s.view.ask(key);
  s.shot("key-empty");
  Event paste;
  paste.type = Event::Type::Paste;
  paste.text = " sk-secret\n";
  s.view.event(paste, s.now);
  s.shot("key");
  s.press(Key::Enter);
  CHECK(s.fake.replies.back() == "sk-secret");
  CHECK(s.view.input() == "half a mess");  // what was being typed is back
  CHECK(s.view.transcript().find("sk-secret") == std::string::npos && s.fake.queue.empty());
  s.view.busy("Checking the key", "Lyber");
  s.shot("busy");
  s.press(Key::Escape);
  CHECK(s.fake.cancels == 1);
  s.view.command_output({{"connected Lyber", Tone::Good}});
  s.view.dialog_done();
  CHECK(s.view.transcript().find("connected Lyber") != std::string::npos);
  for (size_t i = 0; i < std::string("half a mess").size(); ++i) s.press(Key::Backspace);
  s.press(Key::Up);
  CHECK(s.view.input().find("sk-secret") == std::string::npos);

  ax::Question about{"What is reviewer for?", "", "", "Reviews.", false, true};
  s.view.ask(about);
  s.type(" All.");
  s.press(Key::Enter);
  CHECK(s.fake.replies.back() == "Reviews. All.");
  s.view.ask(about);
  for (int i = 0; i < 8; ++i) s.press(Key::Backspace);
  s.press(Key::Enter);
  CHECK(s.fake.replies.back().empty());  // empty is an answer here
}

void choice_navigation() {
  Scene s;
  s.view.choose({"Choose a model", {{"first", "current", "/model first"}, {"second", "", "/model second"}}});
  s.press(Key::Down);
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 1 && s.fake.queue[0] == "/model second");
  s.view.choose({"Choose a chat", {{"one", "", "/resume one"}, {"two", "", "/resume two"}}});
  s.press(Key::Up);  // wraps to the last item
  s.press(Key::Escape);
  CHECK(s.fake.queue.size() == 1);
  s.view.choose({"Choose a chat", {{"one", "", "/resume one"}, {"two", "", "/resume two"}}});
  s.press(Key::Up);
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 2 && s.fake.queue[1] == "/resume two");
}

// What a session of settings looks like: commands are quiet lines on the prompt, not messages at the top.
void commands_like_a_shell() {
  Scene s;
  s.play(0.5);
  s.view.command_start("/model 8");
  s.view.command_output({{"model set to gpt-5.6-luna\n", Tone::Plain}});
  s.view.command_start("/effort");  // opens a picker, which is cancelled: nothing stays
  Choices effort{"Reasoning effort", {{"low", "quick answers", "/effort low"}, {"high", "careful", "/effort high"}}};
  effort.current = 1;
  s.view.choose(effort);
  s.press(Key::Escape);
  CHECK(s.view.transcript().find("/effort") == std::string::npos);

  s.view.command_start("/model");
  Choices models{"Select model", {}, 2, "For this conversation and new ones. Any other model: /model <id>."};
  for (const char* m : {"gpt-6.2-sol", "gpt-6.2-astra", "gpt-6.1-terra", "gpt-6.1-sol", "gpt-6-astra", "gpt-6-sol", "gpt-6-luna", "gpt-5.6-luna"})
    models.items.push_back({m, "", std::string("/model ") + m});
  models.current = 7;
  s.view.choose(models);
  s.play(0.3);
  s.shot("picker");
  s.type("3");  // a number chooses at once
  CHECK(s.fake.queue.size() == 1 && s.fake.queue[0] == "/model gpt-6.1-terra");
  s.view.command_start("/model gpt-6.1-terra");  // as the backend runs it
  s.view.command_output({{"model set to gpt-6.1-terra\n", Tone::Plain}});
  s.play(0.3);
  s.shot("commands");
  const std::string all = s.view.transcript();
  CHECK(all.find("/model gpt-6.1-terra") == std::string::npos);  // shown as the /model that opened the list
  CHECK(all.find("model set to gpt-6.1-terra") != std::string::npos);
}

void conversation() {
  Scene s;
  s.play(0.5);
  s.type("make /mode say something when the agent has no modes");
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 1 && s.view.input().empty());
  s.view.user(s.fake.queue[0]);
  s.view.turn_start();
  s.view.tool_start({"1", "read", "src/acp_client.cpp", {}});
  s.view.tool_start({"2", "read", "src/acp.hpp", {}});
  s.view.tool_end("1", {false, 0.02, "..."});
  s.view.tool_end("2", {false, 0.01, "..."});
  s.view.tool_start({"3", "run", "ctest --test-dir build --output-on-failure", {}});
  s.view.tool_end("3", {true, 1.8, "1/2 core ..... passed\n2/2 cli ...... failed\n\n/mode printed nothing for an agent without modes"});
  s.view.text("**Found it.** When the agent has no modes, the list is empty and the loop prints nothing. The fix:\n\n"
              "- say `no modes available`\n- keep the list as it is otherwise\n");
  s.view.tool_start({"4", "edit", "src/acp_client.cpp",
                     {{' ', "if (m.empty()) {"}, {'+', "  if (modes[\"availableModes\"].size() == 0)"},
                      {'+', "    term.out(\"no modes available\\n\");"}, {'-', "    term.out(std::string(\"    \") + id);"},
                      {'+', "    term.out(\"  \" + id);"}, {' ', "}"}}});
  s.view.context(18400, 256000);
  s.play(1);
  s.shot("working");
  s.view.approve("4", "edit_file on ordinary files in this folder", {});
  s.play(1);
  CHECK(s.view.approving());
  s.shot("approval");
  s.type("y");
  s.press(Key::Enter);
  CHECK(!s.view.approving() && s.fake.answers.size() == 1 && s.fake.answers[0] == Answer::Allow);
  s.view.tool_end("4", {false, 0.01, ""});
  s.view.note({{"1 file changed · /undo puts it back", Tone::Faint}});
  s.view.text("Done: `/mode` now says so when there's nothing to choose.");
  s.view.turn_end("");
  CHECK(!s.view.running());
  s.play(0.5);
  s.shot("done");
  const std::string all = s.view.transcript();
  CHECK(all.find("src/acp_client.cpp, src/acp.hpp") != std::string::npos);  // reads in a row are one line
  CHECK(all.find("Found it.") != std::string::npos);
}

void commands_and_queue() {
  Scene s;
  s.play(0.5);
  s.type("/");
  s.play(0.2);
  s.shot("menu");
  s.type("hi");
  s.press(Key::Enter);  // the menu's choice
  CHECK(s.fake.queue.size() == 1 && s.fake.queue[0] == "/history");
  s.type("/nonsense");
  s.press(Key::Escape);  // closes the menu
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 1);  // not sent
  CHECK(s.view.transcript().find("no command called /nonsense") != std::string::npos);
  s.type("/help");
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 1);  // the view's own

  // While a turn runs, messages wait, and ↑ takes them back.
  s.view.turn_start();
  s.fake.waiting = {"and add a test"};
  s.play(0.2);
  s.press(Key::Up);
  CHECK(s.view.input() == "and add a test" && s.fake.waiting.empty());
  s.press(Key::Escape);
  CHECK(s.fake.cancels == 1);
  s.view.turn_end("stopped");
  s.view.draft("first");
  CHECK(s.view.input() == "first\nand add a test");
}

void feedback_is_a_denial() {
  Scene s;
  s.view.turn_start();
  s.view.tool_start({"1", "run", "rm -rf build", {}});
  s.view.approve("1", "", {});
  s.play(1);
  s.type("a");  // no "always" to choose here
  s.press(Key::Enter);
  CHECK(s.fake.answers.size() == 1 && s.fake.answers[0] == Answer::Deny && s.fake.feedback == "a");
}

// Approvals are a list: arrows and Enter, a number or y, a, n at once, or typing what to do instead.
void approval_choices() {
  auto asking = [](Scene& s, const std::string& id, const std::string& always) {
    s.view.tool_start({id, "run", "make test", {}});
    s.view.approve(id, always, {});
    s.play(1);
  };
  Scene s;
  s.view.turn_start();
  asking(s, "1", "this exact command");
  s.shot("approval_list");
  s.press(Key::Enter);  // Yes is first
  CHECK(s.fake.answers.size() == 1 && s.fake.answers[0] == Answer::Allow);

  asking(s, "2", "this exact command");
  s.press(Key::Down);
  s.press(Key::Down);
  s.press(Key::Up);
  CHECK(s.view.approving() && s.fake.answers.size() == 1);  // moving doesn't answer
  s.press(Key::Enter);
  CHECK(s.fake.answers.size() == 2 && s.fake.answers[1] == Answer::Always);

  asking(s, "3", "");
  s.type("2");  // without "always", 2 is No
  CHECK(s.fake.answers.size() == 3 && s.fake.answers[2] == Answer::Deny && s.fake.feedback.empty());

  asking(s, "4", "");
  s.press(Key::Up);  // to the last: tell pikachu what to do
  s.press(Key::Enter);
  CHECK(s.view.approving());  // nothing typed yet
  s.type("use ninja");
  s.shot("approval_tell");
  s.press(Key::Enter);
  CHECK(s.fake.answers.size() == 4 && s.fake.answers[3] == Answer::Deny && s.fake.feedback == "use ninja");

  asking(s, "5", "this exact command");
  s.type("n");
  CHECK(s.fake.answers.size() == 5 && s.fake.answers[4] == Answer::Deny && s.fake.feedback.empty());
  asking(s, "6", "this exact command");
  s.type("a");
  CHECK(s.fake.answers.size() == 6 && s.fake.answers[5] == Answer::Always);
}
}  // namespace

void file_mentions() {
  Scene s;
  s.play(0.1);
  s.type("look at @vi");
  s.shot("mention_listing");  // still being listed
  CHECK(s.view.input() == "look at @vi");
  s.fake.paths = std::make_shared<const std::vector<std::string>>(
      std::vector<std::string>{"src/ui/view.cpp", "src/view_model.cpp", "README.md"});
  s.shot("mention");
  s.press(Key::Tab);  // the best match
  CHECK(s.view.input() == "look at @src/ui/view.cpp ");
  s.type("and @sr");
  s.press(Key::Enter);  // a folder: what's in it is offered next
  CHECK(s.view.input() == "look at @src/ui/view.cpp and @src/");
  CHECK(s.fake.queue.empty());
  s.press(Key::Down);
  s.press(Key::Enter);
  CHECK(s.view.input() == "look at @src/ui/view.cpp and @src/view_model.cpp ");
  s.press(Key::Enter);  // the menu has gone, so this sends
  CHECK(s.fake.queue.size() == 1 && s.fake.queue[0] == "look at @src/ui/view.cpp and @src/view_model.cpp ");

  s.type("@zzz");
  s.press(Key::Enter);  // nothing matches: it's just text
  CHECK(s.fake.queue.size() == 2 && s.fake.queue[1] == "@zzz");
}

void stream_batches() {
  Scene s;
  s.view.post_text("first");
  s.view.frame(s.canvas, 0);
  CHECK(s.view.transcript().find("first") != std::string::npos);
  for (int i = 0; i < 100; ++i) s.view.post_text("x");
  auto delay = s.view.frame(s.canvas, 0.001);
  CHECK(delay >= 0 && delay <= 0.012 && s.view.transcript().find("xxx") == std::string::npos);
  s.view.frame(s.canvas, 0.013);
  CHECK(s.view.transcript().find("first" + std::string(100, 'x')) != std::string::npos);
  s.view.post_text("lost");
  s.view.post([](Screen& screen){ screen.discard_reply(); });
  s.view.post_text("replacement");
  s.view.frame(s.canvas, 0.014);
  CHECK(s.view.transcript().find("replacement") != std::string::npos);
  CHECK(s.view.transcript().find("lost") == std::string::npos && s.view.transcript().find("first") == std::string::npos);
}

// The home folder is shown as ~ everywhere: notes, commands, approvals, and replies split mid-path.
void home_is_hidden() {
  CHECK(ax::tilde_home("cd /home/ann/x && ls /home/ann", "/home/ann") == "cd ~/x && ls ~");
  CHECK(ax::tilde_home("/home/anna /private/home/ann /home/ann.", "/home/ann") == "/home/anna /private/home/ann ~.");
  CHECK(ax::tilde_home("/home/ann/a", "/") == "/home/ann/a");
  Scene s;
  s.view.post([](Screen& screen) { screen.note({{"instructions: /home/ann/ax/AGENTS.md", Tone::Faint}}); });
  s.view.post([](Screen& screen) { screen.tool_start({"t1", "run", "cd /home/ann/ax && ls", {}}); });
  s.view.post_text("see /home/a");
  s.view.frame(s.canvas, 0);
  s.view.post_text("nn/ax/notes");
  s.view.frame(s.canvas, 0.02);
  const std::string shown = s.view.transcript();
  CHECK(shown.find("/home/ann") == std::string::npos);
  CHECK(shown.find("~/ax/AGENTS.md") != std::string::npos && shown.find("cd ~/ax") != std::string::npos);
  CHECK(shown.find("see ~/ax/notes") != std::string::npos);
}

void prompt_wrapping() {
  const std::string text = "hello world again\n猫x";
  PromptLayout layout(text, 8);
  CHECK(layout.lines.size() == 4);
  CHECK(text.substr(layout.lines[0].begin, layout.lines[0].end - layout.lines[0].begin) == "hello ");
  CHECK(layout.line_for(6) == 1);
  CHECK(layout.at(text, 1, 3) == 9);
  CHECK(layout.at(text, 3, 2) == text.size() - 1);
  PromptLayout long_word("abcdefghij", 4);
  CHECK(long_word.lines.size() == 3 && long_word.lines[1].begin == 4);
  PromptLayout newline("a\n", 8);
  CHECK(newline.lines.size() == 2 && newline.line_for(2) == 1);
}

void prompt_selection() {
  Scene s;
  s.type("hello world");
  s.play(0.1);
  auto r = s.view.prompt_rect();
  auto mouse = [&](Event::Mouse action, float x, float y) {
    Event e; e.type = Event::Type::Mouse; e.mouse = action; e.x = x; e.y = y;
    s.view.event(e, s.now);
  };
  mouse(Event::Mouse::Press, r.x, r.y + 2);
  mouse(Event::Mouse::Drag, r.x + r.w - 1, r.y + 2);
  mouse(Event::Mouse::Release, r.x + r.w - 1, r.y + 2);
  CHECK(s.view.copied() == "hello world");
  Event copy; copy.key = Key::Char; copy.text = "c"; copy.ctrl = true;
  s.view.event(copy, s.now);
  CHECK(s.view.input() == "hello world" && s.view.copied() == "hello world");
  s.type("new");
  CHECK(s.view.input() == "new");
  s.play(0.1);
  r = s.view.prompt_rect();
  mouse(Event::Mouse::Press, r.x, r.y + 2);
  mouse(Event::Mouse::Drag, r.x + r.w - 1, r.y + 2);
  mouse(Event::Mouse::Release, r.x + r.w - 1, r.y + 2);
  s.press(Key::Backspace);
  CHECK(s.view.input().empty());
}

void side_panels() {
  Scene s(190, 44);
  auto chats = std::make_shared<Conversations>();
  chats->items = {{"a1", "add a sidebar and a review panel", "anthropic · claude-opus-5-5", std::time(nullptr) - 120},
                  {"b2", "fix the flaky wake test", "anthropic · claude-opus-5-5", std::time(nullptr) - 7200},
                  {"c3", "", "openai · gpt", std::time(nullptr) - 86400 * 3}};
  chats->current = "a1";
  s.fake.chats = chats;
  auto git = std::make_shared<ax::GitChanges>();
  git->repo = true;
  git->branch = "master";
  git->files = {{"src/ui/view.cpp", "", 'M', false, 12, 3}, {"src/ui/sidebar.cpp", "", '?', false, 96, 0},
                {"src/old.hpp", "", 'D', true, 0, 40}, {"logo.png", "", 'M', false, -1, -1}};
  git->added = 108, git->removed = 43;
  s.fake.git = git;

  // ctrl-b opens the sidebar with the keys; the first row starts a new conversation.
  s.ctrl('b');
  CHECK(s.view.panel_open("/sidebar") && s.view.panel_focused("/sidebar") && s.fake.reloads == 1);
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 1 && s.fake.queue[0] == "/clear");
  s.press(Key::Down);
  s.press(Key::Down);
  s.press(Key::Enter);
  CHECK(s.fake.queue.size() == 2 && s.fake.queue[1] == "/resume b2");
  s.press(Key::Up);
  s.press(Key::Enter);  // the open one: nothing to do
  CHECK(s.fake.queue.size() == 2);

  // ctrl-g opens the changes beside it; ↓ chooses the next file and its diff is asked for.
  s.ctrl('g');
  CHECK(s.view.panel_open("/sidebar") && s.view.panel_focused("/changes"));
  s.play(0.1);
  CHECK(s.fake.asked_diff == "src/ui/view.cpp");  // the first file
  s.press(Key::Down);
  s.play(0.1);
  CHECK(s.fake.asked_diff == "src/ui/sidebar.cpp");
  s.view.user("show me what changed");
  s.view.reply("Here are the changes: the sidebar is new, and the view hands keys to panels first.");
  s.shot("panels");

  // Esc gives the keys back to the prompt, and typing goes there.
  s.press(Key::Escape);
  CHECK(!s.view.panel_focused("/changes") && s.view.panel_open("/changes"));
  s.type("hi");
  CHECK(s.view.input() == "hi");
  // A key a panel doesn't use goes to the prompt too.
  s.ctrl('g');
  s.type("!");
  CHECK(s.view.input() == "hi!" && !s.view.panel_focused("/changes"));
  // ctrl-g while focused closes; /changes toggles too.
  s.ctrl('g');
  s.ctrl('g');
  CHECK(!s.view.panel_open("/changes"));

  // Narrow: only the panel with the keys is shown, over the conversation.
  Scene n(80, 30);
  n.fake.chats = chats;
  n.fake.git = git;
  n.ctrl('b');
  n.ctrl('g');
  n.play(0.1);
  CHECK(n.view.panel_focused("/changes"));
  n.shot("panels_narrow");
}

void update_notice() {
  using Phase = ax::UpdateState::Phase;
  Scene s;
  auto shown = [&](const char* id) { return s.view.button_rect(id).w > 0; };
  auto click = [&](const char* id) {
    const axtui::Rect r = s.view.button_rect(id);
    CHECK(r.w > 0);
    Event e;
    e.type = Event::Type::Mouse;
    e.mouse = Event::Mouse::Press;
    e.x = r.x + r.w / 2, e.y = r.y + r.h / 2;
    s.view.event(e, s.now);
    e.mouse = Event::Mouse::Release;
    s.view.event(e, s.now);
    s.play(0.1);
  };
  s.play(0.1);
  CHECK(!shown("update:install"));
  s.fake.release = {Phase::Available, "0.2.4", ""};
  s.shot("update");
  CHECK(shown("update:install") && shown("update:dismiss"));
  s.view.turn_start();  // not while it works
  s.play(0.1);
  CHECK(!shown("update:install"));
  s.view.turn_end("");
  s.play(0.1);
  click("update:install");
  CHECK(s.fake.installs == 1);
  s.fake.release = {Phase::Installing, "0.2.4", ""};
  s.shot("update_installing");
  CHECK(!shown("update:install") && !shown("update:dismiss"));
  s.fake.release = {Phase::Failed, "0.2.4", "couldn't download it"};
  s.shot("update_failed");
  click("update:install");
  CHECK(s.fake.installs == 2);
  s.fake.release = {Phase::Installed, "0.2.4", ""};
  s.shot("update_installed");
  click("update:dismiss");
  CHECK(!shown("update:dismiss"));

  s.fake.release = {Phase::Available, "0.2.4", ""};
  s.play(0.1);
  click("update:dismiss");  // later
  CHECK(!shown("update:install") && s.fake.installs == 2);
  s.type("/update");
  s.press(Key::Enter);
  CHECK(s.fake.installs == 3 && s.fake.queue.empty());  // it doesn't wait for the agent

  Scene n(50, 24);
  n.fake.release = {Phase::Available, "0.2.4", ""};
  n.shot("update_narrow");
  CHECK(n.view.button_rect("update:dismiss").right() <= n.size.width());
}

int main() {
  setenv("HOME", "/home/ann", 1);
  home_is_hidden();
  side_panels();
  prompt_selection();
  prompt_wrapping();
  stream_batches();
  logo_is_drawn();
  start_screen();
  terminal_backgrounds();
  choice_navigation();
  dialogs();
  commands_like_a_shell();
  conversation();
  commands_and_queue();
  feedback_is_a_denial();
  approval_choices();
  file_mentions();
  update_notice();
  if (failures) std::fprintf(stderr, "%d failed\n", failures);
  else std::puts("ui: all passed");
  return failures ? 1 : 0;
}
