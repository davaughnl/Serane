#include "undo_internal.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <random>
#include <thread>
#include <tuple>

#include "term_ui.hpp"
#include "tools.hpp"
#include "run_process.hpp"
#include "shell_policy.hpp"
#include "file_io.hpp"


namespace ax {
namespace fs = std::filesystem;
using namespace undo_detail;

std::string Undo::new_turn() {
  std::random_device rnd;
  char buf[24];
  std::snprintf(buf, sizeof buf, "%08x%08x", rnd(), rnd());
  return buf;
}

// --- git

EnvList Undo::env() const {
  const std::vector<std::pair<const char*, const char*>> config = {
      {"core.bare", "false"},          {"core.autocrlf", "false"},    {"core.safecrlf", "false"},
      {"core.symlinks", "true"},       {"core.filemode", "true"},     {"core.precomposeunicode", "false"},
      {"core.ignorecase", "false"},    {"core.fsmonitor", "false"},   {"core.untrackedcache", "false"},
      {"core.hooksPath", "/dev/null"}, {"core.compression", "1"},     {"core.attributesFile", "/dev/null"},
      {"commit.gpgsign", "false"},     {"gc.autoDetach", "false"},    {"core.logAllRefUpdates", "false"},
      // It would still list the saves that have been dropped.
      {"core.commitGraph", "false"},   {"gc.writeCommitGraph", "false"}};
  EnvList out = {{"GIT_DIR", dir_},
                 {"GIT_COMMON_DIR", dir_},
                 {"GIT_WORK_TREE", root_},
                 {"GIT_INDEX_FILE", dir_ + "/index"},
                 {"GIT_OBJECT_DIRECTORY", dir_ + "/objects"},
                 {"GIT_ALTERNATE_OBJECT_DIRECTORIES", ""},
                 {"GIT_NAMESPACE", ""},
                 {"GIT_CONFIG_GLOBAL", "/dev/null"},
                 {"GIT_CONFIG_NOSYSTEM", "1"},
                 {"GIT_CONFIG_PARAMETERS", ""},
                 {"GIT_ATTR_NOSYSTEM", "1"},
                 {"GIT_NO_REPLACE_OBJECTS", "1"},
                 {"GIT_LITERAL_PATHSPECS", "1"},
                 {"GIT_ALLOW_PROTOCOL", "none"},
                 {"GIT_AUTHOR_NAME", "pikachu"},
                 {"GIT_AUTHOR_EMAIL", "pikachu@localhost"},
                 {"GIT_COMMITTER_NAME", "pikachu"},
                 {"GIT_COMMITTER_EMAIL", "pikachu@localhost"},
                 {"LC_ALL", "C"},
                 {"GIT_CONFIG_COUNT", std::to_string(config.size())}};
  if (!shallow_.empty()) out.emplace_back("GIT_SHALLOW_FILE", shallow_);
  for (size_t i = 0; i < config.size(); ++i) {
    out.emplace_back("GIT_CONFIG_KEY_" + std::to_string(i), config[i].first);
    out.emplace_back("GIT_CONFIG_VALUE_" + std::to_string(i), config[i].second);
  }
  return out;
}

bool Undo::git(const std::vector<std::string>& args, const std::string& input, const Sink& sink, std::string& error,
               const std::atomic<bool>* cancel, bool ours) const {
  std::vector<std::string> argv = ours ? std::vector<std::string>{"git"} : plain_git();
  argv.insert(argv.end(), args.begin(), args.end());
  const int in = input.empty() ? -1 : temp_fd(dir_, input);
  const int err = temp_fd(dir_, "");
  if ((in < 0 && !input.empty()) || err < 0) {
    error = std::string("cannot write to ") + dir_ + ": " + std::strerror(errno);
    if (in >= 0) close(in);
    if (err >= 0) close(err);
    return false;
  }
  const ProcResult r = run_process(argv, root_, kGitMs, cancel, ours ? env() : git_safe_env(), sink, false, in, err);
  if (in >= 0) close(in);
  char buf[400];
  const ssize_t n = pread(err, buf, sizeof buf, 0);
  close(err);
  if (r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted) return true;
  error = !r.spawn_error.empty() ? r.spawn_error
          : r.interrupted        ? "interrupted"
          : r.timed_out          ? "git took too long"
                                 : "git " + args[0] + " failed" + (n > 0 ? ": " + one_line(std::string(buf, static_cast<size_t>(n)), 300) : "");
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
  auto no = [&](const std::string& why) {
    root_.clear();
    error = problem_ = why;
    return false;
  };
  std::error_code ec;
  const fs::path cwd = fs::canonical(cwd_, ec);
  const std::string home_dir = expand_home("~");
  if (ec) return no("this folder can't be read");
  if (home_dir.empty() || home_dir[0] != '/') return no("HOME isn't set");
  if (which("git").empty()) return no("it needs git");
  const fs::path home = fs::weakly_canonical(home_dir, ec);
  if (ec || inside(home, cwd)) return no("it doesn't work in your home folder, or one that contains it");

  fs::path root = cwd;
  std::string top;
  std::vector<std::string> find_top = plain_git();
  find_top.insert(find_top.end(), {"rev-parse", "--show-toplevel"});
  const ProcResult r = run_process(find_top, cwd.string(), 5000, nullptr, git_safe_env(),
                                   [&](std::string_view s) { top.append(s); return top.size() < 8192; });
  if (r.spawn_error.empty() && r.code == 0 && !top.empty() && top[0] == '/') {
    if (top.back() == '\n') top.pop_back();
    const fs::path found = fs::canonical(top, ec);
    if (!ec && inside(cwd, found) && !inside(home, found)) root = found;
  }
  cwd_ = cwd.string();
  root_ = root.string();
  dir_ = expand_home("~/.pikachu/undo/") + saves_name(root);
  return true;
}

std::unique_ptr<Undo> Undo::elsewhere() {
  std::string error;
  if (!open(error)) return nullptr;
  const std::string mark = "/from-" + hash_text(cwd_), undo = fs::path(dir_).parent_path().string();
  // When the last turn that changed files from this folder was saved there, or 0.
  auto last_turn = [&](const std::string& dir) -> int64_t {
    struct stat st {};
    std::string from;
    return lstat((dir + mark).c_str(), &st) == 0 && S_ISREG(st.st_mode) && current_text(dir + mark, from) && from == cwd_ ? ns(st, false) : 0;
  };
  std::error_code ec;
  const fs::path home = fs::weakly_canonical(expand_home("~"), ec);
  if (ec) return nullptr;
  int64_t latest = last_turn(dir_);
  std::unique_ptr<Undo> out;
  for (fs::path root = cwd_; !inside(home, root); root = root.parent_path()) {
    const std::string dir = undo + "/" + saves_name(root);
    std::string saved;
    const int64_t when = dir == dir_ ? 0 : last_turn(dir);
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
  return open(error) && access((dir_ + "/root").c_str(), F_OK) != 0;
}

bool Undo::prepare(std::string& error) {
  if (!open(error)) return false;
  if (ready_ && access((dir_ + "/root").c_str(), F_OK) == 0) return true;
  ready_ = false;
  const std::string undo = fs::path(dir_).parent_path().string(), ax = fs::path(undo).parent_path().string();
  mkdir(ax.c_str(), 0700);
  if (!private_dir(undo, error) || !private_dir(dir_, error)) return false;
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
  // "root" is written last, so if this is cut short it is done again.
  // git won't make a bare repository if GIT_WORK_TREE is set. With "env -u", GIT_DIR is unset too, but
  // then it uses the folder it is given.
  std::vector<std::string> init = plain_git();
  init.insert(init.end(), {"init", "--quiet", "--bare", "--template=", dir_});
  const ProcResult r = run_process(init, dir_, kGitMs, nullptr,
                                   {{"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_COUNT", "0"},
                                    {"GIT_CONFIG_PARAMETERS", ""}, {"GIT_DIR", dir_}, {"GIT_OBJECT_DIRECTORY", dir_ + "/objects"},
                                    {"GIT_DEFAULT_HASH", "sha1"}});
  if (!r.spawn_error.empty() || r.code != 0) {
    error = "git init failed: " + one_line(r.output, 300);
    return false;
  }
  // This comes before any .gitattributes in the project, so files are saved exactly as they are.
  if (!write_all(dir_ + "/info/attributes", "* -text -eol -crlf -filter -ident -working-tree-encoding\n", error) ||
      !write_all(dir_ + "/root", root_, error))
    return false;
  return ready_ = true;
}

std::unique_ptr<Undo::Lock> Undo::lock(std::string& error, const std::atomic<bool>* cancel) {
  for (int attempt = 0;; ++attempt) {
    error.clear();
    if (!prepare(error)) return nullptr;
    auto held = std::make_unique<Lock>(dir_, error, cancel);
    const bool there = access((dir_ + "/root").c_str(), F_OK) == 0;
    if (*held && there) {
      const std::string used = dir_ + "/used";
      if (const int fd = ::open(used.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600); fd >= 0) {
        futimes(fd, nullptr);
        close(fd);
      }
      return held;
    }
    // Another ax may have just deleted them, because they hadn't been used for a long time.
    if (there || attempt > 0) {
      if (error.empty()) error = "its saved files have just been deleted";
      return nullptr;
    }
    ready_ = false;
  }
}

// --- Keeping it small

Undo::Limits Undo::limits() {
  auto value = [](const char* name, double normal) {
    const char* text = std::getenv(name);
    char* end = nullptr;
    const double v = text ? std::strtod(text, &end) : 0;
    return text && end != text && *end == '\0' && v > 0 && v < 1e6 ? v : normal;
  };
  Limits out;
  out.total = static_cast<int64_t>(value("PIKACHU_UNDO_GB", 5) * (1 << 30));
  out.project = out.total / 5;
  out.seconds = static_cast<int64_t>(value("PIKACHU_UNDO_DAYS", 30) * static_cast<double>(kDay));
  return out;
}

Undo::Usage Undo::usage() {
  Usage out;
  std::string error;
  if (!open(error)) return out;
  out.project = disk_size(dir_);
  out.total = disk_size(fs::path(dir_).parent_path().string());
  return out;
}

void Undo::tidy() {
  std::string error, out, size_then;
  if (!ready_) return;
  // clean_up() writes how much was left to "cleaned".
  const bool before = current_text(dir_ + "/cleaned", size_then);
  bool due = std::time(nullptr) - modified(dir_ + (before ? "/cleaned" : "/root")) > kDay;
  if (!due) {
    if (!git({"count-objects", "-v"}, "", out, error)) return;
    auto count = [&](const std::string& name) {
      const size_t at = ("\n" + out).find("\n" + name + ": ");
      return at == std::string::npos ? 0 : static_cast<int64_t>(std::atoll(out.c_str() + at + name.size() + 2));
    };
    const int64_t loose = count("size") * 1024, total = loose + count("size-pack") * 1024;
    // If it is still over the limit after a clean-up, what is left can't be dropped yet. Don't keep trying.
    due = count("count") > kMaxLooseFiles || loose > kMaxLoose ||
          (total > limits().project && total > std::atoll(size_then.c_str()) / 4 * 5);
  }
  SpawnSpec spec;
  spec.argv = {own_path(), "undo-cleanup"};
  if (!due || spec.argv[0].empty()) return;
  const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
  if (null < 0) return;
  spec.cwd = root_;
  spec.new_session = true;  // so it isn't stopped with ax
  spec.stdin_fd = spec.stdout_fd = spec.stderr_fd = null;
  const pid_t pid = spawn_child(spec, error);
  close(null);
  if (pid > 0)
    std::thread([pid] {
      block_sigint();
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }).detach();
}

bool Undo::clean_up(std::string& error) {
  if (!open(error)) return false;
  auto lower_priority = [] { setpriority(PRIO_PROCESS, 0, 10); };
  const Limits limits = Undo::limits();
  if (!is_first()) {
    // Once there is twice as much as there should be, finish it, and let the saves wait. Otherwise turns
    // that follow each other closely could stop every clean-up, and there would be no limit.
    auto too_big = [&] {
      std::string size_then;
      current_text(dir_ + "/cleaned", size_then);
      const int64_t size = disk_size(dir_);
      return size > 2 * limits.project && size > std::atoll(size_then.c_str()) / 4 * 5;
    };
    const bool finish = too_big();
    if (!finish) lower_priority();  // but not while a turn may be waiting for it
    std::string busy;
    Lock lock(dir_, busy, nullptr, finish);
    if (!lock || (finish && !too_big())) return true;  // another one is doing it, or just did
    std::atomic<bool> cancel{false}, done{false};
    std::thread watch([&] {
      block_sigint();
      while (!done && !finish) {
        if (access((dir_ + "/wanted").c_str(), F_OK) == 0) cancel = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    });
    const bool ok = clean_project(lock, limits, cancel, error);
    done = true;
    watch.join();
    if (cancel) return true;  // the next one will finish it
    if (!ok) return false;
  }
  lower_priority();
  clean_others(limits);
  return true;
}

std::vector<size_t> Undo::cuts(const std::vector<Point>& points) {
  auto turn = [&](size_t i) {
    const Point& p = points[i];
    return p.kind == "step" ? p.turn : p.kind == "undo" || p.kind == "redo" ? p.of : std::string();
  };
  std::map<std::string, std::pair<size_t, size_t>> spans;  // the first and last save of each turn
  for (size_t i = 0; i < points.size(); ++i)
    if (const std::string t = turn(i); !t.empty()) spans.emplace(t, std::make_pair(i, i)).first->second.second = i;

  size_t end = points.size(), kept = 0;
  std::set<std::string> seen;
  for (size_t i = points.size(); i-- > 0 && kept < kKeep;) {
    const std::string t = turn(i);
    if (!t.empty() && !seen.insert(t).second) continue;
    end = std::min(end, t.empty() ? i : spans[t].first);
    ++kept;
  }
  if (kept < kKeep) return {};
  std::vector<int> open(points.size() + 1);  // how many turns a cut there would split
  for (const auto& entry : spans) {
    ++open[entry.second.first];
    --open[entry.second.second];
  }
  std::vector<size_t> out;
  int splits = points.empty() ? 0 : open[0];
  for (size_t i = 1; i < end; ++i) {  // the save at `end` needs the one before it
    splits += open[i];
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
  // Nothing is deleted until git sees exactly the saves that should be left.
  std::vector<Point> left;
  bool ok = list_locked(left, error) && left.size() == points.size() - first && left.back().parent.empty();
  for (size_t i = 0; ok && i < left.size(); ++i) ok = left[left.size() - 1 - i].id == points[first + i].id;
  if (ok) return true;
  if (error.empty()) error = "git didn't list the saves that should be left";
  std::string ignored;
  if (had) write_all(path, old, ignored);
  else unlink(path.c_str());
  return false;
}

bool Undo::clean_project(const Lock& lock, const Limits& limits, const std::atomic<bool>& cancel, std::string& error) {
  std::vector<Point> points;
  auto load = [&] {
    if (!list_locked(points, error)) return false;
    std::reverse(points.begin(), points.end());
    return true;
  };
  // Only safe with the lock, since it deletes whatever no save needs. If this ax is killed, git keeps
  // the lock until it has finished, because it has the same open file as its input.
  auto pack = [&] {
    std::error_code ec;
    fs::remove(dir_ + "/objects/info/commit-graph", ec);
    fs::remove_all(dir_ + "/objects/info/commit-graphs", ec);
    const ProcResult r = run_process({"git", "gc", "--quiet", "--prune=now"}, root_, kCleanMs, &cancel, env(), {}, false, lock.fd());
    if (r.spawn_error.empty() && r.code == 0 && !r.interrupted && !r.timed_out) return true;
    error = r.spawn_error.empty() ? "git gc failed: " + one_line(r.output, 300) : r.spawn_error;
    return false;
  };
  if (!load()) return false;

  // Keep the last save before the oldest time that can be gone back to: it is how things were then.
  size_t first = 0;
  const std::time_t oldest = std::time(nullptr) - limits.seconds;
  for (size_t i : cuts(points))
    if (points[i].when <= oldest) first = i;
  if (first > 0 && (!cut(points, first, error) || !load())) return false;
  if (!pack()) return false;

  int64_t size = disk_size(dir_);
  const std::vector<size_t> possible = cuts(points);
  if (size > limits.project && !possible.empty()) {
    // How much would be left if it were cut there. Well below the limit, so this isn't needed again soon.
    const std::string path = dir_ + "/shallow-test";
    bool failed = false;
    auto fits = [&](size_t i) {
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
  struct Other {
    std::string path;
    std::time_t used;
    int64_t size;
  };
  std::error_code ec;
  std::vector<Other> others;
  int64_t total = disk_size(dir_);
  for (fs::directory_iterator it(fs::path(dir_).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
    const std::string path = it->path().string();
    struct stat st {};
    if (path == dir_ || lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) continue;
    if (it->path().filename().string().find(kDeleting) != std::string::npos) {  // this was cut short
      std::error_code failed;
      fs::remove_all(path, failed);
    } else if (access((path + "/root").c_str(), F_OK) == 0 && access((path + "/objects").c_str(), F_OK) == 0) {
      others.push_back({path, last_used(path), disk_size(path)});
      total += others.back().size;
    }
  }
  std::sort(others.begin(), others.end(), [](const Other& a, const Other& b) { return a.used < b.used; });
  const std::time_t now = std::time(nullptr);
  for (const Other& o : others) {
    const int64_t unused = now - o.used;
    if (unused <= limits.seconds && (total <= limits.total || unused <= kDay)) continue;
    std::string error;
    Lock lock(o.path, error, nullptr, false);
    if (!lock || last_used(o.path) != o.used) continue;
    // Moved first, so it is never used while only part of it is left.
    const std::string gone = o.path + kDeleting + new_turn();
    if (rename(o.path.c_str(), gone.c_str()) != 0) continue;
    std::error_code failed;
    fs::remove_all(gone, failed);
    total -= o.size;
  }
}

// --- Finding the files


}  // namespace ax
