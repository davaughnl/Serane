// The parts of `pikachu ssh` that need no server: its options, what it takes from the setup script, and the relay.
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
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

static bool parse(const std::vector<std::string>& args, SshOptions& o, std::string& error) {
  o = {};
  error.clear();
  return parse_ssh_options(args, o, error);
}

static void test_options() {
  SshOptions o;
  std::string e;
  CHECK(parse({"me@box", "why", "is it down?"}, o, e) && o.host == "me@box" && o.prompt == "why is it down?" && o.approvals == "read");
  CHECK(parse({"--port", "2222", "-i", "key", "box", "-m", "x", "--dir", "/etc", "--", "-y"}, o, e) && o.model == "x" && o.dir == "/etc" &&
        o.prompt == "-y" && o.approvals == "read" && o.ssh_args == std::vector<std::string>({"-p", "2222", "-i", "key"}));
  CHECK(!parse({}, o, e) && !parse({"box", "--nope"}, o, e) && !parse({"box", "-m"}, o, e));
  CHECK(!parse({"--", "-oProxyCommand=evil"}, o, e));  // it would be an option to ssh
  CHECK(!parse({"-p", "2222", "box"}, o, e) && e.find("--port 2222") != std::string::npos);
  CHECK(!parse({"box", "--approvals", "sure"}, o, e) && !parse({"box", "--max-requests", "0"}, o, e));
}

static void test_host() {
  RemoteHost h;
  std::string e;
  CHECK(parse_remote_host("Welcome!\npikachu-ssh:Linux aarch64 /tmp/pikachu-ssh.Ab12\n", h, e) && h.os == "Linux" && h.arch == "arm64" &&
        h.dir == "/tmp/pikachu-ssh.Ab12");
  CHECK(parse_remote_host("pikachu-ssh:Linux riscv64 /tmp/pikachu-ssh.a\r\n", h, e) && h.arch.empty());
  for (const char* bad : {"", "pikachu-ssh:Linux x86_64", "pikachu-ssh:Linux x86_64 /", "pikachu-ssh:Linux x86_64 /home",
                          "pikachu-ssh:Linux x86_64 /tmp/pikachu-ssh.a;id", "pikachu-ssh:Linux x86_64 /tmp/pikachu-ssh.a/../..",
                          "pikachu-ssh:Linux x86_64 /tmp/pikachu-ssh.a'b", "pikachu-ssh:Linux x86_64 /tmp/pikachu-ssh.a b"})
    CHECK(!parse_remote_host(bad, h, e));
}

static void test_quote() {
  const std::string text = "it's $HOME `id` \"x\"\n\\ end";
  const ProcResult r = run_process({"/bin/sh", "-c", "printf '%s' " + shell_quote(text)}, "/", 5000);
  CHECK(r.output == text);
}

static void test_read_only() {
  auto ok = [](std::vector<std::string> w) { return read_only_segment(w); };
  CHECK(ok({"systemctl", "status", "nginx"}) && ok({"systemctl", "--failed"}) && ok({"journalctl", "-u", "nginx", "--no-pager", "-n", "50"}));
  CHECK(ok({"ss", "-tlnp"}) && ok({"docker", "ps", "-a"}) && ok({"docker", "logs", "--tail", "20", "web"}) && ok({"/usr/sbin/nginx", "-t"}));
  CHECK(!ok({"systemctl", "restart", "nginx"}) && !ok({"systemctl", "-H", "other", "status"}) && !ok({"systemctl", "--user", "stop", "x"}));
  CHECK(!ok({"journalctl", "--vacuum-size=1M"}) && !ok({"journalctl", "--rotate"}) && !ok({"ss", "-K", "dst", "1.2.3.4"}));
  CHECK(!ok({"docker", "rm", "web"}) && !ok({"docker", "exec", "web", "sh"}) && !ok({"docker", "-H", "x", "ps"}) && !ok({"dmesg", "-C"}));
  CHECK(!ok({"nginx"}) && !ok({"nginx", "-s", "stop"}) && !ok({"nginx", "-t", "-c", "/tmp/x"}));
}

// A provider that keeps what it is sent. It refuses the first request that has the token "old".
struct Upstream {
  int fd = -1, port = 0;
  std::string seen;
  std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nhello";
  std::thread thread;
  Upstream() {
    fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    bind(fd, reinterpret_cast<sockaddr*>(&a), n);
    listen(fd, 8);
    getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
    port = ntohs(a.sin_port);
    thread = std::thread([this] {
      for (;;) {
        const int c = accept(fd, nullptr, nullptr);
        if (c < 0) return;
        std::string in;
        char buf[4096];
        while (in.find("\r\n\r\n") == std::string::npos || (in.find("{}") == std::string::npos && in.starts_with("POST"))) {
          const ssize_t got = recv(c, buf, sizeof buf, 0);
          if (got <= 0) break;
          in.append(buf, static_cast<size_t>(got));
        }
        if (in.starts_with("QUIT")) { close(c); return; }
        seen += in;
        const std::string out = in.find("Bearer old") != std::string::npos ? "HTTP/1.1 401 No\r\ncontent-length: 0\r\nconnection: close\r\n\r\n" : reply;
        (void)!write(c, out.data(), out.size());
        close(c);
      }
    });
  }
  ~Upstream() {
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    (void)!connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a);
    (void)!write(c, "QUIT\r\n\r\n", 8);
    thread.join();
    close(c), close(fd);
  }
};

static std::string ask(const std::string& path, const std::string& request) {
  const int c = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un a{};
  a.sun_family = AF_UNIX;
  std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
  if (connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return close(c), "no connection";
  (void)!write(c, request.data(), request.size());
  // Until the reply is complete, or the relay hangs up.
  std::string out;
  char buf[4096];
  for (ssize_t n; (n = recv(c, buf, sizeof buf, 0)) > 0;) {
    out.append(buf, static_cast<size_t>(n));
    const size_t body = out.find("\r\n\r\n"), length = out.find("content-length: ");
    if (body == std::string::npos) continue;
    if (length == std::string::npos ? out.ends_with("0\r\n\r\n") : out.size() - body - 4 >= std::stoul(out.substr(length + 16))) break;
  }
  close(c);
  return out;
}

static std::string post(const std::string& path, const std::string& headers = "") {
  return "POST " + path + " HTTP/1.1\r\nHost: x\r\n" + headers + "Content-Length: 2\r\n\r\n{}";
}

static void test_relay() {
  char dir[] = "/tmp/pikachu-relay-XXXXXX";
  if (!mkdtemp(dir)) return void(++failures);
  const std::string path = std::string(dir) + "/s";
  Upstream up;
  Config cfg;
  cfg.api = Api::AnthropicMessages;
  cfg.base_url = "http://127.0.0.1:" + std::to_string(up.port);
  cfg.api_key = "the-key";
  std::string error;
  {
    Relay relay(cfg, 3);
    CHECK(relay.start(path, error));
    struct stat st {};
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    const std::string got = ask(path, post("/model/v1/messages", "anthropic-beta: b1\r\nx-api-key: other\r\nx-evil: 1\r\n"));
    CHECK(got.starts_with("HTTP/1.1 200") && got.ends_with("\r\n5\r\nhello\r\n0\r\n\r\n"));
    CHECK(up.seen.find("x-api-key: the-key") != std::string::npos && up.seen.find("anthropic-beta: b1") != std::string::npos);
    CHECK(up.seen.find("other") == std::string::npos && up.seen.find("x-evil") == std::string::npos);
    up.seen.clear();
    for (const std::string& bad : {post("/v1/messages"), post("/model/v1/files"), post("/model/v1/messages?x=1"), post("/model/../x"),
                                   post("http://127.0.0.1/"), std::string("DELETE /models HTTP/1.1\r\n\r\n")})
      CHECK(ask(path, bad).starts_with("HTTP/1.1 404"));
    CHECK(ask(path, post("/web")).starts_with("HTTP/1.1 400"));                   // only web searches
    CHECK(ask(path, "POST /model/v1/messages HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n").empty());
    CHECK(ask(path, "POST /model/v1/messages HTTP/1.1\r\ncontent-length: 99999999999\r\n\r\n").empty());
    CHECK(up.seen.empty() && !relay.reached_limit());
    (void)ask(path, "GET /models HTTP/1.1\r\n\r\n");
    CHECK(up.seen.starts_with("GET /v1/models?limit=1000 "));
    up.seen.clear();
    CHECK(ask(path, post("/model/v1/messages")).starts_with("HTTP/1.1 403") && up.seen.empty() && relay.reached_limit());
    CHECK(relay.model_requests() == 1);
  }
  CHECK(access(path.c_str(), F_OK) != 0);
  // A sign-in that has expired is refreshed here, once, and the server never hears of it.
  up.seen.clear();
  cfg.api = Api::OpenAIResponses;
  cfg.api_key.clear();
  cfg.get_token = [](std::string& token, std::string&, const std::string& rejected) { return token = rejected == "old" ? "new" : "old", true; };
  {
    Relay relay(cfg, 3);
    CHECK(relay.start(path, error));
    CHECK(ask(path, post("/model/responses")).starts_with("HTTP/1.1 200"));
    CHECK(up.seen.find("Bearer old") < up.seen.find("Bearer new") && up.seen.find("Bearer new") != std::string::npos);
  }
  rmdir(dir);
}

static void test_credentials() {
  Config cfg;
  std::vector<std::string> h = {"anthropic-beta: a"};
  std::string token, error;
  cfg.api = Api::AnthropicMessages;
  cfg.auth_token = "t";
  CHECK(add_credentials(cfg, "", h, token, error) && h == std::vector<std::string>({"anthropic-beta: a,oauth-2025-04-20", "authorization: Bearer t"}));
  // A description for the server has nothing secret, and is a models.json that pikachu takes.
  Provider p;
  p.id = p.label = "mine";
  p.api = Api::OpenAICompletions;
  p.base_url = "https://user-secret.example.com";
  p.key_env = "MY_KEY";
  p.models = {{"m", 1000, 100, true}};
  p.headers["x-team"] = "literal-secret";
  const std::string text = describe_provider(p).dump();
  CHECK(text.find("secret") == std::string::npos && text.find("MY_KEY") == std::string::npos);
  std::vector<Provider> list;
  CHECK(merge_provider_config(list, json::parse(text), error) && list.size() == 1 && list[0].models[0].context_window == 1000 &&
        list[0].models[0].reasoning && list[0].api == Api::OpenAICompletions);
}

int main() {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  test_options();
  test_host();
  test_quote();
  test_read_only();
  test_relay();
  test_credentials();
  if (failures) return std::fprintf(stderr, "%d failed\n", failures), 1;
  std::puts("ssh: all passed");
}
