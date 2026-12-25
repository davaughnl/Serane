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
#include <functional>
#include <random>
#include <tuple>

#include "rpc.hpp"
#include "tools.hpp"
#include "tags.hpp"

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
constexpr const char* kExt = ".jsonl";
constexpr const char* kIncompleteExt = ".incomplete";  // the file is missing records after its last one

// A folder that only this user can use, or "" if there is none.
std::string sessions_dir(bool make, std::string& error) {
  const std::string home = expand_home("~/.serane");
  const std::string dir = home + "/sessions";
  if (home[0] != '/') {
    error = "HOME isn't set";
    return "";
  }
  if (make) {
    mkdir(home.c_str(), 0700);
    mkdir(dir.c_str(), 0700);
  }
  struct stat st {};
  if (lstat(dir.c_str(), &st) != 0) {
    error = "cannot open " + dir + ": " + std::strerror(errno);
    return "";
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || ((st.st_mode & 077) && chmod(dir.c_str(), 0700) != 0)) {
    error = dir + " must be a folder that only you can use";
    return "";
  }
  return dir;
}

bool valid_id(const std::string& id) {
  return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '-';
  });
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

bool write_at(int fd, const std::string& data, int64_t at) {
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = pwrite(fd, data.data() + done, data.size() - done, static_cast<off_t>(at) + static_cast<off_t>(done));
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0) { errno = EIO; return false; }
    else if (errno != EINTR) return false;
  }
  return true;
}

bool sync_fd(int fd) {
  if (fsync(fd) == 0) return true;
  return errno == EINVAL || errno == ENOTSUP;  // some filesystems can't
}

bool own_file(int fd) {
  struct stat st {};
  return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid();
}

// Opens a session's file. `incomplete` says whether it is marked as missing records.
int open_file(const std::string& id, int flags, std::string& path, bool& incomplete, std::string& error) {
  const std::string dir = sessions_dir(false, error);
  if (!valid_id(id) || dir.empty()) {
    error = "there is no session " + id;
    return -1;
  }
  path = dir + "/" + id + kExt;
  flags |= O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
  incomplete = false;
  int fd = open(path.c_str(), flags);
  if (fd < 0 && errno == ENOENT) {
    incomplete = true;
    fd = open((path + kIncompleteExt).c_str(), flags);
  }
  if (fd < 0) {
    error = errno == ENOENT ? "there is no session " + id : "cannot open session " + id + ": " + std::strerror(errno);
  } else if (!own_file(fd)) {
    error = path + " must be your own file";
    close(fd);
    fd = -1;
  }
  return fd;
}

// Calls `use` with each line before `limit` that ends in a newline, until it returns false. `end` is where
// the last of those lines ends, so during a call it is where that line starts.
// Anything after the last one was still being written.
bool read_lines(int fd, size_t max_line, int64_t limit, const std::function<bool(const std::string&)>& use,
                int64_t& end) {
  std::string line;
  char buf[65536];
  off_t pos = 0;
  end = 0;
  for (;;) {
    const size_t want = static_cast<size_t>(std::min<int64_t>(sizeof buf, limit - pos));
    const ssize_t n = want ? pread(fd, buf, want, pos) : 0;
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return n == 0;
    size_t from = 0;
    for (size_t i = 0; i < static_cast<size_t>(n); ++i) {
      if (buf[i] != '\n') continue;
      line.append(buf + from, i - from);
      from = i + 1;
      if (!use(line)) return true;
      end = pos + static_cast<off_t>(from);
      line.clear();
    }
    line.append(buf + from, static_cast<size_t>(n) - from);
    if (line.size() > max_line) {
      errno = EFBIG;
      return false;
    }
    pos += n;
  }
}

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

bool apply(const Value& r, SavedSession& s) {
  const std::string& type = r["type"].as_str();
  if (type == "splice") {
    size_t at = 0, remove = 0;
    if (!to_index(r["at"], s.messages.size(), at) || !to_index(r["remove"], s.messages.size() - at, remove) ||
        !r["add"].is_array())
      return false;
    for (const Value& m : r["add"].items()) {
      if (!valid_message(m)) return false;
      if (m["role"].as_str() == "assistant" && m["content"].at(0)["type"].as_str() != "compaction") s.gap = false;
    }
    const auto first = s.messages.begin() + static_cast<std::ptrdiff_t>(at);
    const auto next = s.messages.erase(first, first + static_cast<std::ptrdiff_t>(remove));
    s.messages.insert(next, r["add"].items().begin(), r["add"].items().end());
    s.undone = r["undone"].as_str();
    if (at == 0 && remove > 0) s.base_effort.clear();  // a history that starts again
    if (r["base_effort"].is_string()) s.base_effort = r["base_effort"].as_str();
    s.context_tokens = static_cast<int64_t>(r["tokens"].as_num());
    s.started.clear();
    s.results.clear();
  } else if (type == "call") {
    s.started.insert(r["id"].as_str());
  } else if (type == "result") {
    if (r["block"]["type"].as_str() != "tool_result") return false;
    s.results.push_back(r["block"]);
    size_t process = 0;
    if (!to_index(r["process"], 1 << 30, process)) return false;
    s.last_process = std::max(s.last_process, static_cast<int>(process));
  } else if (type == "results") {
    if (s.results.empty()) return false;
    s.messages.push_back(Value(Object{{"role", "user"}, {"content", Value(std::move(s.results))}}));
    s.results.clear();
    s.started.clear();
  } else if (type == "feedback") {
    if (!r["state"].is_array() || r["state"].size() > 32) return false;
    s.feedback = r["state"];
  } else if (type == "resume") {
    s.model = r["model"].as_str();
    s.effort = r["effort"].as_str();
    s.gap = r["gap"].as_bool();
  } else if (type == "settings") {
    if (!r["model"].is_string() || !r["effort"].is_string()) return false;
    s.model = r["model"].as_str();
    s.effort = r["effort"].as_str();
  } else {
    return false;
  }
  return true;
}

void read_header(const Value& r, SessionInfo& info) {
  info.cwd = r["cwd"].as_str();
  info.provider = r["provider"].as_str();
  info.model = r["model"].as_str();
  info.title = r["title"].as_str();
  info.forked_from = r["forked_from"].as_str();
  info.forked_turns = static_cast<int>(std::clamp(r["forked_turns"].as_num(), 0.0, 1e9));
  info.handoff.id = r["handoff_from"].as_str();
  info.handoff.turns = static_cast<size_t>(std::clamp(r["handoff_turns"].as_num(), 0.0, 1e9));
}

// Removes what ax added for the model, and the code that marks it.
std::string without_notes(std::string text, const std::string& code) {
  for (const char* tag : {kNoteTag, kInstructionsTag, kToolsTag}) {
    const std::string open = "<" + std::string(tag) + " " + code + ">", close = "</" + std::string(tag) + " " + code + ">";
    for (size_t from = text.find(open); from != std::string::npos; from = text.find(open, from)) {
      const size_t to = text.find(close, from);
      text.erase(from, to == std::string::npos ? to : to + close.size() - from);
    }
  }
  for (size_t pos = text.find(code); pos != std::string::npos; pos = text.find(code, pos)) text.replace(pos, code.size(), "[removed]");
  const size_t last = text.find_last_not_of('\n');
  text.erase(last == std::string::npos ? 0 : last + 1);
  return text;
}

std::string text_of(const Value& content, const std::string& code) {
  std::string out = without_notes(content.as_str(), code);
  for (const Value& b : content.items()) {
    const std::string part = b["type"].as_str() == "image" ? "[image]" : without_notes(b["text"].as_str(), code);
    if (!part.empty()) out += (out.empty() ? "" : "\n") + part;
  }
  return out;
}

void add_result(const Value& block, const std::string& code, Chat& chat) {
  for (auto turn = chat.turns.rbegin(); turn != chat.turns.rend(); ++turn)
    for (auto item = turn->items.rbegin(); item != turn->items.rend(); ++item) {
      if (item->kind != Chat::Item::Call || item->id != block["tool_use_id"].as_str()) continue;
      item->done = true;
      item->failed = block["is_error"].as_bool();
      item->output = text_of(block["content"], code);
      if (item->output.size() > kMaxOutput) {
        size_t from = item->output.size() - std::min(item->output.size(), kMaxEnd);
        while (from < item->output.size() && (static_cast<unsigned char>(item->output[from]) & 0xC0) == 0x80) ++from;
        item->end = item->output.substr(from);
        item->output = clip_text(item->output, kMaxOutput) + "…";
      }
      return;
    }
}

// Follows the records that change what the user saw.
void follow(const Value& r, int64_t start, const std::string& code, Chat& chat) {
  if (r["type"].as_str() == "result") return add_result(r["block"], code, chat);
  if (r["type"].as_str() != "splice") return;
  const std::string& kind = r["kind"].as_str();
  if (kind == "undo") {
    if (!chat.turns.empty()) chat.turns.pop_back();
    return;
  }
  if (kind == "prompt") {
    Chat::Turn turn;
    turn.start = start;
    turn.prompt = text_of(r["add"].at(0)["content"], code);
    for (const Value& a : r["attached"].items()) turn.attached.push_back(a.as_str());
    chat.turns.push_back(std::move(turn));
    return;
  }
  if (chat.turns.empty()) return;
  auto& items = chat.turns.back().items;
  if (kind == "message") {
    Chat::Item item;
    item.kind = Chat::Item::Message;
    item.text = text_of(r["add"].at(0)["content"], code);
    items.push_back(std::move(item));
    return;
  }
  if (kind == "unsent") {
    for (size_t i = items.size(); i-- > 0;)
      if (items[i].kind == Chat::Item::Message) {
        items.erase(items.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
    return;
  }
  for (const Value& m : r["add"].items())
    for (const Value& b : m["content"].items()) {
      const std::string& type = b["type"].as_str();
      Chat::Item item;
      if (type == "tool_result") {
        add_result(b, code, chat);
      } else if (type == "compaction") {
        item.kind = Chat::Item::Summary;
        items.push_back(std::move(item));
      } else if (type == "tool_use") {
        item.kind = Chat::Item::Call;
        item.id = b["id"].as_str();
        std::string name = b["name"].as_str();
        Value input = b["input"];
        std::string tool;
        Value tool_input;
        if (unwrap_mcp(name, input, tool, tool_input) || unwrap_lazy(name, input, tool, tool_input)) {
          name = std::move(tool);
          input = std::move(tool_input);
        }
        item.text = name + " " + without_notes(tool_summary(name, input), code);
        item.tool = std::move(name);
        items.push_back(std::move(item));
      } else if (type == "text" && m["role"].as_str() == "assistant") {
        item.text = without_notes(b["text"].as_str(), code);
        if (!item.text.empty()) items.push_back(std::move(item));
      }
    }
}

// Reads a conversation up to `limit`, or the last whole record before it. That record ends at `end`.
bool load(int fd, int64_t limit, SavedSession& s, Chat* chat, int64_t& end, std::string& error) {
  size_t count = 0;
  std::string problem;
  s = {};
  auto use = [&](const std::string& line) {
    ++count;
    Value r;
    if (!json::try_parse(line, r) || !r.is_object()) {
      problem = "line " + std::to_string(count) + " is damaged";
    } else if (count == 1) {
      if (r["type"].as_str() != "session") problem = "it isn't a session file";
      else if (r["version"].as_num() != kVersion) problem = "it was saved by a different version of serane";
      s.cwd = r["cwd"].as_str();
      s.provider = r["provider"].as_str();
      s.model = r["model"].as_str();
      s.effort = r["effort"].as_str();
      s.title = r["title"].as_str();
      if (chat) read_header(r, chat->info);
    } else if (count == 2) {
      s.code = r["code"].as_str();
      s.cache_id = r["cache_id"].as_str();
      s.system = r["system"];
      s.tools = r["tools"];
      // An empty code would make every note look like ax's own.
      if (r["type"].as_str() != "setup" || s.code.size() < 32 || s.cache_id.empty() || !s.tools.is_array() ||
          !s.system.at(0)["text"].is_string())
        problem = "line 2 is damaged";
    } else if (!apply(r, s)) {
      problem = "line " + std::to_string(count) + " is damaged";
    } else if (chat) {
      follow(r, end, s.code, *chat);
    }
    return problem.empty();
  };
  if (!read_lines(fd, kMaxRecord, limit, use, end)) problem = std::strerror(errno);
  else if (problem.empty() && count < 2) problem = "it has no conversation";
  if (problem.empty()) return true;
  error = problem;
  return false;
}

constexpr int64_t kNoLimit = INT64_MAX;

}  // namespace

SessionLog::~SessionLog() {
  if (fd_ >= 0) close(fd_);
}

// Until it's complete it has another name, so nobody sees half of it.
bool SessionLog::start(std::string& tmp, std::string& error) {
  const std::string dir = sessions_dir(true, error);
  if (dir.empty()) return false;
  id_ = new_id();
  path_ = dir + "/" + id_ + kExt;
  tmp = dir + "/." + id_ + ".tmp";
  fd_ = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd_ >= 0 && flock(fd_, LOCK_EX | LOCK_NB) == 0) return true;
  error = "cannot write " + path_ + ": " + std::strerror(errno);
  discard(tmp);
  return false;
}

bool SessionLog::publish(const std::string& tmp, int64_t size, std::string& error) {
  if (sync_fd(fd_) && rename(tmp.c_str(), path_.c_str()) == 0) {
    size_ = size;
    return true;
  }
  error = "cannot write " + path_ + ": " + std::strerror(errno);
  discard(tmp);
  return false;
}

void SessionLog::discard(const std::string& tmp) {
  if (fd_ < 0) return;
  unlink(tmp.c_str());
  close(fd_);
  fd_ = -1;
}

bool SessionLog::create(const SavedSession& s, std::string& error) {
  std::string title = s.title, tmp;
  for (char& c : title)
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  if (title.size() > 200) title = clip_text(title, 200) + "…";
  Value header(Object{{"type", "session"}, {"version", kVersion}, {"cwd", s.cwd}, {"provider", s.provider},
                      {"model", s.model}, {"effort", s.effort}, {"title", title}});
  if (!s.handoff.id.empty()) {
    header.set("handoff_from", s.handoff.id);
    header.set("handoff_turns", s.handoff.turns);
  }
  const std::string text = header.dump() + "\n" +
                           Value(Object{{"type", "setup"}, {"code", s.code}, {"cache_id", s.cache_id}, {"system", s.system},
                                        {"tools", s.tools}})
                               .dump() + "\n";
  if (!start(tmp, error)) return false;
  if (!write_at(fd_, text, 0)) {
    error = "cannot write " + path_ + ": " + std::strerror(errno);
    discard(tmp);
    return false;
  }
  return publish(tmp, static_cast<int64_t>(text.size()), error);
}

bool SessionLog::open(const std::string& id, SavedSession& s, std::string& error) {
  bool incomplete = false;
  id_ = id;
  fd_ = open_file(id, O_RDWR, path_, incomplete, error);
  if (fd_ < 0) return false;
  auto fail = [&](const std::string& why) {
    error = why;
    close(fd_);
    fd_ = -1;
    return false;
  };
  if (fchmod(fd_, 0600) != 0) return fail("cannot open session " + id + ": " + std::strerror(errno));
  if (flock(fd_, LOCK_EX | LOCK_NB) != 0)
    return fail(errno == EWOULDBLOCK ? "session " + id + " is open in another serane"
                                     : "cannot lock session " + id + ": " + std::strerror(errno));
  // It may have been marked while we waited for the lock.
  struct stat st {}, named {};
  if (!incomplete && lstat(path_.c_str(), &named) != 0) incomplete = true;
  std::string problem;
  if (!load(fd_, kNoLimit, s, nullptr, size_, problem)) return fail("cannot open session " + id + ": " + problem);

  // The rest is a record that was being written when ax stopped.
  if (fstat(fd_, &st) != 0 || (st.st_size > size_ && ftruncate(fd_, static_cast<off_t>(size_)) != 0))
    return fail("cannot open session " + id + ": " + std::strerror(errno));
  s.gap = s.gap || incomplete;
  return true;
}

bool SessionLog::fork(const std::string& id, size_t turns, bool ours, SavedSession& s, std::string& error) {
  std::string from_path, tmp, problem;
  bool incomplete = false;
  const int from = open_file(id, O_RDONLY, from_path, incomplete, error);
  if (from < 0) return false;
  auto fail = [&](const std::string& why) {
    error = why;
    close(from);
    discard(tmp);
    return false;
  };
  const bool in_use = !ours && flock(from, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;

  // The records only ever grow, so what we read now stays the same even if it's in use.
  Chat chat;
  int64_t end = 0;
  if (!load(from, kNoLimit, s, &chat, end, problem)) return fail("cannot open session " + id + ": " + problem);
  const size_t count = chat.turns.size();
  if (turns > count)
    return fail("session " + id + " only has " + std::to_string(count) + (count == 1 ? " turn" : " turns"));
  if (turns == 0) turns = count;
  const bool whole = turns == count;
  if (whole && in_use && (!unfinished_results(s).empty() || (!s.messages.empty() && s.messages.back()["role"].as_str() == "user")))
    return fail("session " + id + " is in the middle of a turn in another serane; wait for it, or keep fewer turns");
  const int64_t cut = whole ? end : chat.turns[turns].start;

  // Everything after the first line is copied as it is, so all of it is exactly what was sent before.
  std::string header;
  int64_t unused = 0;
  read_lines(from, kMaxRecord, kNoLimit, [&](const std::string& line) {
    header = line;
    return false;
  }, unused);
  const int64_t body = static_cast<int64_t>(header.size()) + 1;
  Value h;
  if (!json::try_parse(header, h)) return fail("cannot open session " + id + ": line 1 is damaged");
  h.set("forked_from", id);
  h.set("forked_turns", turns);
  if (!start(tmp, problem)) return fail(problem);
  header = h.dump() + "\n";
  int64_t size = static_cast<int64_t>(header.size());
  bool ok = write_at(fd_, header, 0);
  std::string buf(65536, '\0');
  for (int64_t pos = body; ok && pos < cut;) {
    const ssize_t n = pread(from, buf.data(), static_cast<size_t>(std::min<int64_t>(65536, cut - pos)), static_cast<off_t>(pos));
    if (n < 0 && errno == EINTR) continue;
    if (n == 0) errno = EIO;
    ok = n > 0 && write_at(fd_, buf.substr(0, static_cast<size_t>(n)), size);
    if (ok) pos += n, size += n;
  }
  if (!ok) return fail("cannot copy session " + id + ": " + std::strerror(errno));
  if (!load(fd_, kNoLimit, s, nullptr, end, problem) || end != size)
    return fail("cannot copy session " + id + (problem.empty() ? "" : ": " + problem));
  if (!publish(tmp, size, problem)) return fail(problem);
  s.gap = s.gap || (incomplete && whole);
  close(from);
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
  error = std::strerror(errno);
  mark_incomplete();
  if (ftruncate(fd_, static_cast<off_t>(size_)) != 0) error += "; its last record may be damaged";
  close(fd_);
  fd_ = -1;
  return false;
}

// By its name, since that works on a full disk.
void SessionLog::mark_incomplete() { rename(path_.c_str(), (path_ + kIncompleteExt).c_str()); }

void SessionLog::clear_mark() { rename((path_ + kIncompleteExt).c_str(), path_.c_str()); }

namespace {

bool read_info(int fd, SessionInfo& info) {
  struct stat st {};
  if (!own_file(fd) || fstat(fd, &st) != 0) return false;
  Value r;
  int64_t end = 0;
  read_lines(fd, kMaxHeader + 65536, kNoLimit, [&](const std::string& line) {
    json::try_parse(line, r);
    return false;
  }, end);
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

}  // namespace

std::vector<SessionInfo> list_sessions(const std::string& cwd) {
  std::vector<SessionInfo> out;
  std::string error;
  const std::string dir = sessions_dir(false, error);
  DIR* d = dir.empty() ? nullptr : opendir(dir.c_str());
  if (!d) return out;
  while (const dirent* e = readdir(d)) {
    SessionInfo info;
    info.id = e->d_name;
    for (const char* ext : {kIncompleteExt, kExt}) {
      const size_t n = std::strlen(ext);
      if (info.id.size() > n && info.id.compare(info.id.size() - n, n, ext) == 0) info.id.resize(info.id.size() - n);
    }
    if (info.id == e->d_name || !valid_id(info.id)) continue;
    const int fd = ::open((dir + "/" + e->d_name).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    if (read_info(fd, info) && (cwd.empty() || info.cwd == cwd)) out.push_back(std::move(info));
    close(fd);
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
  const int fd = open_file(id, O_RDONLY, path, incomplete, error);
  if (fd < 0) return false;
  info = {};
  info.id = id;
  const bool ok = read_info(fd, info);
  close(fd);
  if (!ok) error = "cannot open session " + id + ": line 1 is damaged";
  return ok;
}

bool read_chat(const std::string& id, Chat& chat, std::string& error) {
  std::string path, problem;
  chat = {};
  const int fd = open_file(id, O_RDONLY, path, chat.incomplete, error);
  if (fd < 0) return false;
  SavedSession s;
  int64_t end = 0;
  const bool ok = read_info(fd, chat.info) && load(fd, kNoLimit, s, &chat, end, problem);
  close(fd);
  chat.info.id = id;
  chat.info.model = s.model;
  if (!ok) error = "cannot open session " + id + ": " + (problem.empty() ? "line 1 is damaged" : problem);
  return ok;
}

Array unfinished_results(const SavedSession& s) {
  Array out;
  if (s.messages.empty() || s.messages.back()["role"].as_str() != "assistant") return out;
  for (const Value& call : s.messages.back()["content"].items()) {
    if (call["type"].as_str() != "tool_use") continue;
    const std::string& id = call["id"].as_str();
    const auto done = std::find_if(s.results.begin(), s.results.end(),
                                   [&](const Value& r) { return r["tool_use_id"].as_str() == id; });
    if (done != s.results.end()) {
      out.push_back(*done);
      continue;
    }
    const char* text = s.started.count(id) || s.gap
                           ? "Outcome unknown: serane stopped before this call's result was saved. It may have finished, stopped "
                             "partway or never started. Check what it did before running it again."
                           : "Not run: serane stopped before this call started.";
    out.push_back(Value(Object{{"type", "tool_result"}, {"tool_use_id", id}, {"content", text}, {"is_error", true}}));
  }
  return out;
}

}  // namespace ax
