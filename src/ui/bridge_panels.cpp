// What the bridge gives the side panels: saved conversations, git changes and diffs, read in the
// background; and replaying a saved conversation on the screen when the user switches to it.
#include "ui/bridge.hpp"
#include "ui/view.hpp"

#include "session.hpp"

namespace ax::ui {

namespace {
// How the screen names a saved tool call, from its "name summary" text.
ToolCall saved_call(const Chat::Item& item) {
  const size_t space = item.text.find(' ');
  const std::string name = item.text.substr(0, space), target = space == std::string::npos ? "" : item.text.substr(space + 1);
  const std::string verb = name == "read_file" ? "read" : name == "bash" ? "run" : name == "write_file" ? "write"
                           : name == "edit_file" ? "edit" : name == "apply_patch" ? "patch"
                           : name == "web_search" ? "web" : name == "web_fetch" ? "fetch" : name;
  return {item.id, verb, target, {}};
}
}  // namespace

std::shared_ptr<const Conversations> Bridge::conversations() {
  if (!conversations_.value() && !conversations_.busy()) reload();
  return conversations_.value();
}

std::shared_ptr<const GitChanges> Bridge::changes() {
  if (!changes_.value() && !changes_.busy()) reload();
  return changes_.value();
}

std::shared_ptr<const FileDiff> Bridge::diff(const ChangedFile& file) {
  const std::string key = std::to_string(generation_.load()) + ":" + file.status + file.path;
  if (key != diff_key_) {
    diff_key_ = key;
    diff_.load([cwd = cwd_, file](const std::atomic<bool>& stop) { return read_file_diff(cwd, file, &stop); });
  }
  return diff_.value();
}

void Bridge::reload() {
  ++generation_;
  std::string current;
  {
    std::lock_guard<std::mutex> g(mu_);
    current = current_;
  }
  conversations_.load([cwd = cwd_, current](const std::atomic<bool>&) {
    Conversations out;
    out.current = current;
    for (const SessionInfo& s : list_sessions(cwd))
      out.items.push_back({s.id, s.title, s.provider + " · " + s.model, s.used});
    return out;
  });
  changes_.load([cwd = cwd_](const std::atomic<bool>& stop) { return read_git_changes(cwd, &stop); });
}

void Bridge::show_chat(const std::string& id) {
  Chat chat;
  std::string error;
  if (!read_chat(id, chat, error)) {
    post([error](Screen& s) { s.note({{error, Tone::Warn}}); });
    return;
  }
  post([chat = std::move(chat)](Screen& s) {
    s.cleared();
    for (const Chat::Turn& turn : chat.turns) {
      s.user(turn.prompt);
      for (const Chat::Item& item : turn.items) {
        if (item.kind == Chat::Item::Reply) s.reply(item.text);
        else if (item.kind == Chat::Item::Message) s.user(item.text);
        else if (item.kind == Chat::Item::Summary) s.note({{"the conversation was compacted here", Tone::Faint}});
        else {
          s.tool_start(saved_call(item));
          s.tool_end(item.id, {item.failed || !item.done, 0, item.done ? item.output : "no result"});
        }
      }
    }
    const std::string title = chat.info.title.empty() ? chat.info.id : chat.info.title;
    s.note({{"continuing ", Tone::Faint}, {title, Tone::Muted}});
  });
}

}  // namespace ax::ui
