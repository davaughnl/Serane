#include "panes.hpp"

#include <unistd.h>

#include "json.hpp"
#include "rpc.hpp"  // own_path
#include "run_process.hpp"
#include "tools.hpp"  // clip_text

namespace ax {

namespace {
constexpr size_t kMaxLabel = 40;  // bytes

// https://www.superlogical.com/rex/docs: panes are "blocks", and its command finds the server from the environment.
class RexPanes : public PaneHost {
 public:
  RexPanes(std::string rex, std::string own) : rex_(std::move(rex)), own_(std::move(own)) {}

  std::string open(const Pane& pane, std::string& error) override {
    std::vector<std::string> args{"split", "--block=" + (pane.beside.empty() ? own_ : pane.beside),
                                  pane.side == Pane::Side::Below ? "--split=below" : "--split=right",
                                  "--ratio=" + std::to_string(pane.percent), pane.focus ? "--focus=true" : "--focus=false",
                                  "--shell=none", "--label=" + pane.label, "--cwd=" + pane.cwd, "--json", "--"};
    args.insert(args.end(), pane.argv.begin(), pane.argv.end());
    const ProcResult r = run(args);
    json::Value v;
    if (ok(r) && json::try_parse(r.output, v))
      for (const json::Value& id : v["block_ids"].items())
        if (!id.as_str().empty()) return id.as_str();
    error = !r.spawn_error.empty() ? "couldn't run " + rex_ + ": " + r.spawn_error
            : r.timed_out          ? "Rex didn't answer"
                                   : "Rex couldn't open a pane: " + r.output.substr(0, 300);
    while (!error.empty() && error.back() == '\n') error.pop_back();
    return "";
  }
  bool has(const std::string& id) override { return ok(run({"block", "inspect", id, "--json"})); }
  void focus(const std::string& id) override { run({"block", "focus", id}); }
  void close(const std::string& id) override { run({"block", "close", id}); }

 private:
  static bool ok(const ProcResult& r) { return r.spawn_error.empty() && r.code == 0 && !r.timed_out; }
  ProcResult run(const std::vector<std::string>& args) {
    std::vector<std::string> argv{rex_, "--timeout=5s", "--color=never"};
    argv.insert(argv.end(), args.begin(), args.end());
    return run_process(argv, "/", 6000);
  }
  std::string rex_, own_;
};

}  // namespace

std::unique_ptr<PaneHost> make_pane_host(const EnvLookup& env) {
  auto value = [&](const char* name) {
    const char* v = env(name);
    return std::string(v ? v : "");
  };
  const std::string own = value("REX_BLOCK");
  if (own.empty() || !value("TMUX").empty() || !value("STY").empty()) return nullptr;
  // PATH may not have it, or have another version's.
  const std::string dir = value("REX_BIN_DIR"), rex = dir + "/rex";
  return std::make_unique<RexPanes>(!dir.empty() && access(rex.c_str(), X_OK) == 0 ? rex : "rex", own);
}

bool SessionPanes::show_log(const std::string& path, const std::string& title, const std::string& cwd, std::string& error) {
  if (const auto it = logs_.find(path); it != logs_.end() && host_->has(it->second)) {
    host_->focus(it->second);
    return true;
  }
  Pane pane;
  pane.label = title.size() > kMaxLabel ? clip_text(title, kMaxLabel) + "…" : title;
  pane.argv = {own_path(), "follow-log", path, std::to_string(getpid()), title};
  pane.cwd = cwd;
  // Logs share one row under pikachu, so another one doesn't make the conversation smaller.
  if (!last_log_.empty() && host_->has(last_log_)) pane.beside = last_log_;
  else pane.side = Pane::Side::Below, pane.percent = 30;
  const std::string id = host_->open(pane, error);
  if (id.empty()) return false;
  logs_[path] = last_log_ = id;
  return true;
}

bool SessionPanes::show_text(const std::string& path, const std::string& title, const std::string& cwd, std::string& error) {
  Pane pane;
  pane.label = title;
  // Whatever $LESS says, it has to stay open when the text fits (-+F) and at its end (-+E), and show the file as it is (-L).
  pane.argv = {"less", "-R", "-L", "-+F", "-+E", "-Pq closes this", "--", path};
  pane.cwd = cwd;
  pane.focus = true;
  if (!text_.empty()) host_->close(text_);
  text_ = host_->open(pane, error);
  return !text_.empty();
}

bool SessionPanes::close_log(const std::string& path) {
  const auto it = logs_.find(path);
  if (it == logs_.end()) return false;
  const bool open = host_->has(it->second);
  if (open) host_->close(it->second);
  logs_.erase(it);
  return open;
}

size_t SessionPanes::close_logs() {
  size_t n = 0;
  while (!logs_.empty()) n += close_log(std::string(logs_.begin()->first));
  return n;
}

void SessionPanes::close_all() {
  if (!host_) return;
  close_logs();
  if (!text_.empty()) host_->close(text_);
  text_.clear();
}

}  // namespace ax
