#include "ssh.hpp"

#include <curl/curl.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "agent.hpp"
#include "defaults.hpp"
#include "fetch_remote.hpp"
#include "file_io.hpp"
#include "provider.hpp"
#include "relay.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "ssh_scripts.hpp"
#include "tools.hpp"
#include "update.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr long kStepTimeoutMs = 60000;
constexpr long kCopyTimeoutMs = 10 * 60000;
constexpr long kCleanTimeoutMs = 15000;

constexpr const char* kUsage =
    "usage: pikachu ssh [options] [user@]host [prompt]\n\n"
    "Runs pikachu on a Linux server for one session: it is copied to a temporary folder there, which is deleted when\n"
    "the session ends. Your API keys stay on this computer, which passes on the server's model requests.\n\n"
    "  -p, --provider <id>     the model provider, one that is set up on this computer\n"
    "  -m, --model <id>        the model\n"
    "  -e, --effort <level>    low | medium | high | xhigh | max | default\n"
    "      --dir <folder>      where to work on the server (default: your login folder)\n"
    "      --approvals <mode>  ask | read (default: looks around freely, and asks before any change) | auto | yolo\n"
    "  -y, --yolo              never ask\n"
    "      --max-requests <n>  how many requests this computer passes on (default 500)\n"
    "      --max-turns <n>     stop after n model requests per prompt\n"
    "      --no-web            don't offer web search\n"
    "      --no-thinking       don't show the model's thinking summaries\n"
    "  -i <key>, -J <host>, -o <option>, --port <n>\n"
    "                          passed to ssh, which also reads ~/.ssh/config\n\n"
    "Without a terminal, the prompt runs once, and anything that needs approval is refused.";

volatile sig_atomic_t stop_signal = 0;
void on_signal(int sig) {
  stop_signal = sig;
  g_cancel.store(true);
}

bool positive(const std::string& text, int& out) {
  const auto [end, bad] = std::from_chars(text.data(), text.data() + text.size(), out);
  return bad == std::errc() && end == text.data() + text.size() && out > 0;
}

void say(const std::string& what) {
  const bool color = isatty(STDERR_FILENO) && !std::getenv("NO_COLOR");
  std::fprintf(stderr, color ? "\033[2m%s\033[0m\n" : "%s\n", what.c_str());
}

int fail(const std::string& why) {
  std::fprintf(stderr, "pikachu: %s\n", visible(why).c_str());
  return 1;
}

// Runs a command that shares this terminal, and waits for it. Returns its exit status.
int run_here(const std::vector<std::string>& argv, bool no_input = false) {
  std::vector<char*> args;
  for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  termios before{};
  const bool terminal = tcgetattr(STDIN_FILENO, &before) == 0;
  const pid_t pid = fork();
  if (pid < 0) return 255;
  if (pid == 0) {
    for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) signal(s, SIG_DFL);
    if (no_input) {
      const int null = open("/dev/null", O_RDONLY);
      if (null >= 0) dup2(null, STDIN_FILENO);
    }
    execv(args[0], args.data());
    _exit(255);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return 255;
    if (stop_signal == SIGTERM || stop_signal == SIGHUP) kill(pid, SIGTERM);  // Ctrl-C reaches it by itself
  }
  if (terminal) tcsetattr(STDIN_FILENO, TCSADRAIN, &before);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// One connection to the server, which every step shares, so the user signs in once.
class Connection {
 public:
  explicit Connection(const SshOptions& opt) : opt_(opt), ssh_(which("ssh")) {}
  ~Connection() {
    if (open_) command({"-O", "exit"}, "", kCleanTimeoutMs, nullptr);
    std::error_code ec;
    if (!folder_.empty()) fs::remove_all(folder_, ec);
  }

  bool open(std::string& error) {
    if (ssh_.empty()) { error = "ssh isn't installed"; return false; }
    // Not in $TMPDIR, whose path on macOS leaves too little room for the names of sockets.
    char folder[] = "/tmp/pikachu-ssh-XXXXXX";
    if (!mkdtemp(folder)) { error = std::string("can't make a folder in /tmp: ") + std::strerror(errno); return false; }
    folder_ = folder;
    std::vector<std::string> argv = {ssh_, "-M", "-S", folder_ + "/ctl", "-f", "-N", "-T"};
    // The server gets this connection and nothing else of the user's: no agent, no other forwarding.
    for (const char* o : {"ControlPersist=no", "ClearAllForwardings=yes", "ForwardAgent=no", "ForwardX11=no", "RemoteCommand=none",
                          "ServerAliveInterval=15", "ServerAliveCountMax=4", "Compression=yes"})
      argv.insert(argv.end(), {"-o", o});
    argv.insert(argv.end(), opt_.ssh_args.begin(), opt_.ssh_args.end());
    argv.push_back(opt_.host);
    if (run_here(argv) != 0) {  // ssh has said why
      error = "couldn't connect to " + opt_.host;
      return false;
    }
    return open_ = true;
  }

  // Runs a command there, with `input` as its input.
  ProcResult run(const std::string& remote, int input, long timeout_ms, const std::atomic<bool>* cancel = &g_cancel) const {
    return command({"-T"}, remote, timeout_ms, cancel, input);
  }
  ProcResult run_script(const std::string& script, long timeout_ms) const {
    ProcResult failed;
    const std::string path = folder_ + "/script";
    if (!write_all(path, script, failed.spawn_error)) return failed;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { failed.spawn_error = "can't read " + path; return failed; }
    ProcResult r = run("/bin/sh -s", fd, timeout_ms);
    close(fd);
    return r;
  }
  ProcResult forward(const std::string& there) const {
    return command({"-O", "forward", "-R", there + ":" + relay_path()}, "", kStepTimeoutMs, &g_cancel);
  }
  // Runs a command that uses this terminal.
  int session(const std::string& remote, bool terminal) const {
    return run_here(argv({terminal ? "-t" : "-T"}, remote), !terminal);
  }
  std::string relay_path() const { return folder_ + "/relay"; }

 private:
  std::vector<std::string> argv(const std::vector<std::string>& options, const std::string& remote) const {
    std::vector<std::string> out = {ssh_, "-S", folder_ + "/ctl"};
    // If the connection is lost, never ask for a password to make another one.
    for (const char* o : {"ControlMaster=no", "BatchMode=yes", "RemoteCommand=none", "LogLevel=ERROR"})
      out.insert(out.end(), {"-o", o});
    out.insert(out.end(), options.begin(), options.end());
    out.insert(out.end(), opt_.ssh_args.begin(), opt_.ssh_args.end());
    out.push_back(opt_.host);
    if (!remote.empty()) out.push_back(remote);
    return out;
  }
  ProcResult command(const std::vector<std::string>& options, const std::string& remote, long timeout_ms,
                     const std::atomic<bool>* cancel, int input = -1) const {
    return run_process(argv(options, remote), "/", timeout_ms, cancel, {}, {}, false, input);
  }

  const SshOptions& opt_;
  std::string ssh_, folder_;
  bool open_ = false;
};

// Why a step failed, from what it printed.
std::string reason(const ProcResult& r) {
  if (!r.spawn_error.empty()) return r.spawn_error;
  if (r.interrupted) return "stopped";
  if (r.timed_out) return "it took too long";
  std::string text = r.output;
  text.erase(text.find_last_not_of(" \t\r\n") + 1);
  text = text.substr(text.rfind('\n') + 1);
  return text.empty() ? "exit status " + std::to_string(r.code) : text;
}
bool worked(const ProcResult& r) { return r.spawn_error.empty() && !r.interrupted && !r.timed_out && r.code == 0; }

// The pikachu to copy there: $PIKACHU_SSH_BINARY (for development), or this version's release.
bool find_binary(const RemoteHost& host, std::string& path, std::string& error) {
  if (const char* own = std::getenv("PIKACHU_SSH_BINARY"); own && *own) return path = expand_home(own), true;
  if (host.os != "Linux" || host.arch.empty()) {
    error = "that server isn't supported: pikachu ssh works with Linux on x86_64 and arm64";
    return false;
  }
  path = expand_home("~/.pikachu/remote/" PIKACHU_VERSION "/pikachu-linux-" + host.arch);
  std::error_code ec;
  if (fs::is_regular_file(path, ec)) return true;
  if (path[0] != '/') { error = "HOME isn't set"; return false; }
  say("downloading Pikachu for Linux (once)...");
  error = run_step({"/bin/sh", "-c", kFetchRemote},
                   {{"PIKACHU_RELEASES", releases_url()}, {"PIKACHU_VERSION", PIKACHU_VERSION},
                    {"PIKACHU_REMOTE_ARCH", host.arch}, {"PIKACHU_REMOTE", path}}, g_cancel, kCopyTimeoutMs);
  if (!error.empty()) return false;
  for (const auto& old : fs::directory_iterator(fs::path(path).parent_path().parent_path(), ec))  // of earlier versions
    if (old.path().filename() != PIKACHU_VERSION) fs::remove_all(old.path(), ec);
  return true;
}

// The files that go with the program: its settings, and the script that runs it and deletes them all.
std::string files_script(const SshOptions& opt, const Config& cfg, const RemoteHost& host, bool terminal) {
  RemoteRun run;
  run.dir = host.dir;
  run.cwd = opt.dir;
  run.terminal = terminal;
  run.env = {{"PIKACHU_STATE_DIR", host.dir + "/.pikachu"}, {"PIKACHU_RELAY", host.dir + "/relay"},
             {"PIKACHU_RELAY_PROVIDER", cfg.provider}, {"PIKACHU_UPDATE_CHECK", "off"}, {"PIKACHU_USAGE_LOG", "off"}};
  // Settings of the user's that hold for the model, wherever it works.
  for (const char* name : {"PIKACHU_CONTEXT_WINDOW", "PIKACHU_COMPACT_AT", "PIKACHU_CACHE_RETENTION", "PIKACHU_CACHE_WARMING",
                           "PIKACHU_FOLD_RESULTS", "NO_COLOR"})
    if (const char* v = std::getenv(name); v && *v) run.env.emplace_back(name, v);
  run.args = {"-p", cfg.provider, "-m", cfg.model, "-e", cfg.effort, "--approvals", opt.approvals, "--no-save", "--no-mcp", "--no-plugins", "--no-team",
              // It would copy the folder first, which on a server can be anything, and be deleted with the rest.
              "--no-undo"};
  if (!cfg.web) run.args.push_back("--no-web");
  if (!opt.thinking) run.args.push_back("--no-thinking");
  if (!opt.max_turns.empty()) run.args.insert(run.args.end(), {"--max-turns", opt.max_turns});
  if (!opt.prompt.empty()) {
    if (terminal) run.args.push_back("--interactive");
    run.args.insert(run.args.end(), {"--", opt.prompt});
  }
  if (cfg.provider != "chatgpt")
    if (const Provider* p = find_provider(cfg.provider)) run.models = describe_provider(*p).dump();
  return remote_files_script(run);
}

int run_session(const SshOptions& opt, const Config& cfg) {
  std::string error;
  const bool terminal = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
  Connection ssh(opt);
  say("connecting to " + visible(opt.host) + "...");
  if (!ssh.open(error)) return fail(error);

  RemoteHost host;
  ProcResult r = ssh.run_script(kSetupScript, kStepTimeoutMs);
  if (!worked(r)) return fail("couldn't prepare the server: " + reason(r));
  if (!parse_remote_host(r.output, host, error)) return fail(error);

  // From here on there is something to delete. The session's script does it, and so does the server by itself if the
  // connection is lost; this makes sure, and covers the steps before the session.
  auto finish = [&](int status) {
    const ProcResult gone = ssh.run(remove_command(host.dir), -1, kCleanTimeoutMs, nullptr);
    if (worked(gone)) say("removed Pikachu from " + visible(opt.host));
    else std::fprintf(stderr, "pikachu: lost the connection. %s deletes %s by itself once the session there has ended\n",
                      visible(opt.host).c_str(), host.dir.c_str());
    return status;
  };

  std::string binary;
  if (!find_binary(host, binary, error)) return finish(fail(error));
  const int fd = open(binary.c_str(), O_RDONLY | O_CLOEXEC);
  struct stat st {};
  if (fd < 0 || fstat(fd, &st) != 0) {
    if (fd >= 0) close(fd);
    return finish(fail("can't read " + binary));
  }
  char size[32];
  std::snprintf(size, sizeof size, "%.1f MB", static_cast<double>(st.st_size) / 1e6);
  say("copying Pikachu (" + std::string(size) + ")...");
  r = ssh.run(receive_command(host.dir), fd, kCopyTimeoutMs);
  close(fd);
  if (!worked(r)) return finish(fail("couldn't copy pikachu to the server: " + reason(r)));
  r = ssh.run_script(files_script(opt, cfg, host, terminal), kStepTimeoutMs);
  if (!worked(r)) return finish(fail("couldn't start pikachu on the server: " + reason(r)));
  if (r.output.find("pikachu-relay:" + std::to_string(kRelayProtocol)) == std::string::npos)
    return finish(fail("the Linux release of pikachu " PIKACHU_VERSION " can't be used with pikachu ssh"));

  Relay relay(cfg, opt.max_requests);
  if (!relay.start(ssh.relay_path(), error)) return finish(fail(error));
  if (r = ssh.forward(host.dir + "/relay"); !worked(r))
    return finish(fail("the server doesn't allow the connection that keeps your key here (" + reason(r) +
                       "). Its sshd_config needs AllowStreamLocalForwarding yes"));
  if (g_cancel.load()) return finish(130);

  int status = ssh.session("/bin/sh " + host.dir + "/run", terminal);
  if (stop_signal == SIGTERM || stop_signal == SIGHUP) status = 128 + stop_signal;
  relay.stop();
  if (relay.reached_limit())
    std::fprintf(stderr, "pikachu: the session used all of its %d requests\n", opt.max_requests);
  return finish(status);
}

}  // namespace

bool parse_ssh_options(const std::vector<std::string>& args, SshOptions& out, std::string& error) {
  bool only_prompt = false;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    std::string value;
    auto takes = [&](const char* brief, const char* name) {
      if ((!*brief || a != brief) && a != name) return false;
      if (i + 1 < args.size()) value = args[++i];
      else error = a + " needs a value";
      return true;
    };
    if (only_prompt || a.empty() || a[0] != '-') {
      if (out.host.empty()) out.host = a;
      else out.prompt += (out.prompt.empty() ? "" : " ") + a;
    } else if (a == "--") {
      only_prompt = true;
    } else if (a == "-h" || a == "--help") {
      return out.help = true;
    } else if (a == "-y" || a == "--yolo") {
      out.approvals = "yolo";
    } else if (a == "--no-web") {
      out.web = false;
    } else if (a == "--no-thinking") {
      out.thinking = false;
    } else if (takes("-p", "--provider")) {
      out.provider = value;
      if (int port; positive(value, port)) error = "-p chooses the model provider. For ssh's port, use --port " + value;
    } else if (takes("-m", "--model")) {
      out.model = value;
    } else if (takes("-e", "--effort")) {
      out.effort = value;
    } else if (takes("", "--dir")) {
      out.dir = value;
    } else if (takes("", "--approvals")) {
      out.approvals = value;
      if (ApprovalMode mode; error.empty() && !parse_approval_mode(value, mode)) error = "--approvals needs ask, read, auto or yolo";
    } else if (takes("", "--max-requests")) {
      if (error.empty() && !positive(value, out.max_requests)) error = "--max-requests needs a positive number";
    } else if (takes("", "--max-turns")) {
      out.max_turns = value;
      if (int n; error.empty() && !positive(value, n)) error = "--max-turns needs a positive number";
    } else if (takes("", "--port")) {
      out.ssh_args.insert(out.ssh_args.end(), {"-p", value});
    } else if (takes("-i", "-i") || takes("-J", "-J") || takes("-o", "-o")) {
      out.ssh_args.insert(out.ssh_args.end(), {a, value});
    } else {
      error = "unknown option " + a + " (try pikachu ssh --help)";
    }
    if (!error.empty()) return false;
  }
  if (out.host.empty()) error = "which server? For example: pikachu ssh user@server \"why is nginx down?\"";
  else if (out.host[0] == '-') error = "that isn't a server's name: " + out.host;
  return error.empty();
}

bool parse_remote_host(const std::string& output, RemoteHost& out, std::string& error) {
  const std::string mark = "pikachu-ssh:";
  const size_t at = output.rfind(mark);
  std::vector<std::string> words;
  if (at != std::string::npos) {
    const std::string line = output.substr(at + mark.size(), output.find_first_of("\r\n", at) - at - mark.size());
    for (size_t from = 0; from <= line.size();) {
      const size_t to = std::min(line.find(' ', from), line.size());
      words.push_back(line.substr(from, to - from));
      from = to + 1;
    }
  }
  // The folder's name goes into commands, so it is only taken in the form the script gives it.
  const auto plain = [](unsigned char c) { return std::isalnum(c) || c == '/' || c == '.' || c == '_' || c == '-'; };
  if (words.size() != 3 || words[2].size() > 80 || words[2][0] != '/' || words[2].find("/pikachu-ssh.") == std::string::npos ||
      words[2].find("..") != std::string::npos || !std::all_of(words[2].begin(), words[2].end(), plain)) {
    error = "couldn't make a temporary folder on the server that programs can run from";
    return false;
  }
  out.os = words[0];
  out.arch = words[1] == "x86_64" || words[1] == "amd64" ? "x86_64" : words[1] == "aarch64" || words[1] == "arm64" ? "arm64" : "";
  out.dir = words[2];
  return true;
}

int run_ssh(const std::vector<std::string>& args) {
  SshOptions opt;
  std::string error;
  if (!parse_ssh_options(args, opt, error)) {
    std::fprintf(stderr, "pikachu: %s\n", visible(error).c_str());
    return 2;
  }
  if (opt.help) return std::puts(kUsage), 0;
  if (opt.prompt.empty() && !(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))) {
    std::fprintf(stderr, "pikachu: without a terminal, pikachu ssh needs a prompt\n");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_DFL);
  struct sigaction sa {};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &sa, nullptr);
  curl_global_init(CURL_GLOBAL_DEFAULT);

  Config cfg;
  cfg.cwd = fs::current_path().string();
  if (!opt.effort.empty()) cfg.effort = opt.effort;
  if (!set_provider(cfg, opt.provider, opt.model, error)) return fail(error);
  const char* model = std::getenv("PIKACHU_MODEL");
  apply_defaults(cfg, !opt.model.empty() || (model && *model), !opt.effort.empty());
  const char* web = std::getenv("PIKACHU_WEB");
  cfg.web = opt.web && !(web && std::string(web) == "off");
  return run_session(opt, cfg);
}

}  // namespace ax
