// pikachu's pixel interface: the conversation, the prompt and approvals, drawn with AXTUI.
// It only draws and takes input. A Backend does the work, and reports back through Screen.
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "axtui/editor.hpp"
#include "axtui/font.hpp"
#include "axtui/loop.hpp"
#include "axtui/node.hpp"
#include "axtui/theme.hpp"
#include "ui/backend.hpp"
#include "ui/panel.hpp"
#include "diff.hpp"
#include "mentions.hpp"

namespace ax::ui {

class View : public axtui::App, public Screen {
 public:
  struct Options {
    std::string cwd, font;
    bool motion = true;
    std::optional<axtui::Color> background;
  };
  View(Backend& backend, Options options);

  void resized(const axtui::TermSize& size, axtui::Terminal& term) override;
  void resize(const axtui::TermSize& size, std::optional<axtui::Color> background);
  void event(const axtui::Event& e, double now) override;
  double frame(axtui::Canvas& c, double now) override;
  bool finished() const override { return quit_; }
  void caret(float& x, float& y) const override { x = caret_x_, y = caret_y_; }

  // Runs `f` on the interface's thread. Can be called from any thread, such as the agent's.
  void post(std::function<void(Screen&)> f);
  void post_text(std::string_view delta);
  // Sends the terminal a sequence that draws nothing, between frames. From any thread.
  void report(const std::string& sequence);

  void user(const std::string& text) override;
  void command_start(const std::string& text) override;
  void command_output(const std::vector<Styled>& pieces) override;
  void turn_start() override;
  void text(const std::string& delta) override;
  void reply(const std::string& text) override;
  void thinking(const std::string& delta) override;
  void writing(const std::string& what) override;
  void discard_reply() override;
  void tool_start(const ToolCall& call) override;
  void approve(const std::string& id, const std::string& always, const std::vector<DiffLine>& details) override;
  void tool_output(const std::string& id, const std::string& text) override;
  void tool_end(const std::string& id, const ToolDone& result) override;
  void note(const std::vector<Styled>& pieces) override;
  void context(long used, long size) override;
  void turn_end(const std::string& why) override;
  void draft(const std::string& text) override;
  void cleared() override;
  void status() override {}
  void choose(Choices choices) override;
  void ask(const Question& question) override;
  void busy(const std::string& title, const std::string& detail) override;
  void dialog_done() override;
  void quit() override { quit_ = true; }

  // For tests.
  const std::string& input() const { return editor_.text(); }
  const std::string& copied() const { return copied_; }
  axtui::Rect prompt_rect() const { return prompt_rect_; }
  axtui::Rect button_rect(const std::string& id) const;  // under the conversation: empty if it isn't shown
  bool running() const { return running_; }
  std::string doing() const;  // the word beside the wave
  const std::string& notified() const { return notified_; }  // the last notification
  bool approving() const { return !approval_.empty(); }
  std::string transcript();
  // A side panel by its command, such as "/changes": whether it's open, and whether it has the keys.
  bool panel_open(const std::string& command) const;
  bool panel_focused(const std::string& command) const;

 private:
  struct Entry {
    enum class Kind { User, Reply, Tool, Note, Command };
    Kind kind;
    std::string text;
    std::vector<Styled> pieces;  // a note's, or a command's output
    ToolCall call;
    ToolDone result;
    std::string live;              // the end of a running command's output
    std::vector<std::string> ids;  // more than one when reads are grouped
    size_t open = 0;               // how many of those haven't finished
    bool expanded = false, pending = false;
    bool stale = true;
    axtui::Node node;
    float y = 0, h = 0;
  };
  struct Item {
    std::string id, detail;
  };
  // Under the prompt: the commands that start with what's typed, or the paths for an @ being typed.
  struct Menu {
    std::vector<Item> items;
    std::string empty;
    bool files = false;
    Partial at;  // the @ word, for files
  };
  // An answer to an approval. See view_approval.cpp.
  struct Option {
    enum class Kind { Yes, Always, No, Tell } kind;
    std::string label, detail;
  };

  Entry& add(Entry::Kind kind);
  Entry* tool(const std::string& id);
  void say(const std::string& s, Tone tone = Tone::Muted);
  axtui::Node build(const Entry& e, size_t index) const;
  axtui::Color color(Tone tone) const;
  void relayout();
  void update_theme(std::optional<axtui::Color> background);
  std::optional<Menu> menu() const;
  std::optional<Menu> mentions() const;  // the menu for an @ being typed
  void complete(const Menu& m);  // puts the menu's chosen item in the prompt
  void key(const axtui::Event& e, double now);
  void mouse(const axtui::Event& e, double now);
  size_t prompt_position(float x, float y) const;
  void erase_prompt_selection();
  void copy_prompt_selection(double now);
  void enter(double now);
  bool command(const std::string& s);
  std::vector<Option> approval_options() const;
  bool telling() const;  // the approval's "what to do instead" is chosen, so keys type into the prompt
  bool approval_key(const axtui::Event& e);  // false if the key isn't the approval's
  void choose_option(size_t index);
  void answer(Answer a, std::string feedback);  // by value: it may be the prompt's text, which this clears
  axtui::Node approval_panel();
  void toggle(size_t index);
  std::string hint(double now) const;

  axtui::Node bottom(double now);
  // The line about a new version. See view_update.cpp.
  bool update_shown() const;
  axtui::Node update_bar() const;
  void start_update();
  bool update_click(const std::string& id);  // false if the id isn't one of its buttons

  // Choosing from a list, and a command's questions. See view_dialog.cpp.
  axtui::Node picker() const;
  axtui::Node question_panel(double now) const;
  axtui::Node framed(std::vector<axtui::Node> lines) const;  // set apart from the conversation by a rule
  void pick(size_t index);
  void close_picker();
  void picker_key(const axtui::Event& e, double now);
  void question_key(const axtui::Event& e);
  void search(const std::string& query);
  void end_question();
  bool paint_hero(axtui::Paint& p, axtui::Rect r, double now) const;  // whether it's still moving
  void paint_conversation(axtui::Paint& p, double dt);

  // What is happening right now. See view_live.cpp.
  axtui::Node thought_node() const;
  axtui::Node live_node(const Entry& e) const;
  bool away() const;  // whether the user seems to be looking at something else
  void notify(const std::string& what);

  // Side panels. See view_panels.cpp.
  Panel* panel(const std::string& command) const;
  void toggle_panel(Panel& panel);
  void place_panels();  // where each open one goes, and area_
  bool paint_panels(axtui::Paint& p, double now);  // whether one moves
  bool panel_key(const axtui::Event& e);    // whether a panel took it
  bool panel_mouse(const axtui::Event& e);  // the same

  Backend& backend_;
  Options opt_;
  axtui::Theme t_;
  bool theme_ready_ = false;
  axtui::Scroll scroll_;
  axtui::TermSize size_;
  axtui::Terminal* term_ = nullptr;
  std::unique_ptr<axtui::Font> font_;
  axtui::Editor editor_;
  axtui::Rect prompt_rect_{};
  int prompt_top_ = 0, prompt_count_ = 1, prompt_cols_ = 2;
  bool prompt_follow_ = true, prompt_dragging_ = false;
  size_t prompt_anchor_ = 0, prompt_end_ = 0;
  axtui::Selection select_;
  axtui::Node bottom_, jump_;
  std::vector<Entry> entries_;
  std::vector<std::string> queued_;  // as the backend said at the last frame
  std::optional<Choices> choices_;
  UpdateState update_, update_dismissed_;  // as the backend said at the last frame, and the one put away
  std::string search_;         // what is typed to narrow choices_
  std::vector<size_t> found_;  // the items that match it; choices_->selected is one of them unless it's empty
  std::optional<Question> question_;
  std::string unsent_;         // what was in the prompt before the question
  std::string busy_, busy_detail_;
  bool asked_ = false;         // the latest command asked something

  std::mutex mu_;
  std::vector<std::function<void(Screen&)>> posted_;
  std::string pending_text_;
  double next_text_frame_ = 0;

  std::vector<std::unique_ptr<Panel>> panels_;
  std::vector<std::pair<Panel*, axtui::Rect>> placed_;  // the open ones that fit, and where
  Panel* focus_ = nullptr;  // the panel that has the keys, or null for the prompt
  axtui::Rect area_;  // the screen less the panels: the conversation and the prompt are centred in it
  float laid_w_ = 0;  // the width entries were laid out for

  axtui::Rect view_;  // where the conversation is shown
  axtui::Rect jump_at_;
  float bottom_y_ = 0, content_h_ = 0;
  float offset_ = 0;              // the conversation sits on the prompt while it's shorter than the view
  bool picked_from_list_ = false;  // the next command came from a picker: its output goes under the one that opened it
  float mouse_x_ = -1e6f, mouse_y_ = -1e6f, caret_x_ = 0, caret_y_ = 0;
  bool dragging_ = false, quit_ = false, running_ = false, menu_closed_ = false, show_approval_ = false;
  size_t picked_ = 0, approval_pick_ = 0;
  // The paths last offered for an @, and what for: menu() is asked several times a frame.
  mutable std::shared_ptr<const std::vector<std::string>> ranked_files_;
  mutable std::string ranked_query_;
  mutable std::vector<std::string> ranked_;
  std::string thought_, activity_, notified_;
  std::optional<bool> focused_;  // whether the terminal is, once it has said so
  double last_input_ = 0;
  std::string approval_, always_, draft_, copied_, message_;
  double approval_seen_ = -1, started_ = 0, last_frame_ = 0, first_frame_ = -1, message_until_ = -1, quit_until_ = -1;
  double next_theme_query_ = 0;
  long used_ = 0, window_ = 0;
};

}  // namespace ax::ui
