// The parts of `serane ssh` that need no server: its options, what it takes from the setup script, and the relay.
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "agent.hpp"
#include "provider.hpp"
#include "read_only_commands.hpp"
#include "relay.hpp"
#include "run_process.hpp"
#include "ssh.hpp"
#include "ssh_scripts.hpp"

using namespace ax;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

// ---- options ----

struct Parsed {
  SshOptions options;
  std::string error;
  bool ok;
};

static Parsed parse(const std::vector<std::string>& args) {
  Parsed p;
  p.ok = parse_ssh_options(args, p.options, p.error);
  return p;
}

static void test_prompt_and_defaults() {
  const Parsed p = parse({"me@box", "why", "is it down?"});
  CHECK(p.ok);
  CHECK(p.options.host == "me@box");
  CHECK(p.options.prompt == "why is it down?");
  CHECK(p.options.approvals == "auto");
}

static void test_flags() {
  const Parsed p = parse({"--port", "2222", "-i", "key", "box", "-m", "x", "--dir", "/etc", "--", "-y"});
  CHECK(p.ok);
  CHECK(p.options.model == "x");
  CHECK(p.options.dir == "/etc");
  CHECK(p.options.prompt == "-y");  // after --, so not a flag
  CHECK(p.options.approvals == "auto");
  CHECK(p.options.ssh_args == std::vector<std::string>({"-p", "2222", "-i", "key"}));
}

static void test_switches() {
  const Parsed p = parse({"-y", "box", "--no-web", "--no-thinking", "check", "disks"});
  CHECK(p.ok);
  CHECK(p.options.host == "box");
  CHECK(p.options.prompt == "check disks");
  CHECK(p.options.approvals == "sudo");
  CHECK(!p.options.web);
  CHECK(!p.options.thinking);
  CHECK(parse({"--sudo", "box"}).options.approvals == "sudo");
  CHECK(parse({"-h", "--nope"}).options.help);  // nothing after -h is read
}

static void test_rejected_options() {
  const std::vector<std::string> rejected[] = {
      {},
      {"box", "--nope"},
      {"box", "-m"},
      {"--", "-oProxyCommand=evil"},  // it would be an option to ssh
      {"box", "--approvals", "sure"},
      {"box", "--max-requests", "0"},
  };
  for (const auto& args : rejected) CHECK(!parse(args).ok);

  const Parsed port = parse({"-s", "2222", "box"});
  CHECK(!port.ok);
  CHECK(port.error.find("--port 2222") != std::string::npos);
}

// ---- what the setup script reports ----

static std::optional<RemoteHost> remote_host(const std::string& output) {
  RemoteHost host;
  std::string error;
  if (!parse_remote_host(output, host, error)) return std::nullopt;
  return host;
}

static void test_host() {
  const auto arm = remote_host("Welcome!\nserane-ssh:Linux aarch64 /tmp/serane-ssh.Ab12\n");
  CHECK(arm && arm->os == "Linux" && arm->arch == "arm64" && arm->dir == "/tmp/serane-ssh.Ab12");
  const auto unknown = remote_host("serane-ssh:Linux riscv64 /tmp/serane-ssh.a\r\n");
  CHECK(unknown && unknown->arch.empty());

  // No line, no folder, or a folder that isn't one the script makes.
  CHECK(!remote_host(""));
  CHECK(!remote_host("serane-ssh:Linux x86_64"));
  for (const char* dir : {"/", "/home", "/tmp/serane-ssh.a;id", "/tmp/serane-ssh.a/../..", "/tmp/serane-ssh.a'b", "/tmp/serane-ssh.a b"})
    CHECK(!remote_host(std::string("serane-ssh:Linux x86_64 ") + dir));
}

static void test_quote() {
  const std::string hostile = "it's $HOME `id` \"x\"\n\\ end";
  CHECK(run_process({"/bin/sh", "-c", "printf '%s' " + shell_quote(hostile)}, "/", 5000).output == hostile);
}

// ---- commands that only look ----

static void test_read_only() {
  using Command = std::vector<std::string>;
  const Command looks[] = {
      {"systemctl", "status", "nginx"},
      {"systemctl", "--failed"},
      {"journalctl", "-u", "nginx", "--no-pager", "-n", "50"},
      {"ss", "-tlnp"},
      {"docker", "ps", "-a"},
      {"docker", "logs", "--tail", "20", "web"},
      {"/usr/sbin/nginx", "-t"},
  };
  const Command changes[] = {
      {"systemctl", "restart", "nginx"},
      {"systemctl", "-H", "other", "status"},
      {"systemctl", "--user", "stop", "x"},
      {"journalctl", "--vacuum-size=1M"},
      {"journalctl", "--rotate"},
      {"ss", "-K", "dst", "1.2.3.4"},
      {"docker", "rm", "web"},
      {"docker", "exec", "web", "sh"},
      {"docker", "-H", "x", "ps"},
      {"dmesg", "-C"},
      {"nginx"},
      {"nginx", "-s", "stop"},
      {"nginx", "-t", "-c", "/tmp/x"},
  };
  for (const Command& command : looks) CHECK(read_only_segment(command));
  for (const Command& command : changes) CHECK(!read_only_segment(command));
}

// ---- the relay ----

static bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

static sockaddr_in loopback(int port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<uint16_t>(port));
  return address;
}

static void send_text(int fd, const std::string& text) { (void)!write(fd, text.data(), text.size()); }

// Appends what arrives to `data` until `complete` says so or the other end closes.
template <typename Complete>
static void receive(int fd, std::string& data, Complete complete) {
  char buffer[4096];
  while (!complete(data)) {
    const ssize_t got = recv(fd, buffer, sizeof buffer, 0);
    if (got <= 0) return;
    data.append(buffer, static_cast<size_t>(got));
  }
}

// A provider that keeps what it is sent. It refuses requests that have the token "old".
class Upstream {
 public:
  std::string seen;

  Upstream() : listener_(socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in address = loopback(0);
    socklen_t size = sizeof address;
    bind(listener_, reinterpret_cast<sockaddr*>(&address), size);
    listen(listener_, 8);
    getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
    port_ = ntohs(address.sin_port);
    thread_ = std::thread(&Upstream::serve, this);
  }

  ~Upstream() {
    const int stop = socket(AF_INET, SOCK_STREAM, 0);
    const sockaddr_in address = loopback(port_);
    (void)!connect(stop, reinterpret_cast<const sockaddr*>(&address), sizeof address);
    send_text(stop, "QUIT\r\n\r\n");
    thread_.join();
    close(stop);
    close(listener_);
  }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

 private:
  // A POST's body is "{}" here, so it is complete once that arrives.
  static bool whole(const std::string& request) {
    return contains(request, "\r\n\r\n") && (!request.starts_with("POST") || contains(request, "{}"));
  }

  void serve() {
    static const std::string hello = "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nhello";
    static const std::string refused = "HTTP/1.1 401 No\r\ncontent-length: 0\r\nconnection: close\r\n\r\n";
    for (;;) {
      const int client = accept(listener_, nullptr, nullptr);
      if (client < 0) return;
      std::string request;
      receive(client, request, whole);
      const bool quit = request.starts_with("QUIT");
      if (!quit) {
        seen += request;
        send_text(client, contains(request, "Bearer old") ? refused : hello);
      }
      close(client);
      if (quit) return;
    }
  }

  int listener_, port_ = 0;
  std::thread thread_;
};

// The reply is complete at its content-length, or at the last chunk.
static bool reply_complete(const std::string& reply) {
  const size_t body = reply.find("\r\n\r\n"), length = reply.find("content-length: ");
  if (body == std::string::npos) return false;
  if (length == std::string::npos) return reply.ends_with("0\r\n\r\n");
  return reply.size() - body - 4 >= std::stoul(reply.substr(length + 16));
}

static std::string ask(const std::string& path, const std::string& request) {
  const int client = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, path.c_str(), sizeof address.sun_path - 1);
  if (connect(client, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) return close(client), "no connection";
  send_text(client, request);
  std::string reply;
  receive(client, reply, reply_complete);  // or until the relay hangs up
  close(client);
  return reply;
}

static std::string post(const std::string& path, const std::string& headers = "") {
  return "POST " + path + " HTTP/1.1\r\nHost: x\r\n" + headers + "Content-Length: 2\r\n\r\n{}";
}

static void forwards_with_its_own_key(const std::string& path, Upstream& up) {
  const std::string got = ask(path, post("/model/v1/messages", "anthropic-beta: b1\r\nx-api-key: other\r\nx-evil: 1\r\n"));
  CHECK(got.starts_with("HTTP/1.1 200"));
  CHECK(got.ends_with("\r\n5\r\nhello\r\n0\r\n\r\n"));
  CHECK(contains(up.seen, "x-api-key: the-key"));
  CHECK(contains(up.seen, "anthropic-beta: b1"));
  CHECK(!contains(up.seen, "other"));
  CHECK(!contains(up.seen, "x-evil"));
  up.seen.clear();
}

static void refuses_everything_else(const std::string& path, const Upstream& up) {
  for (const std::string& request : {post("/v1/messages"), post("/model/v1/files"), post("/model/v1/messages?x=1"), post("/model/../x"),
                                     post("http://127.0.0.1/"), std::string("DELETE /models HTTP/1.1\r\n\r\n")})
    CHECK(ask(path, request).starts_with("HTTP/1.1 404"));
  CHECK(ask(path, post("/web")).starts_with("HTTP/1.1 400"));  // only web searches
  CHECK(ask(path, "POST /model/v1/messages HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n").empty());
  CHECK(ask(path, "POST /model/v1/messages HTTP/1.1\r\ncontent-length: 99999999999\r\n\r\n").empty());
  CHECK(up.seen.empty());
}

static void test_relay(const std::string& path) {
  Upstream up;
  Config cfg;
  cfg.api = Api::AnthropicMessages;
  cfg.base_url = up.url();
  cfg.api_key = "the-key";
  {
    Relay relay(cfg, 3);
    std::string error;
    CHECK(relay.start(path, error));
    struct stat st {};
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    forwards_with_its_own_key(path, up);
    refuses_everything_else(path, up);
    CHECK(!relay.reached_limit());

    // Listing models is free; model requests count towards the limit of 3.
    (void)ask(path, "GET /models HTTP/1.1\r\n\r\n");
    CHECK(up.seen.starts_with("GET /v1/models?limit=1000 "));
    up.seen.clear();
    CHECK(ask(path, post("/model/v1/messages")).starts_with("HTTP/1.1 403"));
    CHECK(up.seen.empty());
    CHECK(relay.reached_limit());
    CHECK(relay.model_requests() == 1);
  }
  CHECK(access(path.c_str(), F_OK) != 0);
}

// A sign-in that has expired is refreshed here, once, and the server never hears of it.
static void test_relay_refreshes_sign_in(const std::string& path) {
  Upstream up;
  Config cfg;
  cfg.api = Api::OpenAIResponses;
  cfg.base_url = up.url();
  cfg.get_token = [](std::string& token, std::string&, const std::string& rejected) {
    token = rejected == "old" ? "new" : "old";
    return true;
  };
  Relay relay(cfg, 3);
  std::string error;
  CHECK(relay.start(path, error));
  CHECK(ask(path, post("/model/responses")).starts_with("HTTP/1.1 200"));
  CHECK(contains(up.seen, "Bearer new"));
  CHECK(up.seen.find("Bearer old") < up.seen.find("Bearer new"));
}

// ---- credentials ----

static void test_oauth_headers() {
  Config cfg;
  cfg.api = Api::AnthropicMessages;
  cfg.auth_token = "t";
  std::vector<std::string> headers = {"anthropic-beta: a"};
  std::string token, error;
  CHECK(add_credentials(cfg, "", headers, token, error));
  CHECK(headers == std::vector<std::string>({"anthropic-beta: a,oauth-2025-04-20", "authorization: Bearer t"}));
}

// A description for the server has nothing secret, and is a models.json that serane takes.
static void test_provider_description() {
  Provider mine;
  mine.id = mine.label = "mine";
  mine.api = Api::OpenAICompletions;
  mine.base_url = "https://user-secret.example.com";
  mine.key_env = "MY_KEY";
  mine.models = {{"m", 1000, 100, true}};
  mine.headers["x-team"] = "literal-secret";

  const std::string text = describe_provider(mine).dump();
  CHECK(!contains(text, "secret"));
  CHECK(!contains(text, "MY_KEY"));
  std::vector<Provider> list;
  std::string error;
  CHECK(merge_provider_config(list, json::parse(text), error));
  CHECK(list.size() == 1);
  CHECK(list.size() == 1 && list[0].api == Api::OpenAICompletions && list[0].models[0].context_window == 1000 && list[0].models[0].reasoning);
}

int main() {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  for (void (*test)() : {test_prompt_and_defaults, test_flags, test_rejected_options, test_host, test_quote, test_read_only,
                         test_oauth_headers, test_provider_description})
    test();

  char dir[] = "/tmp/serane-relay-XXXXXX";
  if (mkdtemp(dir)) {
    const std::string path = std::string(dir) + "/s";
    test_relay(path);
    test_relay_refreshes_sign_in(path);
    rmdir(dir);
  } else {
    ++failures;
  }
  if (failures) return std::fprintf(stderr, "%d failed\n", failures), 1;
  std::puts("ssh: all passed");
}
