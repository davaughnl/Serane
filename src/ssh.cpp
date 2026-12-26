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
#include <initializer_list>
#include <string_view>

#include "agent.hpp"
#include "defaults.hpp"
#include "fetch_remote.hpp"
#include "file_io.hpp"
#include "provider.hpp"
#include "relay.hpp"
#include "relay_tunnel.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "ssh_scripts.hpp"
#include "tools.hpp"
#include "update.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr long kStepTimeoutMs = 60000;
constexpr long kCopyTimeoutMs = 10 * 60000;
constexpr long kCleanTimeoutMs = 15000;

constexpr const char* kUsage =
    "usage: serane ssh [options] [user@]host [prompt]\n\n"
    "Runs serane on a Linux server for one session: it is copied to a temporary folder there, which is deleted when\n"
    "the session ends. Your API keys stay on this computer, which passes on the server's model requests.\n\n"
    "  -s, --provider <id>     the model provider, one that is set up on this computer\n"
    "  -m, --model <id>        the model\n"
    "  -e, --effort <level>    low | medium | high | xhigh | max | default\n"
    "      --dir <folder>      where to work on the server (default: your login folder)\n"
    "      --approvals <mode>  auto (default: edits, builds and tests run unasked) | ask | read | sudo\n"
    "  -y, --sudo              never ask\n"
    "      --max-requests <n>  how many requests this computer passes on (default 500)\n"
    "      --max-turns <n>     stop after n model requests per prompt\n"
    "      --no-web            don't offer web search\n"
    "      --no-thinking       don't show the model's thinking summaries\n"
    "  -h, --help              show this help\n"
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
  std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
  return 1;
}

// In a child about to run a command: the default signals again, and perhaps no input.
void exec_child(char* const* args, bool no_input) {
  for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) signal(s, SIG_DFL);
  if (no_input) {
    if (const int null = open("/dev/null", O_RDONLY); null >= 0) dup2(null, STDIN_FILENO);
  }
  execv(args[0], args);
  _exit(255);
}

int wait_status(pid_t pid) {
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return 255;
    if (stop_signal == SIGTERM || stop_signal == SIGHUP) kill(pid, SIGTERM);  // Ctrl-C reaches it by itself
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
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
  if (pid == 0) exec_child(args.data(), no_input);
  const int status = wait_status(pid);
  if (terminal) tcsetattr(STDIN_FILENO, TCSADRAIN, &before);
  return status;
}

void add_settings(std::vector<std::string>& argv, std::initializer_list<const char*> settings) {
  for (const char* setting : settings) argv.insert(argv.end(), {"-o", setting});
}

// A file open for reading, to be a command's input.
class Input {
 public:
  explicit Input(const std::string& path) : fd_(open(path.c_str(), O_RDONLY | O_CLOEXEC)) {}
  Input(const Input&) = delete;
  Input& operator=(const Input&) = delete;
  ~Input() {
    if (fd_ >= 0) close(fd_);
  }
  int fd() const { return fd_; }

 private:
  const int fd_;
};

// This computer's folder for the connection's sockets and scripts.
class SessionFolder {
 public:
  SessionFolder() = default;
  SessionFolder(const SessionFolder&) = delete;
  SessionFolder& operator=(const SessionFolder&) = delete;
  ~SessionFolder() {
    std::error_code ec;
    if (!path_.empty()) fs::remove_all(path_, ec);
  }
  // Not in $TMPDIR, whose path on macOS leaves too little room for the names of sockets.
  bool make(std::string& error) {
    char folder[] = "/tmp/serane-ssh-XXXXXX";
    if (!mkdtemp(folder)) {
      error = std::string("can't make a folder in /tmp: ") + std::strerror(errno);
      return false;
    }
    path_ = folder;
    return true;
  }
  std::string file(const char* name) const { return path_ + "/" + name; }

 private:
  std::string path_;
};

// One connection to the server, which every step shares, so the user signs in once.
class Connection {
 public:
  explicit Connection(const SshOptions& opt) : opt_(opt), ssh_(which("ssh")) {}
  ~Connection() {
    if (open_) command({"-O", "exit"}, "", kCleanTimeoutMs, nullptr);
  }

  bool open(std::string& error) {
    if (ssh_.empty()) {
      error = "ssh isn't installed";
      return false;
    }
    if (!folder_.make(error)) return false;
    std::vector<std::string> argv = {ssh_, "-M", "-S", control_path(), "-f", "-N", "-T"};
    // The server gets this connection and nothing else of the user's: no agent, no other forwarding.
    add_settings(argv, {"ControlPersist=no", "ClearAllForwardings=yes", "ForwardAgent=no", "ForwardX11=no", "RemoteCommand=none",
                        "ServerAliveInterval=15", "ServerAliveCountMax=4", "Compression=yes"});
    add_destination(argv);
    open_ = run_here(argv) == 0;
    if (!open_) error = "couldn't connect to " + opt_.host;  // ssh has said why
    return open_;
  }

  // Runs a command there, with `input` as its input.
  ProcResult run(const std::string& remote, int input, long timeout_ms, const std::atomic<bool>* cancel = &g_cancel) const {
    return command({"-T"}, remote, timeout_ms, cancel, input);
  }
  ProcResult run_script(const std::string& script, long timeout_ms) const {
    ProcResult failed;
    const std::string path = folder_.file("script");
    if (!write_all(path, script, failed.spawn_error)) return failed;
    const Input input(path);
    if (input.fd() < 0) { failed.spawn_error = "can't read " + path; return failed; }
    return run("/bin/sh -s", input.fd(), timeout_ms);
  }
  // What starts the server's end of the tunnel.
  std::vector<std::string> bridge(const std::string& dir) const {
    return argv({"-T"}, dir + "/serane --relay-bridge " + dir + "/relay");
  }
  // Runs a command that uses this terminal.
  int session(const std::string& remote, bool terminal) const {
    return run_here(argv({terminal ? "-t" : "-T"}, remote), !terminal);
  }
  std::string relay_path() const { return folder_.file("relay"); }

 private:
  std::string control_path() const { return folder_.file("ctl"); }
  void add_destination(std::vector<std::string>& argv) const {
    argv.insert(argv.end(), opt_.ssh_args.begin(), opt_.ssh_args.end());
    argv.push_back(opt_.host);
  }

  std::vector<std::string> argv(const std::vector<std::string>& options, const std::string& remote) const {
    std::vector<std::string> out = {ssh_, "-S", control_path()};
    // If the connection is lost, never ask for a password to make another one.
    add_settings(out, {"ControlMaster=no", "BatchMode=yes", "RemoteCommand=none", "LogLevel=ERROR"});
    out.insert(out.end(), options.begin(), options.end());
    add_destination(out);
    if (!remote.empty()) out.push_back(remote);
    return out;
  }
  ProcResult command(const std::vector<std::string>& options, const std::string& remote, long timeout_ms,
                     const std::atomic<bool>* cancel, int input = -1) const {
    return run_process(argv(options, remote), "/", timeout_ms, cancel, {}, {}, false, input);
  }

  const SshOptions& opt_;
  const std::string ssh_;
  SessionFolder folder_;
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

// The serane to copy there: $SERANE_SSH_BINARY (for development), or this version's release.
bool find_binary(const RemoteHost& host, std::string& path, std::string& error) {
  if (const std::string own = env_value("SERANE_SSH_BINARY"); !own.empty()) return path = expand_home(own), true;
  if (host.os != "Linux" || host.arch.empty()) {
    error = "that server isn't supported: serane ssh works with Linux on x86_64 and arm64";
    return false;
  }
  path = expand_home("~/.serane/remote/" SERANE_VERSION "/serane-linux-" + host.arch);
  std::error_code ec;
  if (fs::is_regular_file(path, ec)) return true;
  if (path[0] != '/') { error = "HOME isn't set"; return false; }
  say("downloading Serane for Linux (once)...");
  error = run_step({"/bin/sh", "-c", kFetchRemote},
                   {{"SERANE_RELEASES", releases_url()}, {"SERANE_VERSION", SERANE_VERSION},
                    {"SERANE_REMOTE_ARCH", host.arch}, {"SERANE_REMOTE", path}}, g_cancel, kCopyTimeoutMs);
  if (!error.empty()) return false;
  for (const auto& old : fs::directory_iterator(fs::path(path).parent_path().parent_path(), ec))  // of earlier versions
    if (old.path().filename() != SERANE_VERSION) fs::remove_all(old.path(), ec);
  return true;
}

// What the server's serane is told through its environment.
void set_environment(RemoteRun& run, const Config& cfg, const std::string& dir) {
  run.env = {{"SERANE_STATE_DIR", dir + "/.serane"}, {"SERANE_RELAY", dir + "/relay"},
             {"SERANE_RELAY_PROVIDER", cfg.provider}, {"SERANE_UPDATE_CHECK", "off"}, {"SERANE_USAGE_LOG", "off"}};
  // Settings of the user's that hold for the model, wherever it works.
  for (const char* name : {"SERANE_CONTEXT_WINDOW", "SERANE_COMPACT_AT", "SERANE_CACHE_RETENTION", "SERANE_CACHE_WARMING",
                           "SERANE_FOLD_RESULTS", "NO_COLOR"})
    if (const std::string v = env_value(name); !v.empty()) run.env.emplace_back(name, v);
}

std::vector<std::string> remote_arguments(const SshOptions& opt, const Config& cfg, bool terminal) {
  // --no-undo: it would copy the folder first, which on a server can be anything, and be deleted with the rest.
  std::vector<std::string> args = {"-s", cfg.provider, "-m", cfg.model, "-e", cfg.effort, "--approvals", opt.approvals,
                                   "--no-save", "--no-mcp", "--no-plugins", "--no-team", "--no-undo"};
  if (!cfg.web) args.push_back("--no-web");
  if (!opt.thinking) args.push_back("--no-thinking");
  if (!opt.max_turns.empty()) args.insert(args.end(), {"--max-turns", opt.max_turns});
  if (opt.prompt.empty()) return args;
  if (terminal) args.push_back("--interactive");
  args.insert(args.end(), {"--", opt.prompt});
  return args;
}

// The files that go with the program: its settings, and the script that runs it and deletes them all.
std::string files_script(const SshOptions& opt, const Config& cfg, const RemoteHost& host, bool terminal) {
  RemoteRun run;
  run.dir = host.dir;
  run.cwd = opt.dir;
  run.terminal = terminal;
  set_environment(run, cfg, host.dir);
  run.args = remote_arguments(opt, cfg, terminal);
  if (cfg.provider != "chatgpt")
    if (const Provider* p = find_provider(cfg.provider)) run.models = describe_provider(*p).dump();
  return remote_files_script(run);
}

// Copies the program into the server's temporary folder.
bool send_binary(const Connection& ssh, const std::string& binary, const std::string& dir, std::string& error) {
  const Input input(binary);
  struct stat st {};
  if (input.fd() < 0 || fstat(input.fd(), &st) != 0) {
    error = "can't read " + binary;
    return false;
  }
  char size[32];
  std::snprintf(size, sizeof size, "%.1f MB", static_cast<double>(st.st_size) / 1e6);
  say("copying Serane (" + std::string(size) + ")...");
  const ProcResult r = ssh.run(receive_command(dir), input.fd(), kCopyTimeoutMs);
  if (!worked(r)) error = "couldn't copy serane to the server: " + reason(r);
  return worked(r);
}

// Puts serane and its files into the folder on the server.
bool install(const Connection& ssh, const SshOptions& opt, const Config& cfg, const RemoteHost& host, bool terminal,
             std::string& error) {
  std::string binary;
  if (!find_binary(host, binary, error) || !send_binary(ssh, binary, host.dir, error)) return false;
  const ProcResult r = ssh.run_script(files_script(opt, cfg, host, terminal), kStepTimeoutMs);
  if (!worked(r)) {
    error = "couldn't start serane on the server: " + reason(r);
    return false;
  }
  if (r.output.find("serane-relay:" + std::to_string(kRelayProtocol)) != std::string::npos) return true;
  error = "the Linux release of serane " SERANE_VERSION " can't be used with serane ssh";
  return false;
}

// Runs serane there, passing its model requests on from here. Returns the exit status.
int relay_session(const Connection& ssh, const SshOptions& opt, const Config& cfg, const std::string& dir, bool terminal) {
  std::string error;
  Relay relay(cfg, opt.max_requests);
  if (!relay.start(ssh.relay_path(), error)) return fail(error);
  RelayTunnel tunnel;
  if (!tunnel.start(ssh.bridge(dir), ssh.relay_path(), error))
    return fail("couldn't connect the server to your model provider: " + error);
  if (g_cancel.load()) return 130;

  int status = ssh.session("/bin/sh " + dir + "/run", terminal);
  if (stop_signal == SIGTERM || stop_signal == SIGHUP) status = 128 + stop_signal;
  relay.stop();
  tunnel.stop();
  if (relay.reached_limit())
    std::fprintf(stderr, "serane: the session used all of its %d requests\n", opt.max_requests);
  return status;
}

// The session's script deletes the folder, and so does the server by itself if the connection is lost; this makes
// sure, and covers the steps before the session.
void remove_from_server(const Connection& ssh, const std::string& host, const std::string& dir) {
  const ProcResult gone = ssh.run(remove_command(dir), -1, kCleanTimeoutMs, nullptr);
  if (worked(gone)) say("removed Serane from " + visible(host));
  else std::fprintf(stderr, "serane: lost the connection. %s deletes %s by itself once the session there has ended\n",
                    visible(host).c_str(), dir.c_str());
}

int run_session(const SshOptions& opt, const Config& cfg) {
  std::string error;
  const bool terminal = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
  Connection ssh(opt);
  say("connecting to " + visible(opt.host) + "...");
  if (!ssh.open(error)) return fail(error);

  RemoteHost host;
  const ProcResult setup = ssh.run_script(kSetupScript, kStepTimeoutMs);
  if (!worked(setup)) return fail("couldn't prepare the server: " + reason(setup));
  if (!parse_remote_host(setup.output, host, error)) return fail(error);

  // From here on there is something to delete.
  const int status = install(ssh, opt, cfg, host, terminal, error) ? relay_session(ssh, opt, cfg, host.dir, terminal)
                                                                   : fail(error);
  remove_from_server(ssh, opt.host, host.dir);
  return status;
}

// --- The command line

// An option that takes a value, and where the value goes: a text of SshOptions, a positive number of it, or ssh.
struct ValueOption {
  std::string_view brief, name;
  std::string SshOptions::*text = nullptr;
  int SshOptions::*number = nullptr;
  const char* ssh_flag = nullptr;
  std::string (*problem)(const std::string& value) = nullptr;  // why a text can't be used, or ""
};

std::string provider_problem(const std::string& value) {
  int port = 0;
  return positive(value, port) ? "-s chooses the model provider. For ssh's port, use --port " + value : "";
}

std::string approvals_problem(const std::string& value) {
  ApprovalMode mode;
  return parse_approval_mode(value, mode) ? "" : "--approvals needs " + approval_mode_names();
}

std::string max_turns_problem(const std::string& value) {
  int turns = 0;
  return positive(value, turns) ? "" : "--max-turns needs a positive number";
}

const ValueOption kValueOptions[] = {
    {.brief = "-s", .name = "--provider", .text = &SshOptions::provider, .problem = provider_problem},
    {.brief = "-m", .name = "--model", .text = &SshOptions::model},
    {.brief = "-e", .name = "--effort", .text = &SshOptions::effort},
    {.brief = "", .name = "--dir", .text = &SshOptions::dir},
    {.brief = "", .name = "--approvals", .text = &SshOptions::approvals, .problem = approvals_problem},
    {.brief = "", .name = "--max-requests", .number = &SshOptions::max_requests},
    {.brief = "", .name = "--max-turns", .text = &SshOptions::max_turns, .problem = max_turns_problem},
    {.brief = "", .name = "--port", .ssh_flag = "-p"},
    {.brief = "-i", .name = "-i", .ssh_flag = "-i"},
    {.brief = "-J", .name = "-J", .ssh_flag = "-J"},
    {.brief = "-o", .name = "-o", .ssh_flag = "-o"},
};

const ValueOption* value_option(const std::string& arg) {
  for (const ValueOption& option : kValueOptions)
    if ((!option.brief.empty() && arg == option.brief) || arg == option.name) return &option;
  return nullptr;
}

// Puts an option's value where it goes. Returns why it can't be used, or "".
std::string take_value(const ValueOption& option, const std::string& value, SshOptions& out) {
  if (option.number)
    return positive(value, out.*option.number) ? "" : std::string(option.name) + " needs a positive number";
  if (option.ssh_flag) {
    out.ssh_args.insert(out.ssh_args.end(), {option.ssh_flag, value});
    return "";
  }
  out.*option.text = value;
  return option.problem ? option.problem(value) : "";
}

// An option that takes no value. False if `arg` isn't one.
bool set_switch(const std::string& arg, SshOptions& out) {
  if (arg == "-y" || arg == "--sudo") out.approvals = "sudo";
  else if (arg == "--no-web") out.web = false;
  else if (arg == "--no-thinking") out.thinking = false;
  else return false;
  return true;
}

// The first word is the server, and the rest are the prompt.
void add_word(const std::string& word, SshOptions& out) {
  if (out.host.empty()) out.host = word;
  else out.prompt += (out.prompt.empty() ? "" : " ") + word;
}

void install_signals() {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_DFL);
  struct sigaction sa {};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &sa, nullptr);
}

bool make_config(const SshOptions& opt, Config& cfg, std::string& error) {
  cfg.cwd = fs::current_path().string();
  if (!opt.effort.empty()) cfg.effort = opt.effort;
  if (!set_provider(cfg, opt.provider, opt.model, error)) return false;
  apply_defaults(cfg, !opt.model.empty() || !env_value("SERANE_MODEL").empty(), !opt.effort.empty());
  cfg.web = opt.web && env_value("SERANE_WEB") != "off";
  return true;
}

}  // namespace

bool parse_ssh_options(const std::vector<std::string>& args, SshOptions& out, std::string& error) {
  bool only_prompt = false;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (only_prompt || a.empty() || a[0] != '-') {
      add_word(a, out);
    } else if (a == "--") {
      only_prompt = true;
    } else if (a == "-h" || a == "--help") {
      return out.help = true;
    } else if (!set_switch(a, out)) {
      const ValueOption* option = value_option(a);
      if (!option) error = "unknown option " + a + " (try serane ssh --help)";
      else if (i + 1 == args.size()) error = a + " needs a value";
      else error = take_value(*option, args[++i], out);
      if (!error.empty()) return false;
    }
  }
  if (out.host.empty()) error = "which server? For example: serane ssh user@server \"why is nginx down?\"";
  else if (out.host[0] == '-') error = "that isn't a server's name: " + out.host;
  return error.empty();
}

namespace {

// The words after the last "serane-ssh:", up to the end of its line.
std::vector<std::string> marked_words(const std::string& output) {
  constexpr std::string_view kMark = "serane-ssh:";
  const size_t at = output.rfind(kMark);
  if (at == std::string::npos) return {};
  const std::string line = output.substr(at + kMark.size(), output.find_first_of("\r\n", at) - at - kMark.size());
  std::vector<std::string> words;
  for (size_t from = 0; from <= line.size();) {
    const size_t to = std::min(line.find(' ', from), line.size());
    words.push_back(line.substr(from, to - from));
    from = to + 1;
  }
  return words;
}

// The folder's name goes into commands, so it is only taken in the form the script gives it.
bool is_session_folder(const std::string& dir) {
  const auto plain = [](unsigned char c) { return std::isalnum(c) || c == '/' || c == '.' || c == '_' || c == '-'; };
  return dir.size() <= 80 && dir.starts_with('/') && dir.find("/serane-ssh.") != std::string::npos &&
         dir.find("..") == std::string::npos && std::all_of(dir.begin(), dir.end(), plain);
}

std::string release_arch(const std::string& machine) {
  if (machine == "x86_64" || machine == "amd64") return "x86_64";
  if (machine == "aarch64" || machine == "arm64") return "arm64";
  return "";
}

}  // namespace

bool parse_remote_host(const std::string& output, RemoteHost& out, std::string& error) {
  const std::vector<std::string> words = marked_words(output);
  if (words.size() != 3 || !is_session_folder(words[2])) {
    error = "couldn't make a temporary folder on the server that programs can run from";
    return false;
  }
  out.os = words[0];
  out.arch = release_arch(words[1]);
  out.dir = words[2];
  return true;
}

int run_ssh(const std::vector<std::string>& args) {
  SshOptions opt;
  std::string error;
  if (!parse_ssh_options(args, opt, error)) {
    std::fprintf(stderr, "serane: %s\n", visible(error).c_str());
    return 2;
  }
  if (opt.help) return std::puts(kUsage), 0;
  if (opt.prompt.empty() && !(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))) {
    std::fprintf(stderr, "serane: without a terminal, serane ssh needs a prompt\n");
    return 2;
  }
  install_signals();
  curl_global_init(CURL_GLOBAL_DEFAULT);

  Config cfg;
  if (!make_config(opt, cfg, error)) return fail(error);
  return run_session(opt, cfg);
}

}  // namespace ax
