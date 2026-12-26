// Saved conversations: one append-only file of JSON lines each, in ~/.serane/sessions.
//
//   session  (line 1) what `serane -r` lists: version, cwd, provider, title, ...
//   setup    (line 2) the system prompt and tools, which must be the same after resuming
//   splice   a change to the history: at `at`, remove `remove` messages and insert `add`. Kind "prompt"
//            starts a turn (`attached` names the chats that go with it), "undo" removes the latest one,
//            "message" is one the user sent during a turn and "unsent" removes the latest of those
//   call     a tool call is about to run
//   result   its result, or why it didn't run
//   results  the results since the last reply become one message
//   resume   the conversation was opened again
//
// Every change to the history is a splice, so loading can't bring back what was removed. A call without
// a result may or may not have run, and is never run again by itself. The files can hold anything the
// model saw, so only the user can read them.
#pragma once

#include <cstdint>
#include <ctime>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

// The conversation that this one carries on with another provider or model (see handoff.hpp).
struct HandoffSource {
  static constexpr size_t kAll = static_cast<size_t>(-1);
  std::string id;       // "" if there is none
  size_t turns = kAll;  // how many of its turns came over
};

struct SavedSession {
  std::string cwd, provider, model, effort, title;
  std::string code, cache_id;  // see Agent
  json::Value system, tools;
  json::Array messages;
  json::Value feedback;  // bounded verification ledger, independent of message compaction
  std::string undone;  // see Agent
  std::string base_effort;  // what the history's requests are sent with; see Agent
  HandoffSource handoff;
  int64_t context_tokens = 0;
  int last_process = 0;
  // Part of the conversation is missing from the file, and the model hasn't been told.
  bool gap = false;
  // Tool calls in the last message, if their results haven't become a message yet.
  std::set<std::string> started;
  json::Array results;
};

struct SessionInfo {
  std::string id, title, provider, model, cwd;
  std::string forked_from;  // the conversation this one is a copy of, if any
  int forked_turns = 0;     // and how many of its turns it started with
  HandoffSource handoff;
  std::time_t used = 0;
  long used_ns = 0;  // and nanoseconds
};

// A conversation as the user saw it. It has every turn, including those that have been
// summarized since, but not the ones that were undone.
struct Chat {
  struct Item {
    enum Kind { Reply, Call, Summary, Message } kind = Reply;
    std::string text;    // of the reply or message, or the tool and a summary of its input
    std::string id;      // of the call
    std::string tool;    // that it called
    std::string output;  // the start of its result
    std::string end;     // and the end, if that isn't all of it
    bool done = false, failed = false;
  };
  struct Turn {
    std::string prompt;
    std::vector<std::string> attached;
    std::vector<Item> items;
    int64_t start = 0;  // where it starts in the file
  };
  SessionInfo info;
  bool incomplete = false;  // the end couldn't be saved
  std::vector<Turn> turns;
};

class SessionLog {
 public:
  SessionLog() = default;
  ~SessionLog();  // lets another ax open the session
  SessionLog(const SessionLog&) = delete;
  SessionLog& operator=(const SessionLog&) = delete;

  // Starts a file for a new conversation, using everything in `s` up to `tools`.
  bool create(const SavedSession& s, std::string& error);
  // Opens a saved conversation, unless another ax has it open.
  bool open(const std::string& id, SavedSession& s, std::string& error);
  // Copies a saved conversation, keeping its first `turns` turns (0 for all of them), and opens
  // the copy. Another ax may have the original open, unless the copy would end partway through a
  // turn. `ours` says that this ax has it open, between turns.
  bool fork(const std::string& id, size_t turns, bool ours, SavedSession& s, std::string& error);
  // Adds a record; with sync, waits until it is on disk. If that fails, the file is marked as
  // incomplete and nothing more can be written to it.
  bool write(const json::Value& record, bool sync, std::string& error);
  // Call this once the file says that part of it is missing.
  void clear_mark();

  const std::string& id() const { return id_; }

 private:
  struct Draft;  // a new file that doesn't have its real name yet
  bool publish(Draft& draft, std::string& error);

  int fd_ = -1;
  int64_t size_ = 0;  // up to the end of the last whole record
  std::string id_, path_;
};

// The conversations from this folder ("" for all folders), the most recently used first.
std::vector<SessionInfo> list_sessions(const std::string& cwd);
// What the list says about one of them.
bool find_session(const std::string& id, SessionInfo& info, std::string& error);
// Reads one to show it. Another ax may have it open.
bool read_chat(const std::string& id, Chat& chat, std::string& error);

// Gives a conversation another title, kept beside its file so that one open elsewhere can be renamed too.
bool rename_session(const std::string& id, const std::string& title, std::string& error);

// The results a saved conversation needs before it can continue: the ones it has, and
// errors that say what is known about the other calls. Empty if it isn't waiting for any.
json::Array unfinished_results(const SavedSession& s);

}  // namespace ax
