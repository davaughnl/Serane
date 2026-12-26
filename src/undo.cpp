#include "undo_internal.hpp"

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <iterator>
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

// The top of the git work tree that `cwd` is in, or "".
std::string work_tree_top(const std::string& cwd) {
  std::vector<std::string> command = plain_git();
  command.insert(command.end(), {"rev-parse", "--show-toplevel"});
  std::string top;
  const ProcResult r = run_process(command, cwd, 5000, nullptr, git_safe_env(),
                                   [&](std::string_view s) { top.append(s); return top.size() < 8192; });
  if (!r.spawn_error.empty() || r.code != 0 || top.empty() || top[0] != '/') return "";
  if (top.back() == '\n') top.pop_back();
  return top;
}

// The repository around `cwd` if it doesn't take in the home folder, else `cwd` itself.
fs::path project_root(const fs::path& cwd, const fs::path& home) {
  const std::string top = work_tree_top(cwd.string());
  if (top.empty()) return cwd;
  std::error_code ec;
  const fs::path found = fs::canonical(top, ec);
  return !ec && path_inside(cwd, found) && !path_inside(home, found) ? found : cwd;
}

// When the last turn that changed files from the folder `cwd` was saved in `dir`, or 0.
int64_t last_turn_from(const std::string& dir, const std::string& cwd) {
  const std::string mark = dir + "/from-" + hash_text(cwd);
  struct stat st {};
  std::string from;
  const bool ours = lstat(mark.c_str(), &st) == 0 && S_ISREG(st.st_mode) && current_text(mark, from) && from == cwd;
  return ours ? ns(st, false) : 0;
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
  YieldWatch(std::string wanted, std::atomic<bool>& cancel, bool enabled) {
    thread_ = std::thread([this, wanted = std::move(wanted), &cancel, enabled] {
      block_sigint();
      while (!done_ && enabled) {
        if (exists(wanted)) cancel = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    });
  }
  ~YieldWatch() {
    done_ = true;
    thread_.join();
  }

 private:
  std::atomic<bool> done_{false};
  std::thread thread_;
};

// The turn a save belongs to, or "".
std::string turn_of(const Undo::Point& p) {
  if (p.kind == "step") return p.turn;
  return p.kind == "undo" || p.kind == "redo" ? p.of : std::string();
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
  out.emplace_back("GIT_CONFIG_COUNT", std::to_string(std::size(kConfig)));
  if (!shallow_.empty()) out.emplace_back("GIT_SHALLOW_FILE", shallow_);
  for (size_t i = 0; i < std::size(kConfig); ++i) {
    out.emplace_back("GIT_CONFIG_KEY_" + std::to_string(i), kConfig[i].first);
    out.emplace_back("GIT_CONFIG_VALUE_" + std::to_string(i), kConfig[i].second);
  }
  return out;
}

bool Undo::git(const std::vector<std::string>& args, const std::string& input, const Sink& sink, std::string& error,
               const std::atomic<bool>* cancel, bool ours) const {
  std::vector<std::string> argv = ours ? std::vector<std::string>{"git"} : plain_git();
  argv.insert(argv.end(), args.begin(), args.end());
  const Fd in{input.empty() ? -1 : temp_fd(dir_, input)};
  const Fd err{temp_fd(dir_, "")};
  if ((in.fd < 0 && !input.empty()) || err.fd < 0) {
    error = std::string("cannot write to ") + dir_ + ": " + std::strerror(errno);
    return false;
  }
  const ProcResult r = run_process(argv, root_, kGitMs, cancel, ours ? env() : git_safe_env(), sink, false, in.fd, err.fd);
  if (r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted) return true;
  if (!r.spawn_error.empty()) error = r.spawn_error;
  else if (r.interrupted) error = "interrupted";
  else if (r.timed_out) error = "git took too long";
  else {
    char said[400];
    const ssize_t n = pread(err.fd, said, sizeof said, 0);
    error = "git " + args[0] + " failed";
    if (n > 0) error += ": " + one_line(std::string(said, static_cast<size_t>(n)), 300);
  }
  return false;
}

bool Undo::git(const std::vector<std::string>& args, const std::string& input, std::string& output, std::string& error,
               const std::atomic<bool>* cancel, bool ours) const {
  output.clear();
  return git(args, input, [&](std::string_view s) { output.append(s); return true; }, error, cancel, ours);
}

// Finds the project and where its saves go. Makes nothing.
bool Undo::open(std::string& error) {
  if (!root_.empty() || !problem_.empty()) {
    error = problem_;
    return problem_.empty();
  }
  const auto no = [&](const char* why) {
    error = problem_ = why;
    return false;
  };
  std::error_code ec;
  const fs::path cwd = fs::canonical(cwd_, ec);
  if (ec) return no("this folder can't be read");
  const std::string home_dir = expand_home("~");
  if (home_dir.empty() || home_dir[0] != '/') return no("HOME isn't set");
  if (which("git").empty()) return no("it needs git");
  const fs::path home = fs::weakly_canonical(home_dir, ec);
  if (ec || path_inside(home, cwd)) return no("it doesn't work in your home folder, or one that contains it");

  const fs::path root = project_root(cwd, home);
  cwd_ = cwd.string();
  root_ = root.string();
  dir_ = expand_home("~/.serane/undo/") + saves_name(root);
  return true;
}

std::unique_ptr<Undo> Undo::elsewhere() {
  std::string error;
  if (!open(error)) return nullptr;
  std::error_code ec;
  const fs::path home = fs::weakly_canonical(expand_home("~"), ec);
  if (ec) return nullptr;
  const fs::path all = fs::path(dir_).parent_path();
  int64_t latest = last_turn_from(dir_, cwd_);
  std::unique_ptr<Undo> out;
  for (fs::path root = cwd_; !path_inside(home, root); root = root.parent_path()) {
    const std::string dir = (all / saves_name(root)).string();
    if (dir == dir_) continue;
    const int64_t when = last_turn_from(dir, cwd_);
    std::string saved;
    if (when <= latest || !current_text(dir + "/root", saved) || saved != root.string()) continue;
    latest = when;
    out = std::make_unique<Undo>(cwd_);
    out->root_ = root.string();
    out->dir_ = dir;
  }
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
  const fs::path undo = fs::path(dir_).parent_path();
  mkdir(undo.parent_path().c_str(), 0700);
  if (!private_dir(undo.string(), error) || !private_dir(dir_, error)) return false;
  Lock lock(dir_, error);
  if (!lock) return false;
  std::string root;
  if (current_text(dir_ + "/root", root)) {
    if (root != root_) {
      error = dir_ + " is for another folder";
      return false;
    }
    return ready_ = true;
  }
  // "root" is written last, so if this is cut short it is done again. The attributes come before any
  // .gitattributes in the project, so files are saved exactly as they are.
  return ready_ = init_repository(dir_, error) &&
                  write_all(dir_ + "/info/attributes", "* -text -eol -crlf -filter -ident -working-tree-encoding\n", error) &&
                  write_all(dir_ + "/root", root_, error);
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
  const auto setting = [](const char* name, double normal) {
    const char* text = std::getenv(name);
    if (!text) return normal;
    char* end = nullptr;
    const double v = std::strtod(text, &end);
    return end != text && *end == '\0' && v > 0 && v < 1e6 ? v : normal;
  };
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
  std::string error, report;
  bool cleaned = false;
  const int64_t size_then = size_after_clean_up(dir_, &cleaned);
  bool due = std::time(nullptr) - modified(dir_ + (cleaned ? "/cleaned" : "/root")) > kDay;
  if (!due) {
    if (!git({"count-objects", "-v"}, "", report, error)) return;
    const int64_t loose = counted(report, "size") * 1024, total = loose + counted(report, "size-pack") * 1024;
    // If it is still over the limit after a clean-up, what is left can't be dropped yet. Don't keep trying.
    due = counted(report, "count") > kMaxLooseFiles || loose > kMaxLoose ||
          (total > limits().project && total > size_then / 4 * 5);
  }
  const std::string self = own_path();
  if (due && !self.empty()) start_detached({self, "undo-cleanup"}, root_);
}

bool Undo::clean_up(std::string& error) {
  if (!open(error)) return false;
  const auto lower_priority = [] { setpriority(PRIO_PROCESS, 0, 10); };
  const Limits limits = Undo::limits();
  if (!is_first()) {
    // Once there is twice as much as there should be, finish it, and let the saves wait. Otherwise turns
    // that follow each other closely could stop every clean-up, and there would be no limit.
    const auto too_big = [&] {
      const int64_t after = size_after_clean_up(dir_), size = disk_size(dir_);
      return size > 2 * limits.project && size > after / 4 * 5;
    };
    const bool finish = too_big();
    if (!finish) lower_priority();  // but not while a turn may be waiting for it
    std::string busy;
    Lock lock(dir_, busy, nullptr, finish);
    if (!lock || (finish && !too_big())) return true;  // another one is doing it, or just did
    std::atomic<bool> cancel{false};
    bool ok;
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

std::vector<size_t> Undo::cuts(const std::vector<Point>& points) {
  std::map<std::string, std::pair<size_t, size_t>> spans;  // the first and last save of each turn
  for (size_t i = 0; i < points.size(); ++i)
    if (const std::string turn = turn_of(points[i]); !turn.empty())
      spans.emplace(turn, std::make_pair(i, i)).first->second.second = i;

  // `end`: where the latest turns, and saves outside turns, that are always kept begin.
  size_t end = points.size(), kept = 0;
  std::set<std::string> seen;
  for (size_t i = points.size(); i-- > 0 && kept < kKeep;) {
    const std::string turn = turn_of(points[i]);
    if (!turn.empty() && !seen.insert(turn).second) continue;
    end = std::min(end, turn.empty() ? i : spans[turn].first);
    ++kept;
  }
  if (kept < kKeep) return {};

  std::vector<int> change(points.size() + 1);  // in the number of turns a cut would split, at each save
  for (const auto& [turn, span] : spans) {
    ++change[span.first];
    --change[span.second];
  }
  std::vector<size_t> out;
  int splits = change[0];
  for (size_t i = 1; i < end; ++i) {  // the save at `end` needs the one before it
    splits += change[i];
    if (splits == 0) out.push_back(i);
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
  // Only safe with the lock, since it deletes whatever no save needs. If this ax is killed, git keeps
  // the lock until it has finished, because it has the same open file as its input.
  const auto pack = [&] {
    std::error_code ec;
    fs::remove(dir_ + "/objects/info/commit-graph", ec);
    remove_tree(dir_ + "/objects/info/commit-graphs");
    const ProcResult r = run_process({"git", "gc", "--quiet", "--prune=now"}, root_, kCleanMs, &cancel, env(), {}, false, lock.fd());
    if (r.spawn_error.empty() && r.code == 0 && !r.interrupted && !r.timed_out) return true;
    error = r.spawn_error.empty() ? "git gc failed: " + one_line(r.output, 300) : r.spawn_error;
    return false;
  };
  if (!load()) return false;

  // Keep the last save before the oldest time that can be gone back to: it is how things were then.
  size_t first = 0;
  const std::time_t oldest = std::time(nullptr) - limits.seconds;
  for (const size_t i : cuts(points))
    if (points[i].when <= oldest) first = i;
  if (first > 0 && (!cut(points, first, error) || !load())) return false;
  if (!pack()) return false;

  int64_t size = disk_size(dir_);
  const std::vector<size_t> possible = cuts(points);
  if (size > limits.project && !possible.empty()) {
    // How much would be left if it were cut there. Well below the limit, so this isn't needed again soon.
    const std::string path = dir_ + "/shallow-test";
    bool failed = false;
    const auto fits = [&](size_t i) {
      std::string out;
      failed = failed || cancel || !write_all(path, points[i].id + "\n", error);
      if (failed) return true;
      shallow_ = path;
      failed = !git({"rev-list", "--objects", "--disk-usage", kRef}, "", out, error, &cancel);
      shallow_.clear();
      return failed || std::atoll(out.c_str()) <= limits.project / 10 * 7;
    };
    const auto at = std::partition_point(possible.begin(), possible.end(), [&](size_t i) { return !fits(i); });
    unlink(path.c_str());
    if (failed || !cut(points, at == possible.end() ? possible.back() : *at, error) || !pack()) return false;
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
