#include "session.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <string_view>
#include <tuple>
#include <utility>

#include "file_io.hpp"
#include "rpc.hpp"
#include "tags.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr int kVersion = 1;
constexpr size_t kMaxHeader = 64 * 1024;        // the first line
constexpr size_t kMaxRecord = size_t{1} << 30;  // more than a request can hold
constexpr size_t kMaxOutput = 600;              // of each tool result, in a Chat: its start
constexpr size_t kMaxEnd = 2000;                // and its end
constexpr size_t kChunk = 65536;
constexpr int64_t kNoLimit = INT64_MAX;
constexpr std::string_view kExt = ".jsonl";
constexpr std::string_view kIncompleteExt = ".incomplete";  // the file is missing records after its last one

std::string errno_text() { return std::strerror(errno); }

// ---- files ----

class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() { reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;

  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }
  int release() { return std::exchange(fd_, -1); }
  void reset(int fd = -1) {
    if (fd_ >= 0) close(fd_);
    fd_ = fd;
  }

 private:
  int fd_;
};

bool write_at(int fd, std::string_view data, int64_t at) {
  while (!data.empty()) {
    const ssize_t n = pwrite(fd, data.data(), data.size(), static_cast<off_t>(at));
    if (n < 0 && errno == EINTR) continue;
    if (n == 0) errno = EIO;
    if (n <= 0) return false;
    data.remove_prefix(static_cast<size_t>(n));
    at += n;
  }
  return true;
}

// Copies [begin, end) of `from` to `to`, starting at `at`, and moves `at` past what it wrote.
bool copy_range(int from, int64_t begin, int64_t end, int to, int64_t& at) {
  std::string buf(kChunk, '\0');
  while (begin < end) {
    const size_t want = static_cast<size_t>(std::min<int64_t>(kChunk, end - begin));
    const ssize_t n = pread(from, buf.data(), want, static_cast<off_t>(begin));
    if (n < 0 && errno == EINTR) continue;
    if (n == 0) errno = EIO;
    if (n <= 0 || !write_at(to, std::string_view(buf).substr(0, static_cast<size_t>(n)), at)) return false;
    begin += n;
    at += n;
  }
  return true;
}

bool sync_fd(int fd) {
  if (fsync(fd) == 0) return true;
  return errno == EINVAL || errno == ENOTSUP;  // some filesystems can't
}

bool own_file(int fd, struct stat& st) {
  return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid();
}

// The lines of a file that end in a newline, up to `limit` bytes into it. Anything after the last
// newline was still being written.
class Lines {
 public:
  Lines(int fd, size_t max_line, int64_t limit = kNoLimit) : fd_(fd), max_line_(max_line), limit_(limit) {}

  // False when there are no more, or the file couldn't be read (see failed).
  bool next(std::string& line) {
    for (;;) {
      const size_t newline = buf_.find('\n', from_);
      if (newline != std::string::npos) {
        line = std::move(partial_);
        line.append(buf_, from_, newline - from_);
        partial_.clear();
        from_ = newline + 1;
        start_ = end_;
        end_ = buf_pos_ + static_cast<int64_t>(from_);
        return true;
      }
      if (!fill()) return false;
    }
  }
  int64_t start() const { return start_; }  // of the line that next returned
  int64_t end() const { return end_; }      // just past it
  bool failed() const { return failed_; }   // errno says why

 private:
  bool fill() {
    partial_.append(buf_, from_, std::string::npos);
    buf_pos_ += static_cast<int64_t>(buf_.size());
    buf_.clear();
    from_ = 0;
    if (partial_.size() > max_line_) {
      errno = EFBIG;
      failed_ = true;
      return false;
    }
    const size_t want = static_cast<size_t>(std::min<int64_t>(kChunk, limit_ - buf_pos_));
    if (want == 0) return false;
    buf_.resize(want);
    ssize_t n;
    do n = pread(fd_, buf_.data(), want, static_cast<off_t>(buf_pos_));
    while (n < 0 && errno == EINTR);
    buf_.resize(n > 0 ? static_cast<size_t>(n) : 0);
    failed_ = n < 0;
    return n > 0;
  }

  int fd_;
  size_t max_line_;
  int64_t limit_;
  std::string buf_, partial_;
  size_t from_ = 0;  // the first byte of buf_ not yet returned
  int64_t buf_pos_ = 0, start_ = 0, end_ = 0;
  bool failed_ = false;
};

// A folder that only this user can use, or "" if there is none.
std::string sessions_dir(bool make, std::string& error) {
  const std::string home = expand_home("~/.serane");
  if (home[0] != '/') {
    error = "HOME isn't set";
    return "";
  }
  const std::string dir = home + "/sessions";
  if (make)
    for (const std::string* path : {&home, &dir}) mkdir(path->c_str(), 0700);

  struct stat st {};
  if (lstat(dir.c_str(), &st) != 0) {
    error = "cannot open " + dir + ": " + errno_text();
    return "";
  }
  const bool mine = S_ISDIR(st.st_mode) && st.st_uid == geteuid();
  if (!mine || ((st.st_mode & 077) && chmod(dir.c_str(), 0700) != 0)) {
    error = dir + " must be a folder that only you can use";
    return "";
  }
  return dir;
}

bool valid_id(std::string_view id) {
  constexpr std::string_view kAllowed = "0123456789abcdefghijklmnopqrstuvwxyz-";
  return !id.empty() && id.size() <= 64 && id.find_first_not_of(kAllowed) == std::string_view::npos;
}

std::string new_id() {
  char when[32], id[64];
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  localtime_r(&now, &tm);
  std::strftime(when, sizeof when, "%Y%m%d-%H%M%S", &tm);
  std::snprintf(id, sizeof id, "%s-%08x", when, static_cast<unsigned>(std::random_device{}()));
  return id;
}

// The id in a session file's name, or "" if it isn't one.
std::string id_in_name(std::string_view name) {
  std::string_view id = name;
  for (const std::string_view ext : {kIncompleteExt, kExt})
    if (id.size() > ext.size() && id.substr(id.size() - ext.size()) == ext) id.remove_suffix(ext.size());
  if (id.size() == name.size() || !valid_id(id)) return "";
  return std::string(id);
}

// Opens a session's file. `incomplete` says whether it is marked as missing records.
int open_file(const std::string& id, int flags, std::string& path, bool& incomplete, std::string& error) {
  const std::string missing = "there is no session " + id;
  const std::string dir = sessions_dir(false, error);
  incomplete = false;
  if (!valid_id(id) || dir.empty()) {
    error = missing;
    return -1;
  }
  path = dir + "/" + id + std::string(kExt);
  flags |= O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
  Fd fd(open(path.c_str(), flags));
  if (!fd && errno == ENOENT) {
    incomplete = true;
    fd.reset(open((path + std::string(kIncompleteExt)).c_str(), flags));
  }
  struct stat st {};
  if (!fd) error = errno == ENOENT ? missing : "cannot open session " + id + ": " + errno_text();
  else if (!own_file(fd.get(), st)) error = path + " must be your own file";
  else return fd.release();
  return -1;
}

// ---- the first two lines ----

void read_header(const Value& r, SessionInfo& info) {
  const auto count = [&](const char* key) { return std::clamp(r[key].as_num(), 0.0, 1e9); };
  info.cwd = r["cwd"].as_str();
  info.provider = r["provider"].as_str();
  info.model = r["model"].as_str();
  info.title = r["title"].as_str();
  info.forked_from = r["forked_from"].as_str();
  info.forked_turns = static_cast<int>(count("forked_turns"));
  info.handoff.id = r["handoff_from"].as_str();
  info.handoff.turns = static_cast<size_t>(count("handoff_turns"));
}

// On one line, and not too long.
std::string clean_title(std::string title) {
  std::replace_if(title.begin(), title.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
  if (title.size() > 200) title = clip_text(title, 200) + "…";
  return title;
}

// Where /rename keeps a title.
std::string title_path(const std::string& id) {
  std::string error;
  const std::string dir = sessions_dir(false, error);
  return dir.empty() ? "" : dir + "/" + id + ".title";
}

// The title of a renamed conversation replaces the one in its file.
void take_rename(const std::string& id, std::string& title) {
  std::string renamed;
  if (try_read_text(title_path(id), renamed) && !renamed.empty()) title = clean_title(renamed);
}

std::string header_line(const SavedSession& s) {
  const std::string title = clean_title(s.title);
  Value header(Object{{"type", "session"}, {"version", kVersion}, {"cwd", s.cwd}, {"provider", s.provider},
                      {"model", s.model}, {"effort", s.effort}, {"title", title}});
  if (!s.handoff.id.empty()) {
    header.set("handoff_from", s.handoff.id);
    header.set("handoff_turns", s.handoff.turns);
  }
  return header.dump() + "\n";
}

std::string setup_line(const SavedSession& s) {
  const Value setup(Object{{"type", "setup"}, {"code", s.code}, {"cache_id", s.cache_id}, {"system", s.system},
                           {"tools", s.tools}});
  return setup.dump() + "\n";
}

// Each of these returns what is wrong with the line, or "".
std::string take_header(const Value& r, SavedSession& s) {
  if (r["type"].as_str() != "session") return "it isn't a session file";
  if (r["version"].as_num() != kVersion) return "it was saved by a different version of serane";
  s.cwd = r["cwd"].as_str();
  s.provider = r["provider"].as_str();
  s.model = r["model"].as_str();
  s.effort = r["effort"].as_str();
  s.title = r["title"].as_str();
  return "";
}

std::string take_setup(const Value& r, SavedSession& s) {
  s.code = r["code"].as_str();
  s.cache_id = r["cache_id"].as_str();
  s.system = r["system"];
  s.tools = r["tools"];
  // An empty code would make every note look like ax's own.
  const bool usable = r["type"].as_str() == "setup" && s.code.size() >= 32 && !s.cache_id.empty() &&
                      s.tools.is_array() && s.system.at(0)["text"].is_string();
  return usable ? "" : "line 2 is damaged";
}

// ---- the records after them ----

bool to_index(const Value& v, size_t max, size_t& out) {
  const double n = v.as_num(-1);
  if (!(n >= 0) || n > static_cast<double>(max) || n != std::floor(n)) return false;
  out = static_cast<size_t>(n);
  return true;
}

bool valid_message(const Value& m) {
  const std::string& role = m["role"].as_str();
  return (role == "user" || role == "assistant") && m["content"].is_array() && m["content"].size() > 0;
}

void forget_calls(SavedSession& s) {
  s.started.clear();
  s.results.clear();
}

bool apply_splice(const Value& r, SavedSession& s) {
  size_t at = 0, remove = 0;
  if (!to_index(r["at"], s.messages.size(), at) || !to_index(r["remove"], s.messages.size() - at, remove) ||
      !r["add"].is_array())
    return false;
  const Array& add = r["add"].items();
  for (const Value& m : add) {
    if (!valid_message(m)) return false;
    // A reply means the model has been told about any gap. A summary isn't one.
    if (m["role"].as_str() == "assistant" && m["content"].at(0)["type"].as_str() != "compaction") s.gap = false;
  }
  const auto first = s.messages.begin() + static_cast<std::ptrdiff_t>(at);
  s.messages.insert(s.messages.erase(first, first + static_cast<std::ptrdiff_t>(remove)), add.begin(), add.end());
  s.undone = r["undone"].as_str();
  if (at == 0 && remove > 0) s.base_effort.clear();  // a history that starts again
  if (r["base_effort"].is_string()) s.base_effort = r["base_effort"].as_str();
  s.context_tokens = static_cast<int64_t>(r["tokens"].as_num());
  forget_calls(s);
  return true;
}

bool apply_call(const Value& r, SavedSession& s) {
  s.started.insert(r["id"].as_str());
  return true;
}

bool apply_result(const Value& r, SavedSession& s) {
  size_t process = 0;
  if (r["block"]["type"].as_str() != "tool_result" || !to_index(r["process"], 1 << 30, process)) return false;
  s.results.push_back(r["block"]);
  s.last_process = std::max(s.last_process, static_cast<int>(process));
  return true;
}

bool apply_results(const Value&, SavedSession& s) {
  if (s.results.empty()) return false;
  s.messages.push_back(Value(Object{{"role", "user"}, {"content", Value(std::move(s.results))}}));
  forget_calls(s);
  return true;
}

bool apply_feedback(const Value& r, SavedSession& s) {
  if (!r["state"].is_array() || r["state"].size() > 32) return false;
  s.feedback = r["state"];
  return true;
}

void take_model(const Value& r, SavedSession& s) {
  s.model = r["model"].as_str();
  s.effort = r["effort"].as_str();
}

bool apply_resume(const Value& r, SavedSession& s) {
  take_model(r, s);
  s.gap = r["gap"].as_bool();
  return true;
}

bool apply_settings(const Value& r, SavedSession& s) {
  if (!r["model"].is_string() || !r["effort"].is_string()) return false;
  take_model(r, s);
  return true;
}

bool apply(const Value& r, SavedSession& s) {
  struct Record {
    std::string_view type;
    bool (*apply)(const Value&, SavedSession&);
  };
  static constexpr Record kRecords[] = {
      {"splice", apply_splice},     {"call", apply_call},         {"result", apply_result},
      {"results", apply_results},   {"feedback", apply_feedback}, {"resume", apply_resume},
      {"settings", apply_settings},
  };
  const std::string& type = r["type"].as_str();
  for (const Record& record : kRecords)
    if (record.type == type) return record.apply(r, s);
  return false;
}

// ---- what the user saw ----

// Removes what ax added for the model, and the code that marks it.
std::string without_notes(std::string text, const std::string& code) {
  for (const char* tag : {kNoteTag, kInstructionsTag, kToolsTag}) {
    const std::string name = std::string(tag) + " " + code + ">";
    const std::string open = "<" + name, close = "</" + name;
    for (size_t from = 0; (from = text.find(open, from)) != std::string::npos;) {
      const size_t to = text.find(close, from);
      text.erase(from, to == std::string::npos ? to : to + close.size() - from);
    }
  }
  for (size_t pos = 0; (pos = text.find(code, pos)) != std::string::npos;) text.replace(pos, code.size(), "[removed]");
  text.erase(text.find_last_not_of('\n') + 1);  // npos + 1 is 0
  return text;
}

// The text of a message or result, which is a string or a list of blocks.
std::string text_of(const Value& content, const std::string& code) {
  std::string out = without_notes(content.as_str(), code);
  for (const Value& b : content.items()) {
    const std::string part = b["type"].as_str() == "image" ? "[image]" : without_notes(b["text"].as_str(), code);
    if (part.empty()) continue;
    if (!out.empty()) out += '\n';
    out += part;
  }
  return out;
}

// Keeps the start of a long output, and separately its end, cut between characters.
void set_output(Chat::Item& call, std::string output) {
  if (output.size() > kMaxOutput) {
    size_t from = output.size() - std::min(output.size(), kMaxEnd);
    while (from < output.size() && (static_cast<unsigned char>(output[from]) & 0xC0) == 0x80) ++from;
    call.end = output.substr(from);
    output = clip_text(output, kMaxOutput) + "…";
  }
  call.output = std::move(output);
}

// Builds a Chat from the records that change what the user saw.
class Transcript {
 public:
  Transcript(Chat& chat, const std::string& code) : chat_(chat), code_(code) {}

  // `at` is where the record starts in the file.
  void record(const Value& r, int64_t at) {
    const std::string& type = r["type"].as_str();
    if (type == "result") result(r["block"]);
    else if (type == "splice") splice(r, at);
  }

 private:
  void splice(const Value& r, int64_t at) {
    const std::string& kind = r["kind"].as_str();
    auto& turns = chat_.turns;
    if (kind == "prompt") prompt(r, at);
    else if (turns.empty()) return;
    else if (kind == "undo") turns.pop_back();
    else if (kind == "message") turns.back().items.push_back({.kind = Chat::Item::Message, .text = sent(r)});
    else if (kind == "unsent") unsend(turns.back().items);
    else
      for (const Value& m : r["add"].items())
        for (const Value& b : m["content"].items()) block(b, m["role"].as_str() == "assistant");
  }

  // What the user typed, in a splice that adds their message.
  std::string sent(const Value& r) const { return text_of(r["add"].at(0)["content"], code_); }

  void prompt(const Value& r, int64_t at) {
    Chat::Turn turn;
    turn.start = at;
    turn.prompt = sent(r);
    for (const Value& a : r["attached"].items()) turn.attached.push_back(a.as_str());
    chat_.turns.push_back(std::move(turn));
  }

  static void unsend(std::vector<Chat::Item>& items) {
    for (size_t i = items.size(); i-- > 0;)
      if (items[i].kind == Chat::Item::Message) {
        items.erase(items.begin() + static_cast<std::ptrdiff_t>(i));
        return;
      }
  }

  // A block of a message added during the current turn.
  void block(const Value& b, bool from_model) {
    auto& items = chat_.turns.back().items;
    const std::string& type = b["type"].as_str();
    if (type == "tool_result") {
      result(b);
    } else if (type == "compaction") {
      items.push_back({.kind = Chat::Item::Summary});
    } else if (type == "tool_use") {
      items.push_back(call(b));
    } else if (type == "text" && from_model) {
      std::string text = without_notes(b["text"].as_str(), code_);
      if (!text.empty()) items.push_back({.kind = Chat::Item::Reply, .text = std::move(text)});
    }
  }

  Chat::Item call(const Value& b) const {
    std::string name = b["name"].as_str();
    Value input = b["input"];
    std::string tool;
    Value tool_input;
    if (unwrap_mcp(name, input, tool, tool_input) || unwrap_lazy(name, input, tool, tool_input)) {
      name = std::move(tool);
      input = std::move(tool_input);
    }
    Chat::Item item;
    item.kind = Chat::Item::Call;
    item.id = b["id"].as_str();
    item.text = name + " " + without_notes(tool_summary(name, input), code_);
    item.tool = std::move(name);
    return item;
  }

  // The latest call with this id, in any turn.
  Chat::Item* find_call(const std::string& id) {
    for (auto turn = chat_.turns.rbegin(); turn != chat_.turns.rend(); ++turn)
      for (auto item = turn->items.rbegin(); item != turn->items.rend(); ++item)
        if (item->kind == Chat::Item::Call && item->id == id) return &*item;
    return nullptr;
  }

  void result(const Value& b) {
    Chat::Item* item = find_call(b["tool_use_id"].as_str());
    if (!item) return;
    item->done = true;
    item->failed = b["is_error"].as_bool();
    set_output(*item, text_of(b["content"], code_));
  }

  Chat& chat_;
  const std::string& code_;
};

// Reads a conversation up to `limit`, or the last whole record before it. That record ends at `end`.
bool load(int fd, int64_t limit, SavedSession& s, Chat* chat, int64_t& end, std::string& error) {
  s = {};
  std::optional<Transcript> transcript;
  if (chat) transcript.emplace(*chat, s.code);

  Lines lines(fd, kMaxRecord, limit);
  std::string line, problem;
  size_t count = 0;
  while (problem.empty() && lines.next(line)) {
    const std::string damaged = "line " + std::to_string(++count) + " is damaged";
    Value r;
    if (!json::try_parse(line, r) || !r.is_object()) {
      problem = damaged;
    } else if (count == 1) {
      problem = take_header(r, s);
      if (chat) read_header(r, chat->info);
    } else if (count == 2) {
      problem = take_setup(r, s);
    } else if (!apply(r, s)) {
      problem = damaged;
    } else if (transcript) {
      transcript->record(r, lines.start());
    }
  }
  end = lines.end();
  if (lines.failed()) problem = errno_text();
  else if (problem.empty() && count < 2) problem = "it has no conversation";
  if (problem.empty()) return true;
  error = problem;
  return false;
}

// Reads what the list says about a session from its first line.
bool read_info(int fd, SessionInfo& info) {
  struct stat st {};
  if (!own_file(fd, st)) return false;
  Lines lines(fd, kMaxHeader + kChunk);
  std::string line;
  Value r;
  if (lines.next(line)) json::try_parse(line, r);
  if (r["type"].as_str() != "session") return false;
  read_header(r, info);
  info.used = st.st_mtime;
#ifdef __APPLE__
  info.used_ns = st.st_mtimespec.tv_nsec;
#else
  info.used_ns = st.st_mtim.tv_nsec;
#endif
  return true;
}

// Would copying all of it now stop partway through a turn?
bool mid_turn(const SavedSession& s) {
  return !unfinished_results(s).empty() || (!s.messages.empty() && s.messages.back()["role"].as_str() == "user");
}

}  // namespace

// ---- writing ----

// A new session file. Until it's complete it has another name, so nobody sees half of it, and it is
// removed unless it gets published.
struct SessionLog::Draft {
  std::string id, path, tmp;
  Fd fd;
  int64_t size = 0;

  ~Draft() {
    if (fd) unlink(tmp.c_str());
  }

  bool start(std::string& error) {
    const std::string dir = sessions_dir(true, error);
    if (dir.empty()) return false;
    id = new_id();
    path = dir + "/" + id + std::string(kExt);
    tmp = dir + "/." + id + ".tmp";
    fd.reset(::open(tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (fd && flock(fd.get(), LOCK_EX | LOCK_NB) == 0) return true;
    return fail(error);
  }

  bool append(std::string_view data) {
    if (!write_at(fd.get(), data, size)) return false;
    size += static_cast<int64_t>(data.size());
    return true;
  }

  bool fail(std::string& error) const {
    error = "cannot write " + path + ": " + errno_text();
    return false;
  }
};

// Gives the draft its real name and takes it over.
bool SessionLog::publish(Draft& draft, std::string& error) {
  if (!sync_fd(draft.fd.get()) || rename(draft.tmp.c_str(), draft.path.c_str()) != 0) return draft.fail(error);
  fd_ = draft.fd.release();
  size_ = draft.size;
  id_ = draft.id;
  path_ = draft.path;
  return true;
}

SessionLog::~SessionLog() {
  if (fd_ >= 0) close(fd_);
}

bool SessionLog::create(const SavedSession& s, std::string& error) {
  const std::string text = header_line(s) + setup_line(s);
  Draft draft;
  if (!draft.start(error)) return false;
  if (!draft.append(text)) return draft.fail(error);
  return publish(draft, error);
}

bool SessionLog::open(const std::string& id, SavedSession& s, std::string& error) {
  bool incomplete = false;
  id_ = id;
  Fd fd(open_file(id, O_RDWR, path_, incomplete, error));
  if (!fd) return false;
  const std::string cannot = "cannot open session " + id + ": ";
  const auto fail = [&](const std::string& why) {
    error = why;
    return false;
  };
  if (fchmod(fd.get(), 0600) != 0) return fail(cannot + errno_text());
  if (flock(fd.get(), LOCK_EX | LOCK_NB) != 0)
    return fail(errno == EWOULDBLOCK ? "session " + id + " is open in another serane"
                                     : "cannot lock session " + id + ": " + errno_text());
  // It may have been marked while we waited for the lock.
  struct stat st {}, named {};
  if (!incomplete && lstat(path_.c_str(), &named) != 0) incomplete = true;
  std::string problem;
  if (!load(fd.get(), kNoLimit, s, nullptr, size_, problem)) return fail(cannot + problem);

  // The rest is a record that was being written when ax stopped.
  if (fstat(fd.get(), &st) != 0 || (st.st_size > size_ && ftruncate(fd.get(), static_cast<off_t>(size_)) != 0))
    return fail(cannot + errno_text());
  s.gap = s.gap || incomplete;
  fd_ = fd.release();
  return true;
}

bool SessionLog::fork(const std::string& id, size_t turns, bool ours, SavedSession& s, std::string& error) {
  std::string from_path, problem;
  bool incomplete = false;
  const Fd from(open_file(id, O_RDONLY, from_path, incomplete, error));
  if (!from) return false;
  const auto fail = [&](const std::string& why) {
    error = why;
    return false;
  };
  const bool in_use = !ours && flock(from.get(), LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;

  // The records only ever grow, so what we read now stays the same even if it's in use.
  Chat chat;
  int64_t end = 0;
  if (!load(from.get(), kNoLimit, s, &chat, end, problem)) return fail("cannot open session " + id + ": " + problem);
  const size_t count = chat.turns.size();
  if (turns > count)
    return fail("session " + id + " only has " + std::to_string(count) + (count == 1 ? " turn" : " turns"));
  if (turns == 0) turns = count;
  const bool whole = turns == count;
  if (whole && in_use && mid_turn(s))
    return fail("session " + id + " is in the middle of a turn in another serane; wait for it, or keep fewer turns");
  const int64_t cut = whole ? end : chat.turns[turns].start;

  // Everything after the first line is copied as it is, so all of it is exactly what was sent before.
  Lines lines(from.get(), kMaxRecord);
  std::string first;
  lines.next(first);
  Value header;
  if (!json::try_parse(first, header)) return fail("cannot open session " + id + ": line 1 is damaged");
  std::string title = header["title"].as_str();
  take_rename(id, title);
  header.set("title", title);  // the copy starts with it, and keeps its own from here
  header.set("forked_from", id);
  header.set("forked_turns", turns);
  Draft draft;
  if (!draft.start(error)) return false;
  const int64_t body = static_cast<int64_t>(first.size()) + 1;
  if (!draft.append(header.dump() + "\n") || !copy_range(from.get(), body, cut, draft.fd.get(), draft.size))
    return fail("cannot copy session " + id + ": " + errno_text());
  if (!load(draft.fd.get(), kNoLimit, s, nullptr, end, problem) || end != draft.size)
    return fail("cannot copy session " + id + (problem.empty() ? "" : ": " + problem));
  if (!publish(draft, error)) return false;
  s.gap = s.gap || (incomplete && whole);
  return true;
}

bool SessionLog::write(const Value& record, bool sync, std::string& error) {
  if (fd_ < 0) {
    error = "the session file isn't open";
    return false;
  }
  const std::string line = record.dump() + "\n";
  if (write_at(fd_, line, size_) && (!sync || sync_fd(fd_))) {
    size_ += static_cast<int64_t>(line.size());
    return true;
  }
  error = errno_text();
  // Mark it by its name, since that works on a full disk.
  rename(path_.c_str(), (path_ + std::string(kIncompleteExt)).c_str());
  if (ftruncate(fd_, static_cast<off_t>(size_)) != 0) error += "; its last record may be damaged";
  close(fd_);
  fd_ = -1;
  return false;
}

void SessionLog::clear_mark() { rename((path_ + std::string(kIncompleteExt)).c_str(), path_.c_str()); }

// ---- reading ----

std::vector<SessionInfo> list_sessions(const std::string& cwd) {
  std::vector<SessionInfo> out;
  std::string error;
  const std::string dir = sessions_dir(false, error);
  DIR* d = dir.empty() ? nullptr : opendir(dir.c_str());
  if (!d) return out;
  while (const dirent* e = readdir(d)) {
    SessionInfo info;
    info.id = id_in_name(e->d_name);
    if (info.id.empty()) continue;
    const Fd fd(::open((dir + "/" + e->d_name).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd || !read_info(fd.get(), info) || (!cwd.empty() && info.cwd != cwd)) continue;
    take_rename(info.id, info.title);
    out.push_back(std::move(info));
  }
  closedir(d);
  std::sort(out.begin(), out.end(), [](const SessionInfo& a, const SessionInfo& b) {
    return std::tie(a.used, a.used_ns, a.id) > std::tie(b.used, b.used_ns, b.id);
  });
  return out;
}

bool find_session(const std::string& id, SessionInfo& info, std::string& error) {
  std::string path;
  bool incomplete = false;
  const Fd fd(open_file(id, O_RDONLY, path, incomplete, error));
  if (!fd) return false;
  info = {};
  info.id = id;
  if (read_info(fd.get(), info)) {
    take_rename(id, info.title);
    return true;
  }
  error = "cannot open session " + id + ": line 1 is damaged";
  return false;
}

bool read_chat(const std::string& id, Chat& chat, std::string& error) {
  std::string path, problem;
  chat = {};
  const Fd fd(open_file(id, O_RDONLY, path, chat.incomplete, error));
  if (!fd) return false;
  SavedSession s;
  int64_t end = 0;
  const bool ok = read_info(fd.get(), chat.info) && load(fd.get(), kNoLimit, s, &chat, end, problem);
  chat.info.id = id;
  take_rename(id, chat.info.title);
  chat.info.model = s.model;
  if (!ok) error = "cannot open session " + id + ": " + (problem.empty() ? "line 1 is damaged" : problem);
  return ok;
}

bool rename_session(const std::string& id, const std::string& title, std::string& error) {
  SessionInfo info;
  if (!find_session(id, info, error)) return false;
  const std::string name = clean_title(trimmed(title));
  if (name.empty()) {
    error = "give the new title";
    return false;
  }
  return write_all(title_path(id), name, error);
}

Array unfinished_results(const SavedSession& s) {
  Array out;
  if (s.messages.empty() || s.messages.back()["role"].as_str() != "assistant") return out;
  // What to say about a call whose result was never saved.
  const auto lost = [&](const std::string& id) {
    const char* text = s.started.count(id) || s.gap
                           ? "Outcome unknown: serane stopped before this call's result was saved. It may have finished, stopped "
                             "partway or never started. Check what it did before running it again."
                           : "Not run: serane stopped before this call started.";
    return Value(Object{{"type", "tool_result"}, {"tool_use_id", id}, {"content", text}, {"is_error", true}});
  };
  for (const Value& call : s.messages.back()["content"].items()) {
    if (call["type"].as_str() != "tool_use") continue;
    const std::string& id = call["id"].as_str();
    const auto saved = std::find_if(s.results.begin(), s.results.end(),
                                    [&](const Value& r) { return r["tool_use_id"].as_str() == id; });
    out.push_back(saved != s.results.end() ? *saved : lost(id));
  }
  return out;
}

}  // namespace ax
