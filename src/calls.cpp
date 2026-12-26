#include "calls.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <system_error>
#include <vector>

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr int kVersion = 1;
constexpr size_t kMaxRequest = 16 << 20;
constexpr size_t kMaxClients = 64;
constexpr int kSendSeconds = 10;

bool set_flags(int fd, bool nonblocking) {
  const int flags = fcntl(fd, F_GETFL);
  return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && flags >= 0 &&
         fcntl(fd, F_SETFL, nonblocking ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0;
}

bool socket_address(const std::string& path, sockaddr_un& out) {
  out = {};
  out.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof out.sun_path) return false;
  std::memcpy(out.sun_path, path.c_str(), path.size() + 1);
  return true;
}

bool same_user(int fd) {
#if defined(__linux__)
  ucred cred{};
  socklen_t size = sizeof cred;
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 && cred.uid == geteuid();
#else
  uid_t uid = 0;
  gid_t gid = 0;
  return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#endif
}

// Takes the same time however much of it is right.
bool same_key(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) diff = static_cast<unsigned char>(diff | (a[i] ^ b[i]));
  return diff == 0;
}

bool send_all(int fd, const std::string& data) {
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0 || errno != EINTR) return false;
  }
  return true;
}

void answer(int fd, const Value& reply) {
  timeval limit{kSendSeconds, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
  if (set_flags(fd, false)) send_all(fd, reply.dump() + "\n");
  close(fd);
}

Value not_run(const char* why) {
  return Value(Object{{"exit", static_cast<int>(kCallNotRun)}, {"err", std::string("Not run: ") + why}});
}

constexpr const char* kStopped = "serane has stopped waiting for this command, so it can't call MCP tools any more.";

// Appends everything up to the end of `fd`, or until there is more than `limit`. False if reading failed.
bool read_all(int fd, std::string& data, size_t limit) {
  char buf[65536];
  while (data.size() <= limit) {
    const ssize_t n = read(fd, buf, sizeof buf);
    if (n == 0) break;
    if (n > 0) data.append(buf, static_cast<size_t>(n));
    else if (errno != EINTR) return false;
  }
  return true;
}

std::string random_hex(std::random_device& rnd, int words) {
  std::string out;
  char buf[9];
  for (int i = 0; i < words; ++i) {
    std::snprintf(buf, sizeof buf, "%08x", rnd());
    out += buf;
  }
  return out;
}

}  // namespace

// --- In serane

std::unique_ptr<CallServer> CallServer::start(const std::string& dir, std::function<void()> notify) {
  if (dir.empty()) return nullptr;
  std::unique_ptr<CallServer> server(new CallServer);
  std::random_device rnd;
  server->key_ = random_hex(rnd, 4);
  if (!server->listen_at(dir + "/calls-" + random_hex(rnd, 1))) return nullptr;
  server->notify_ = std::move(notify);
  try {
    server->thread_ = std::thread([raw = server.get()] { raw->run(); });
  } catch (const std::system_error&) {
    return nullptr;
  }
  return server;
}

// On false, the destructor removes what was made.
bool CallServer::listen_at(const std::string& path) {
  sockaddr_un addr{};
  if (!socket_address(path, addr)) return false;
  listen_ = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listen_ < 0 || !set_flags(listen_, true)) return false;
  if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) return false;
  path_ = path;  // from here on it has to be removed
  return chmod(path.c_str(), 0600) == 0 && listen(listen_, 64) == 0 && make_pipe(wake_);
}

CallServer::~CallServer() {
  if (!path_.empty()) unlink(path_.c_str());
  if (thread_.joinable()) {
    close(wake_[1]);
    wake_[1] = -1;
    thread_.join();
  }
  if (listen_ >= 0) close(listen_);
  for (int fd : wake_)
    if (fd >= 0) close(fd);
  for (const Call& c : calls_) answer(c.fd, not_run(kStopped));
  for (int fd : unanswered_) close(fd);
}

bool CallServer::waiting() const {
  std::lock_guard<std::mutex> g(mu_);
  return !calls_.empty();
}

bool CallServer::next_call(Call& call) {
  std::lock_guard<std::mutex> g(mu_);
  if (calls_.empty()) return false;
  call = std::move(calls_.front());
  calls_.pop_front();
  return true;
}

void CallServer::handle_next(const Handler& handler, const std::atomic<bool>* cancel) {
  Call call{};
  if (!next_call(call)) return;
  // It sends nothing after its request, so if there is something to read, it has gone.
  pollfd p{call.fd, POLLIN, 0};
  if (poll(&p, 1, 0) != 0) {
    close(call.fd);
    return;
  }
  const Value reply = handler(call.request);
  if (cancel && cancel->load()) unanswered_.push_back(call.fd);
  else answer(call.fd, reply);
}

void CallServer::run() {
  block_sigint();
  std::vector<Client> clients;
  std::vector<pollfd> fds;
  for (;;) {
    const bool room = clients.size() < kMaxClients;
    fds = {{wake_[0], POLLIN, 0}, {room ? listen_ : -1, POLLIN, 0}};
    for (const Client& c : clients) fds.push_back({c.fd, POLLIN, 0});
    if (poll(fds.data(), static_cast<nfds_t>(fds.size()), -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[0].revents) break;

    size_t kept = 0;
    for (size_t i = 0; i < clients.size(); ++i) {
      if (fds[i + 2].revents && !receive(clients[i])) continue;
      if (kept != i) clients[kept] = std::move(clients[i]);
      ++kept;
    }
    clients.resize(kept);
    if (fds[1].revents) accept_client(clients);
  }
  for (const Client& c : clients) answer(c.fd, not_run(kStopped));
}

void CallServer::accept_client(std::vector<Client>& clients) const {
  const int fd = accept(listen_, nullptr, nullptr);
  if (fd < 0) {
    if (errno == EMFILE || errno == ENFILE) usleep(10000);
  } else if (same_user(fd) && set_flags(fd, true)) {
    clients.push_back({fd, ""});
  } else {
    close(fd);
  }
}

// Reads what there is. False once the client is finished with: queued, answered or gone.
bool CallServer::receive(Client& c) {
  char buf[65536];
  const ssize_t n = read(c.fd, buf, sizeof buf);
  if (n < 0 && (errno == EINTR || errno == EAGAIN)) return true;
  if (n > 0) c.data.append(buf, static_cast<size_t>(n));
  if (n <= 0 || c.data.size() > kMaxRequest) {
    close(c.fd);
    return false;
  }
  if (c.data.back() != '\n') return true;
  take_request(c);
  return false;
}

void CallServer::take_request(const Client& c) {
  Value request;
  if (!json::try_parse(c.data, request) || !same_key(request["key"].as_str(), key_))
    return answer(c.fd, not_run("this isn't the command that serane is waiting for."));
  if (request["version"].as_num() != kVersion)
    return answer(c.fd, not_run("it was sent by a different version of serane. Use \"$SERANE_BIN\"."));
  used_ = true;
  {
    std::lock_guard lock(mu_);
    calls_.push_back({c.fd, std::move(request)});
  }
  notify_();
}

namespace {

// The text of a part of an MCP result, or null if it isn't text.
const Value* text_of(const Value& part) {
  const std::string& type = part["type"].as_str();
  const Value* text = nullptr;
  if (type == "text") text = part.find("text");
  else if (type == "resource") text = part["resource"].find("text");
  return text && text->is_string() ? text : nullptr;
}

}  // namespace

std::string mcp_data(const Value& result, std::string& left_out) {
  std::string text;
  size_t texts = 0, others = 0;
  for (const Value& part : result["content"].items()) {
    if (const Value* t = text_of(part)) {
      if (texts++) text += "\n";
      text += t->as_str();
    } else {
      ++others;
    }
  }
  left_out.clear();
  if (others)
    left_out = std::to_string(others) + (others == 1 ? " part that isn't text was" : " parts that aren't text were") +
               " left out; --raw has everything";
  const Value& structured = result["structuredContent"];
  return structured.is_null() ? text : structured.dump();
}

// --- In the command

namespace {

constexpr const char* kUsage = "usage: serane mcp call <tool> [<json>|-] [--raw]";

// Why `serane mcp call` ends without the tool's own result.
struct Failure {
  int code = kCallOk;
  std::string why;
};

// The tool's input from its argument, "-" for stdin.
Failure read_input(const std::string& arg, Value& input) {
  std::string text = arg, error;
  if (text == "-") {
    text.clear();
    if (!read_all(STDIN_FILENO, text, kMaxRequest))
      return {kCallUsage, std::string("can't read stdin: ") + std::strerror(errno)};
  }
  if (!json::try_parse(text, input, &error))
    return {kCallUsage, "the input isn't valid JSON (" + error + "); " + kUsage};
  if (!input.is_object()) return {kCallUsage, std::string("the input must be a JSON object; ") + kUsage};
  return {};
}

// Sends the call to the serane whose $SERANE_CALLS is `to`, and waits for its reply.
Failure exchange(const std::string& to, const std::string& tool, Value input, bool raw, Value& reply) {
  const size_t colon = to.rfind(':');
  if (to == kNoCalls)
    return {kCallNotRun, "Not run: serane couldn't set this up. If TMPDIR is a long path, start serane with a shorter one."};
  if (colon == std::string::npos)
    return {kCallNotRun, "Not run: this only works in a command that serane is running, without tty, if it has MCP servers."};
  const std::string request = Value(Object{{"version", kVersion}, {"key", to.substr(colon + 1)}, {"tool", tool},
                                           {"input", std::move(input)}, {"raw", raw}}).dump() + "\n";
  if (request.size() > kMaxRequest) return {kCallUsage, "the input is too large"};
  sockaddr_un addr{};
  const int fd = socket_address(to.substr(0, colon), addr) ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
  if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
      !send_all(fd, request))  // it isn't used without the newline at its end
    return {kCallNotRun, std::string("Not run: ") + kStopped};

  std::string data;
  read_all(fd, data, std::string::npos - 1);  // a reply cut short lacks its newline
  if (data.empty() || data.back() != '\n' || !json::try_parse(data, reply) || !reply["exit"].is_number())
    return {kCallUnknown, "serane didn't answer, so the tool may or may not have run. Check before calling it again."};
  return {};
}

// Prints what serane answered with. False if its output couldn't be written.
bool print_reply(const Value& reply) {
  std::string out = reply["out"].as_str();
  if (!out.empty() && out.back() != '\n') out += "\n";
  const bool written = std::fwrite(out.data(), 1, out.size(), stdout) == out.size() && std::fflush(stdout) == 0;
  if (!reply["err"].as_str().empty()) std::fprintf(stderr, "%s\n", reply["err"].as_str().c_str());
  return written;
}

}  // namespace

int run_mcp_call(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);
  const auto fail = [](const Failure& f) {
    std::fprintf(stderr, "serane mcp call: %s\n", f.why.c_str());
    return f.code;
  };
  std::vector<std::string> args(argv, argv + argc);
  if (!args.empty() && (args[0] == "-h" || args[0] == "--help")) {
    std::puts(kUsage);
    return 0;
  }
  const bool raw = std::erase(args, "--raw") > 0;
  if (args.empty() || args.size() > 2) return fail({kCallUsage, kUsage});

  Value input(Object{});
  if (args.size() == 2)
    if (const Failure f = read_input(args[1], input); f.code) return fail(f);

  const char* where = std::getenv("SERANE_CALLS");
  Value reply;
  if (const Failure f = exchange(where ? where : "", args[0], std::move(input), raw, reply); f.code) return fail(f);

  const bool written = print_reply(reply);
  const int code = static_cast<int>(reply["exit"].as_num());
  if (code == kCallOk && !written) return fail({kCallFailed, "the tool ran, but its result couldn't be written"});
  return code;
}

}  // namespace ax
