// What the interface tests share: a backend that does what it's told, and a scene that is drawn without a terminal.
// PIKACHU_SHOTS=<folder> saves each scene as a PNG there.
#pragma once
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

inline int failures = 0;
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
  void typing() override { ++typed; }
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
  int cancels = 0, typed = 0;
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
