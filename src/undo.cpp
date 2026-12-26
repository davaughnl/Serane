#include "undo_internal.hpp"

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <iterator>
#include <map>
#include <optional>
#include <random>

#include "file_io.hpp"
#include "run_process.hpp"
#include "shell_policy.hpp"

namespace ax {
namespace fs = std::filesystem;
using namespace undo_detail;

namespace {

// git settings for saving: files go in exactly as they are, and no hook, monitor or signing runs.
constexpr std::pair<const char*, const char*> kConfig[] = {
    {"core.bare", "false"},          {"core.autocrlf", "false"},    {"core.safecrlf", "false"},
    {"core.symlinks", "true"},       {"core.filemode", "true"},     {"core.precomposeunicode", "false"},
    {"core.ignorecase", "false"},    {"core.fsmonitor", "false"},   {"core.untrackedcache", "false"},
    {"core.hooksPath", "/dev/null"}, {"core.compression", "1"},     {"core.attributesFile", "/dev/null"},
    {"commit.gpgsign", "false"},     {"gc.autoDetach", "false"},    {"core.logAllRefUpdates", "false"},
    // A commit graph would still list the saves that have been dropped.
    {"core.commitGraph", "false"},   {"gc.writeCommitGraph", "false"}};

// What git gets whatever the project: nothing from the user's own setup.
constexpr std::pair<const char*, const char*> kIsolated[] = {
    {"GIT_ALTERNATE_OBJECT_DIRECTORIES", ""}, {"GIT_NAMESPACE", ""},
    {"GIT_CONFIG_GLOBAL", "/dev/null"},       {"GIT_CONFIG_NOSYSTEM", "1"},
    {"GIT_CONFIG_PARAMETERS", ""},            {"GIT_ATTR_NOSYSTEM", "1"},
    {"GIT_NO_REPLACE_OBJECTS", "1"},          {"GIT_LITERAL_PATHSPECS", "1"},
    {"GIT_ALLOW_PROTOCOL", "none"},           {"GIT_AUTHOR_NAME", "serane"},
    {"GIT_AUTHOR_EMAIL", "serane@localhost"}, {"GIT_COMMITTER_NAME", "serane"},
    {"GIT_COMMITTER_EMAIL", "serane@localhost"}, {"LC_ALL", "C"}};

// A file descriptor that closes itself; -1 is none.
struct Fd {
  int fd;
  ~Fd() {
    if (fd >= 0) close(fd);
  }
};

// Sets the file's time to now, creating it if need be.
void touch(const std::string& path) {
  const Fd file{::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600)};
  if (file.fd >= 0) futimes(file.fd, nullptr);
}

bool exists(const std::string& path) { return access(path.c_str(), F_OK) == 0; }

// Runs git and keeps what it prints. It must succeed within `ms`, and print less than `max`.
std::optional<std::string> ask_git(const std::vector<std::string>& args, const std::string& cwd, long ms, size_t max) {
  std::vector<std::string> command = plain_git();
  command.insert(command.end(), args.begin(), args.end());
  std::string said;
  const ProcResult r = run_process(command, cwd, ms, nullptr, git_safe_env(), [&](std::string_view s) {
    said += s;
    return said.size() < max;
  });
  if (!r.spawn_error.empty() || r.code != 0) return std::nullopt;
  return said;
}

// The top of the git work tree that `cwd` is in, or "".
std::string work_tree_top(const std::string& cwd) {
  std::string top = ask_git({"rev-parse", "--show-toplevel"}, cwd, 5000, 8192).value_or("");
  if (!top.starts_with('/')) return "";
  if (top.ends_with('\n')) top.pop_back();
  return top;
}

// The repository around `cwd` if it doesn't take in the home folder, else `cwd` itself.
fs::path project_root(const fs::path& cwd, const fs::path& home) {
  const std::string top = work_tree_top(cwd.string());
  std::error_code ec;
  if (top.empty()) return cwd;
  const fs::path found = fs::canonical(top, ec);
  if (ec || !path_inside(cwd, found) || path_inside(home, found)) return cwd;
  return found;
}

// A project's folder and the one its work starts from, both as they really are.
struct Project {
  std::string cwd, root;
};

// Why the project in `folder` can't have saves, or null with `out` filled in.
const char* find_project(const std::string& folder, Project& out) {
  std::error_code ec;
  const fs::path cwd = fs::canonical(folder, ec);
  if (ec) return "this folder can't be read";
  const std::string home_dir = expand_home("~");
  if (!home_dir.starts_with('/')) return "HOME isn't set";
  if (which("git").empty()) return "it needs git";
  const fs::path home = fs::weakly_canonical(home_dir, ec);
  if (ec || path_inside(home, cwd)) return "it doesn't work in your home folder, or one that contains it";
  out = {cwd.string(), project_root(cwd, home).string()};
  return nullptr;
}

// When the last turn that changed files from the folder `cwd` was saved in `dir`, or 0.
int64_t last_turn_from(const std::string& dir, const std::string& cwd) {
  const std::string mark = dir + "/from-" + hash_text(cwd);
  struct stat st {};
  std::string from;
  const bool ours = lstat(mark.c_str(), &st) == 0 && S_ISREG(st.st_mode) && current_text(mark, from) && from == cwd;
  return ours ? to_stamp(st).mtime_ns : 0;
}

bool init_repository(const std::string& dir, std::string& error) {
  // git won't make a bare repository if GIT_WORK_TREE is set. With "env -u", GIT_DIR is unset too, but
  // then it uses the folder it is given.
  std::vector<std::string> command = plain_git();
  command.insert(command.end(), {"init", "--quiet", "--bare", "--template=", dir});
  const ProcResult r = run_process(command, dir, kGitMs, nullptr,
                                   {{"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_COUNT", "0"},
                                    {"GIT_CONFIG_PARAMETERS", ""}, {"GIT_DIR", dir}, {"GIT_OBJECT_DIRECTORY", dir + "/objects"},
                                    {"GIT_DEFAULT_HASH", "sha1"}});
  if (r.spawn_error.empty() && r.code == 0) return true;
  error = "git init failed: " + one_line(r.output, 300);
  return false;
}

// One number from `git count-objects -v`.
int64_t counted(const std::string& report, const std::string& name) {
  const std::string lines = "\n" + report, label = "\n" + name + ": ";
  const size_t at = lines.find(label);
  return at == std::string::npos ? 0 : static_cast<int64_t>(std::atoll(lines.c_str() + at + label.size()));
}

// How big the saves were after the last clean-up, as it wrote to "cleaned".
int64_t size_after_clean_up(const std::string& dir, bool* cleaned = nullptr) {
  std::string text;
  const bool read = current_text(dir + "/cleaned", text);
  if (cleaned) *cleaned = read;
  return std::atoll(text.c_str());
}

// Starts a program that carries on when ax exits.
void start_detached(const std::vector<std::string>& argv, const std::string& cwd) {
  const Fd null{::open("/dev/null", O_RDWR | O_CLOEXEC)};
  if (null.fd < 0) return;
  SpawnSpec spec;
  spec.argv = argv;
  spec.cwd = cwd;
  spec.new_session = true;  // so it isn't stopped with ax
  spec.stdin_fd = spec.stdout_fd = spec.stderr_fd = null.fd;
  std::string error;
  const pid_t pid = spawn_child(spec, error);
  if (pid <= 0) return;
  std::thread([pid] {
    block_sigint();
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
  }).detach();
}

// Sets `cancel` once another ax asks for the saves, until destroyed.
class YieldWatch {
 public:
  YieldWatch(std::string wanted, std::atomic<bool>& cancel, bool enabled)
      : thread_([this, wanted = std::move(wanted), &cancel, enabled] { watch(wanted, cancel, enabled); }) {}
  ~YieldWatch() {
    done_ = true;
    thread_.join();
  }

 private:
  void watch(const std::string& wanted, std::atomic<bool>& cancel, bool enabled) const {
    block_sigint();
    while (enabled && !done_) {
      if (exists(wanted)) cancel = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

  std::atomic<bool> done_{false};
  std::thread thread_;  // after done_, which it reads
};

// The turn a save belongs to, or "".
std::string turn_of(const Undo::Point& p) {
  if (p.kind == "step") return p.turn;
  if (p.kind == "undo" || p.kind == "redo") return p.of;
  return "";
}

// The first and last save of a turn.
struct Span {
  size_t first, last;
};

std::map<std::string, Span> turn_spans(const std::vector<Undo::Point>& points) {
  std::map<std::string, Span> spans;
  for (size_t i = 0; i < points.size(); ++i)
    if (const std::string turn = turn_of(points[i]); !turn.empty())
      spans.try_emplace(turn, Span{i, i}).first->second.last = i;
  return spans;
}

// Where the latest turns, and saves outside turns, that are always kept begin. Nothing if there are too few.
std::optional<size_t> kept_from(const std::vector<Undo::Point>& points, const std::map<std::string, Span>& spans) {
  size_t from = points.size(), kept = 0;
  for (size_t i = points.size(); i-- > 0 && kept < kKeep;) {
    const std::string turn = turn_of(points[i]);
    size_t start = i;
    if (!turn.empty()) {
      const Span& span = spans.at(turn);
      if (i != span.last) continue;  // counted at its last save
      start = span.first;
    }
    from = std::min(from, start);
    ++kept;
  }
  if (kept < kKeep) return std::nullopt;
  return from;
}

// Deletes whatever no save needs. Only safe with the lock. If this ax is killed, git keeps the lock until it has
// finished, because it has the same open file as its input.
bool pack(const std::string& dir, const std::string& root, const EnvList& env, int lock_fd,
          const std::atomic<bool>& cancel, std::string& error) {
  std::error_code ec;
  fs::remove(dir + "/objects/info/commit-graph", ec);
  fs::remove_all(dir + "/objects/info/commit-graphs", ec);
  const ProcResult r = run_process({"git", "gc", "--quiet", "--prune=now"}, root, kCleanMs, &cancel, env, {}, false, lock_fd);
  if (!r.spawn_error.empty()) {
    error = r.spawn_error;
    return false;
  }
  if (r.code == 0 && !r.interrupted && !r.timed_out) return true;
  error = "git gc failed: " + one_line(r.output, 300);
  return false;
}

// What a git command that didn't succeed has to say. `errors` is the file its errors went to.
std::string git_failure(const ProcResult& r, const std::string& command, int errors) {
  if (!r.spawn_error.empty()) return r.spawn_error;
  if (r.interrupted) return "interrupted";
  if (r.timed_out) return "git took too long";
  char said[400];
  const ssize_t n = pread(errors, said, sizeof said, 0);
  std::string out = "git " + command + " failed";
  if (n > 0) out += ": " + one_line(std::string(said, static_cast<size_t>(n)), 300);
  return out;
}

// A number from the environment above 0 and below a million, or `normal`.
double setting(const char* name, double normal) {
  const char* text = std::getenv(name);
  if (!text) return normal;
  char* end = nullptr;
  const double v = std::strtod(text, &end);
  const bool number = end != text && *end == '\0';
  return number && v > 0 && v < 1e6 ? v : normal;
}

// Another project's saves.
struct OtherSaves {
  std::string path;
  std::time_t used;
  int64_t size;
};

void remove_tree(const std::string& path) {
  std::error_code ignored;
  fs::remove_all(path, ignored);
}

// The other projects' saves next to `own`, the least recently used first. Finishes deletions that were cut short.
std::vector<OtherSaves> other_saves(const std::string& own) {
  std::vector<OtherSaves> out;
  std::error_code ec;
  for (fs::directory_iterator it(fs::path(own).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
    const std::string path = it->path().string();
    struct stat st {};
    if (path == own || lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) continue;
    if (it->path().filename().string().find(kDeleting) != std::string::npos) remove_tree(path);
    else if (exists(path + "/root") && exists(path + "/objects")) out.push_back({path, last_used(path), disk_size(path)});
  }
  std::sort(out.begin(), out.end(), [](const OtherSaves& a, const OtherSaves& b) { return a.used < b.used; });
  return out;
}

}  // namespace

std::string Undo::new_turn() {
  std::random_device rnd;
  char buf[24];
  std::snprintf(buf, sizeof buf, "%08x%08x", rnd(), rnd());
  return buf;
}

EnvList Undo::env() const {
  EnvList out = {{"GIT_DIR", dir_},
                 {"GIT_COMMON_DIR", dir_},
                 {"GIT_WORK_TREE", root_},
                 {"GIT_INDEX_FILE", dir_ + "/index"},
                 {"GIT_OBJECT_DIRECTORY", dir_ + "/objects"}};
  out.insert(out.end(), std::begin(kIsolated), std::end(kIsolated));
  if (!shallow_.empty()) out.emplace_back("GIT_SHALLOW_FILE", shallow_);
  int count = 0;
  for (const auto& [key, value] : kConfig) {
    const std::string number = std::to_string(count++);
    out.emplace_back("GIT_CONFIG_KEY_" + number, key);
    out.emplace_back("GIT_CONFIG_VALUE_" + number, value);
  }
  out.emplace_back("GIT_CONFIG_COUNT", std::to_string(count));
  return out;
}

bool Undo::git(const std::vector<std::string>& args, const std::string& input, const Sink& sink, std::string& error,
               const std::atomic<bool>* cancel, bool ours) const {
  std::vector<std::string> argv = ours ? std::vector<std::string>{"git"} : plain_git();
  argv.insert(argv.end(), args.begin(), args.end());
  const bool has_input = !input.empty();
  const Fd in{has_input ? temp_fd(dir_, input) : -1};
  const Fd err{temp_fd(dir_, "")};
  if ((has_input && in.fd < 0) || err.fd < 0) {
    error = "cannot write to " + dir_ + ": " + std::strerror(errno);
    return false;
  }
  const ProcResult r = run_process(argv, root_, kGitMs, cancel, ours ? env() : git_safe_env(), sink, false, in.fd, err.fd);
  if (r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted) return true;
  error = git_failure(r, args[0], err.fd);
  return false;
}

bool Undo::git(const std::vector<std::string>& args, const std::string& input, std::string& output, std::string& error,
               const std::atomic<bool>* cancel, bool ours) const {
  output.clear();
  const Sink append = [&](std::string_view s) {
    output += s;
    return true;
  };
  return git(args, input, append, error, cancel, ours);
}

// Finds the project and where its saves go. Makes nothing.
bool Undo::open(std::string& error) {
  if (root_.empty() && problem_.empty()) {
    Project project;
    if (const char* why = find_project(cwd_, project)) {
      problem_ = why;
    } else {
      cwd_ = project.cwd;
      root_ = project.root;
      dir_ = expand_home("~/.serane/undo/") + saves_name(root_);
    }
  }
  error = problem_;
  return problem_.empty();
}

std::unique_ptr<Undo> Undo::elsewhere() {
  std::string error;
  if (!open(error)) return nullptr;
  std::error_code ec;
  const fs::path home = fs::weakly_canonical(expand_home("~"), ec);
  if (ec) return nullptr;
  const fs::path all = fs::path(dir_).parent_path();
  // The folder above this one, or this one, whose saves had the latest turn from here.
  std::pair<std::string, std::string> found;  // its root and saves
  int64_t latest = last_turn_from(dir_, cwd_);
  for (fs::path root = cwd_; !path_inside(home, root); root = root.parent_path()) {
    const std::string dir = (all / saves_name(root)).string();
    if (dir == dir_) continue;
    const int64_t when = last_turn_from(dir, cwd_);
    std::string saved;
    if (when <= latest || !current_text(dir + "/root", saved) || saved != root.string()) continue;
    latest = when;
    found = {root.string(), dir};
  }
  if (found.first.empty()) return nullptr;
  auto out = std::make_unique<Undo>(cwd_);
  out->root_ = found.first;
  out->dir_ = found.second;
  return out;
}

bool Undo::is_first() {
  std::string error;
  return open(error) && !exists(dir_ + "/root");
}

bool Undo::prepare(std::string& error) {
  if (!open(error)) return false;
  if (ready_ && exists(dir_ + "/root")) return true;
  ready_ = false;
  const fs::path all = fs::path(dir_).parent_path();
  mkdir(all.parent_path().c_str(), 0700);
  if (!private_dir(all.string(), error) || !private_dir(dir_, error)) return false;
  const Lock lock(dir_, error);
  if (!lock) return false;
  std::string root;
  if (!current_text(dir_ + "/root", root)) {
    // "root" is written last, so if this is cut short it is done again. The attributes come before any
    // .gitattributes in the project, so files are saved exactly as they are.
    ready_ = init_repository(dir_, error) &&
             write_all(dir_ + "/info/attributes", "* -text -eol -crlf -filter -ident -working-tree-encoding\n", error) &&
             write_all(dir_ + "/root", root_, error);
  } else if (root != root_) {
    error = dir_ + " is for another folder";
  } else {
    ready_ = true;
  }
  return ready_;
}

std::unique_ptr<Undo::Lock> Undo::lock(std::string& error, const std::atomic<bool>* cancel) {
  // A second try, since another ax may have just deleted the saves because they hadn't been used for a long time.
  for (const bool last : {false, true}) {
    error.clear();
    if (!prepare(error)) return nullptr;
    auto held = std::make_unique<Lock>(dir_, error, cancel);
    const bool there = exists(dir_ + "/root");
    if (*held && there) {
      touch(dir_ + "/used");
      return held;
    }
    if (there || last) break;
    ready_ = false;
  }
  if (error.empty()) error = "its saved files have just been deleted";
  return nullptr;
}

// --- Keeping it small

Undo::Limits Undo::limits() {
  Limits out;
  out.total = static_cast<int64_t>(setting("SERANE_UNDO_GB", 5) * (1 << 30));
  out.project = out.total / 5;
  out.seconds = static_cast<int64_t>(setting("SERANE_UNDO_DAYS", 30) * static_cast<double>(kDay));
  return out;
}

Undo::Usage Undo::usage() {
  std::string error;
  if (!open(error)) return {};
  return {disk_size(dir_), disk_size(fs::path(dir_).parent_path().string())};
}

void Undo::tidy() {
  if (!ready_) return;
  bool cleaned = false;
  const int64_t size_then = size_after_clean_up(dir_, &cleaned);
  const auto too_much = [&] {
    std::string error, report;
    if (!git({"count-objects", "-v"}, "", report, error)) return false;
    const int64_t loose = counted(report, "size") * 1024, total = loose + counted(report, "size-pack") * 1024;
    if (counted(report, "count") > kMaxLooseFiles || loose > kMaxLoose) return true;
    // If it is still over the limit after a clean-up, what is left can't be dropped yet. Don't keep trying.
    return total > limits().project && total > size_then / 4 * 5;
  };
  const bool a_day_old = std::time(nullptr) - modified(dir_ + (cleaned ? "/cleaned" : "/root")) > kDay;
  if (!a_day_old && !too_much()) return;
  const std::string self = own_path();
  if (!self.empty()) start_detached({self, "undo-cleanup"}, root_);
}

bool Undo::clean_up(std::string& error) {
  if (!open(error)) return false;
  const auto lower_priority = [] { setpriority(PRIO_PROCESS, 0, 10); };
  const Limits limits = Undo::limits();
  // Once there is twice as much as there should be, finish it, and let the saves wait. Otherwise turns
  // that follow each other closely could stop every clean-up, and there would be no limit.
  const auto too_big = [&] {
    const int64_t after = size_after_clean_up(dir_), size = disk_size(dir_);
    return size > 2 * limits.project && size > after / 4 * 5;
  };
  if (!is_first()) {
    const bool finish = too_big();
    if (!finish) lower_priority();  // but not while a turn may be waiting for it
    std::string busy;
    const Lock lock(dir_, busy, nullptr, finish);
    if (!lock || (finish && !too_big())) return true;  // another one is doing it, or just did
    std::atomic<bool> cancel{false};
    bool ok = false;
    {
      const YieldWatch watch(dir_ + "/wanted", cancel, !finish);
      ok = clean_project(lock, limits, cancel, error);
    }
    if (cancel) return true;  // the next one will finish it
    if (!ok) return false;
  }
  lower_priority();
  clean_others(limits);
  return true;
}

// Where the saves can be cut: at points[i], keeping it and what follows.
std::vector<size_t> Undo::cuts(const std::vector<Point>& points) {
  const std::map<std::string, Span> spans = turn_spans(points);
  const std::optional<size_t> end = kept_from(points, spans);
  if (!end) return {};

  std::vector<size_t> ends(points.size(), 0);  // the last save of the turn that begins at each
  for (const auto& [turn, span] : spans) ends[span.first] = span.last;
  std::vector<size_t> out;
  size_t open_to = 0;  // of the turns begun so far. A turn needs the save before its first
  for (size_t i = 0; i < *end; ++i) {  // the save at `end` needs the one before it
    open_to = std::max(open_to, ends[i]);
    if (i > 0 && open_to <= i) out.push_back(i);
  }
  return out;
}

// Drops the saves before points[first].
bool Undo::cut(const std::vector<Point>& points, size_t first, std::string& error) {
  const std::string path = dir_ + "/shallow";
  std::string old;
  const bool had = current_text(path, old);
  if (!write_all(path, points[first].id + "\n", error)) return false;
  // Nothing is deleted until git sees exactly the saves that should be left. It lists the newest first.
  std::vector<Point> left;
  if (list_locked(left, error) && left.size() == points.size() - first && left.back().parent.empty() &&
      std::equal(left.rbegin(), left.rend(), points.begin() + static_cast<long>(first),
                 [](const Point& a, const Point& b) { return a.id == b.id; }))
    return true;
  if (error.empty()) error = "git didn't list the saves that should be left";
  std::string ignored;
  if (had) write_all(path, old, ignored);
  else unlink(path.c_str());
  return false;
}

bool Undo::clean_project(const Lock& lock, const Limits& limits, const std::atomic<bool>& cancel, std::string& error) {
  std::vector<Point> points;  // the oldest first
  const auto load = [&] {
    if (!list_locked(points, error)) return false;
    std::reverse(points.begin(), points.end());
    return true;
  };
  const auto repack = [&] { return pack(dir_, root_, env(), lock.fd(), cancel, error); };
  if (!load()) return false;

  // Keep the last save before the oldest time that can be gone back to: it is how things were then.
  const std::time_t oldest = std::time(nullptr) - limits.seconds;
  size_t first = 0;
  for (const size_t i : cuts(points))
    if (points[i].when <= oldest) first = i;
  if (first > 0 && (!cut(points, first, error) || !load())) return false;
  if (!repack()) return false;

  int64_t size = disk_size(dir_);
  const std::vector<size_t> possible = cuts(points);
  if (size > limits.project && !possible.empty()) {
    const std::string trial = dir_ + "/shallow-test";
    bool failed = false;
    // Whether what would be left if it were cut there is well below the limit, so this isn't needed again
    // soon. True on failure too, which ends the search.
    const auto fits = [&](size_t i) {
      failed = failed || cancel || !write_all(trial, points[i].id + "\n", error);
      if (failed) return true;
      std::string out;
      shallow_ = trial;
      failed = !git({"rev-list", "--objects", "--disk-usage", kRef}, "", out, error, &cancel);
      shallow_.clear();
      return failed || std::atoll(out.c_str()) <= limits.project / 10 * 7;
    };
    const auto at = std::partition_point(possible.begin(), possible.end(), [&](size_t i) { return !fits(i); });
    unlink(trial.c_str());
    if (failed || !cut(points, at == possible.end() ? possible.back() : *at, error) || !repack()) return false;
    size = disk_size(dir_);
  }
  return !cancel && write_all(dir_ + "/cleaned", std::to_string(size) + "\n", error);
}

void Undo::clean_others(const Limits& limits) const {
  const std::vector<OtherSaves> others = other_saves(dir_);
  int64_t total = disk_size(dir_);
  for (const OtherSaves& o : others) total += o.size;
  const std::time_t now = std::time(nullptr);
  for (const OtherSaves& o : others) {
    const int64_t unused = now - o.used;
    if (unused <= limits.seconds && (total <= limits.total || unused <= kDay)) continue;
    std::string error;
    Lock lock(o.path, error, nullptr, false);
    if (!lock || last_used(o.path) != o.used) continue;
    // Moved first, so it is never used while only part of it is left.
    const std::string gone = o.path + kDeleting + new_turn();
    if (rename(o.path.c_str(), gone.c_str()) != 0) continue;
    remove_tree(gone);
    total -= o.size;
  }
}

}  // namespace ax
