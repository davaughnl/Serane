// Connects a session (Repl) to the pixel interface. The agent runs on a thread of its own, so the
// interface keeps drawing while it works: what it reports is posted to the view, and the view's
// questions are answered back here.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "agent.hpp"
#include "file_index.hpp"
#include "loader.hpp"
#include "update.hpp"
#include "ui/backend.hpp"

namespace ax {
class Repl;
class WakeHub;
}

namespace ax::ui {

class View;

class Bridge : public Frontend, public Backend, public Dialog {
 public:
  explicit Bridge(Repl& repl);
  ~Bridge() override;
  Bridge(const Bridge&) = delete;
  Bridge& operator=(const Bridge&) = delete;

  void show_on(View& view) { view_ = &view; }
  // Starts the agent's thread, which runs `first` before anything else.
  void start(std::function<void()> first);
  // Stops the turn, if there is one, and the thread.
  void stop();
  // What Term prints while the interface is shown. Any thread.
  void print(std::string_view text, const char* style);
  std::vector<std::string> unsent();

  // ---- Backend: the interface's thread ----
  std::string name() const override;
  std::string model() const override;
  std::string detail() const override;
  std::vector<Command> commands() const override;
  void submit(const std::string& text) override;
  std::vector<std::string> queued() const override;
  std::vector<std::string> take_back() override;
  void answer(Answer a, const std::string& feedback) override;
  void cancel() override;
  void typing() override;
  void reply(std::optional<std::string> answer) override;
  std::shared_ptr<const std::vector<std::string>> files() override;
  std::shared_ptr<const Conversations> conversations() override;
  std::shared_ptr<const GitChanges> changes() override;
  std::shared_ptr<const FileDiff> diff(const ChangedFile& file) override;
  void reload() override;  // any thread
  UpdateState update() const override { return updater_.state(); }
  void install_update() override { updater_.install(); }

  // ---- Frontend: the agent's thread ----
  void block_start(const std::string& type) override;
  void text_delta(std::string_view text) override;
  void thinking_delta(std::string_view text) override;
  void tool_writing(const Writing& progress) override;
  void tool_output(const std::string& id, std::string_view text) override;  // a command's reader thread
  void block_stop(const json::Value& block) override;
  void reply_discarded() override;
  void tool_start(const std::string& id, const std::string& name, const json::Value& input) override;
  Approval approve(const std::string& id, const std::string& name, const json::Value& input, const std::string& about,
                   std::string& feedback) override;
  void tool_end(const std::string& id, const std::string& name, const json::Value& input, const ToolResult& result) override;
  std::vector<std::string> take_messages() override;
  void task_start(const std::string& id, const std::string& title) override;
  void task_end(const std::string& id) override;
  void notice(Level level, const std::string& message) override;
  void files_changed(size_t files) override;
  void turn_end(const TurnStats& stats) override;

  // ---- Dialog: the agent's thread, during a command ----
  std::optional<std::string> pick(Choices choices) override;
  std::optional<std::string> ask(const Question& question) override;
  void busy(const std::string& title, const std::string& detail) override;

 private:
  std::optional<std::string> wait_for_reply(std::function<void(Screen&)> show);
  void work();
  bool next(std::string& out);  // messages as one prompt, or one command
  void handle(const std::string& input);
  void turn(const std::string& shown, const std::function<std::string()>& run);
  void wait(WakeHub* hub);
  void wake_up();
  void wake_screen();  // so it draws again
  void post(std::function<void(Screen&)> f);
  void flush();     // what was printed, as a note
  void refresh();   // name(), model() and detail(), from the agent
  void show_chat(const std::string& id);  // replaces what the screen shows with a saved conversation
  ToolCall describe(const std::string& id, const std::string& name, const json::Value& input) const;

  Repl& repl_;
  View* view_ = nullptr;
  std::string cwd_;
  std::unique_ptr<FileIndex> index_;  // gone once stopped, so it can't wake a screen that's gone
  std::thread thread_;
  std::function<void()> first_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> typing_{false};
  std::atomic<bool> in_command_{false};  // what's printed is a command's output
  int wake_[2] = {-1, -1};

  mutable std::mutex mu_;  // what's below, up to the next mutex
  std::deque<std::string> queue_;
  std::string name_, model_, detail_;
  std::string current_;   // the open conversation's id
  std::string diff_key_;  // what the diff loader was last asked for
  std::vector<Styled> printed_;

  std::mutex screen_mu_;  // view_, for the loaders' threads once stopping

  std::mutex live_mu_;
  std::map<std::string, std::string> live_;  // the end of running commands' output that the screen hasn't had, by id

  std::mutex ask_mu_;  // an approval waiting for its answer
  std::condition_variable asked_;
  bool answered_ = false;
  Answer answer_ = Answer::Deny;
  std::string feedback_;
  bool replied_ = false;  // a command's question got its answer
  std::optional<std::string> reply_;

  std::map<std::string, std::chrono::steady_clock::time_point> started_;  // tool calls, by id

  // What the side panels show, read in the background. Last, so they stop before what they use goes.
  std::atomic<unsigned> generation_{0};  // counts reloads, so diffs are read again too
  Loader<Conversations> conversations_{[this] { wake_screen(); }};
  Loader<GitChanges> changes_{[this] { wake_screen(); }};
  Loader<FileDiff> diff_{[this] { wake_screen(); }};
  Updater updater_{[this] { wake_screen(); }};
};

}  // namespace ax::ui
