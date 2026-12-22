// A Screen that passes everything on to another with the home folder written as "~" (see
// display_path.hpp). The view runs what other threads post through one, so a new kind of event
// is covered by adding its method here, not by finding each message that may hold a path.
#pragma once

#include "ui/backend.hpp"

namespace ax::ui {

class TildeScreen : public Screen {
 public:
  explicit TildeScreen(Screen& to) : to_(to) {}

  void user(const std::string& text) override;
  void command_start(const std::string& text) override;
  void command_output(const std::vector<Styled>& pieces) override;
  void turn_start() override { to_.turn_start(); }
  // Not changed here: a delta may end inside a path, so the view does it on the whole reply.
  void text(const std::string& delta) override { to_.text(delta); }
  void reply(const std::string& text) override;
  void thinking(const std::string& delta) override { to_.thinking(delta); }  // the same
  void writing(const std::string& what) override { to_.writing(what); }     // names a file, not its folder
  void discard_reply() override { to_.discard_reply(); }
  void tool_start(const ToolCall& call) override;
  void approve(const std::string& id, const std::string& always, const std::vector<DiffLine>& details) override;
  void tool_output(const std::string& id, const std::string& text) override;
  void tool_end(const std::string& id, const ToolDone& result) override;
  void note(const std::vector<Styled>& pieces) override;
  void context(long used, long size) override { to_.context(used, size); }
  void turn_end(const std::string& why) override;
  void draft(const std::string& text) override { to_.draft(text); }  // the user's own text, sent again as it was
  void cleared() override { to_.cleared(); }
  void status() override { to_.status(); }
  void choose(Choices choices) override;
  void quit() override { to_.quit(); }
  void ask(const Question& question) override;
  void busy(const std::string& title, const std::string& detail) override;
  void dialog_done() override { to_.dialog_done(); }

 private:
  Screen& to_;
};

}  // namespace ax::ui
