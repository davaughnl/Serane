#include "chatgpt.hpp"
#include "digest.hpp"
#include "media.hpp"
#include "util.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "agent.hpp"
#include "http.hpp"
#include "rpc.hpp"
#include "tools.hpp"
#include "file_io.hpp"
#include "run_process.hpp"

namespace ax {

namespace {

using json::Object;
using json::Value;

constexpr const char* kResource = "https://api.openai.com/v1";
constexpr const char* kPlanScope = "chatgpt.tokens.use.direct";
constexpr const char* kScopes = "openid profile email offline_access resource.invoke chatgpt.tokens.use.direct";
constexpr const char* kNewClient = "dynamic_agent_client";
constexpr const char* kCallback = "/auth/callback";
constexpr const char* kUsage = "https://chatgpt.com/settings/usage";
constexpr int64_t kRefreshEarly = 300;  // seconds
constexpr int kLoginWaitMs = 10 * 60 * 1000;
constexpr long kHttpMs = 30000;

// Tests stand in for OpenAI with a local server. Only this machine is accepted.
std::string test_server() {
  const std::string url = env_value("SERANE_TEST_CHATGPT");
  return url.starts_with("http://127.0.0.1:") ? url : "";
}

std::string issuer() {
  const std::string test = test_server();
  return test.empty() ? "https://auth.openai.com" : test;
}

int64_t now_s() { return static_cast<int64_t>(std::time(nullptr)); }

std::string random_bytes(size_t n) {
  std::random_device rnd;
  std::string out(n, '\0');
  for (char& c : out) c = static_cast<char>(rnd());
  return out;
}

// A random (version 4) UUID.
std::string new_host_id() {
  std::string bytes = random_bytes(16);
  const auto stamp = [&](size_t at, int keep, int set) { bytes[at] = static_cast<char>((bytes[at] & keep) | set); };
  stamp(6, 0x0F, 0x40);  // the version
  stamp(8, 0x3F, 0x80);  // the variant
  const std::string hex = hex_encode(bytes);
  std::string id = "urn:uuid:";
  size_t from = 0;
  for (const size_t digits : {8, 4, 4, 4, 12}) {
    if (from) id += '-';
    id += hex.substr(from, digits);
    from += digits;
  }
  return id;
}

// --- Query strings

using Params = std::vector<std::pair<std::string, std::string>>;

// The value of a hex digit, or -1.
int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string url_encode(const std::string& s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : s) {
    if (std::isalnum(c) || std::string_view("-_.~").find(static_cast<char>(c)) != std::string_view::npos)
      out += static_cast<char>(c);
    else
      out += {'%', kHex[c >> 4], kHex[c & 15]};
  }
  return out;
}

std::string url_decode(std::string_view s) {
  std::string out;
  while (!s.empty()) {
    size_t used = 1;
    char c = s.front() == '+' ? ' ' : s.front();
    if (c == '%' && s.size() >= 3) {
      const int high = hex_digit(s[1]), low = hex_digit(s[2]);
      if (high >= 0 && low >= 0) {
        c = static_cast<char>(high << 4 | low);
        used = 3;
      }
    }
    out += c;
    s.remove_prefix(used);
  }
  return out;
}

std::string encode(const Params& params) {
  std::string out;
  const char* separator = "";
  for (const auto& [name, value] : params) {
    out += separator + name + "=" + url_encode(value);
    separator = "&";
  }
  return out;
}

// What is before the first `mark` in `rest`, which is left with what follows it.
std::string_view cut(std::string_view& rest, char mark) {
  const size_t at = rest.find(mark);
  const std::string_view head = rest.substr(0, at);
  rest.remove_prefix(at == std::string_view::npos ? rest.size() : at + 1);
  return head;
}

// The pairs of a query string, as an object. A part without "=" is left out.
Value decode_query(std::string_view query) {
  Value out(Object{});
  while (!query.empty()) {
    std::string_view value = cut(query, '&');
    if (value.find('=') == std::string_view::npos) continue;
    const std::string_view name = cut(value, '=');
    out.set(url_decode(name), url_decode(value));
  }
  return out;
}

// --- The stored session

bool has_scope(const std::string& scopes, const std::string& scope) {
  std::string_view rest = scopes;
  while (!rest.empty())
    if (cut(rest, ' ') == scope) return true;
  return false;
}

// A file descriptor, closed with its owner.
class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() { reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;

  void reset(int fd = -1) {
    if (fd_ >= 0) close(fd_);
    fd_ = fd;
  }
  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }

 private:
  int fd_;
};

// Refresh tokens can be used once, so only one serane may use one at a time. Waits for the lock unless
// cancelled.
bool wait_for_lock(int fd) {
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    if ((errno != EINTR && errno != EWOULDBLOCK) || g_cancel.load()) return false;
    usleep(20000);
  }
  return true;
}

// {"host_id", "client_id", "need_consent", "session": {...}}. The host and client ids
// outlive the session, so signing in again doesn't register serane again.
class Store {
 public:
  Store() : data(Object{}), dir_(expand_home("~/.serane")) {
    if (dir_[0] != '/') return;
    mkdir(dir_.c_str(), 0700);
    lock_.reset(open((dir_ + "/chatgpt.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (lock_ && !wait_for_lock(lock_.get())) lock_.reset();
    if (locked()) read();
  }

  bool locked() const { return static_cast<bool>(lock_); }
  std::string path() const { return dir_ + "/chatgpt.json"; }
  const std::string& client_id() const { return data["client_id"].as_str(); }
  const Value& session() const { return data["session"]; }
  const std::string& refresh_token() const { return session()["refresh_token"].as_str(); }

  bool save(std::string& error) {
    if (!locked()) {
      error = "couldn't lock " + path();
      return false;
    }
    return make_private(error) && write_all(path(), data.dump() + "\n", error);
  }

  bool forget_session(std::string& error) {
    data.set("session", Value());
    return save(error);
  }

  Value data;

 private:
  // A file that isn't there, or doesn't hold an object, counts as empty.
  void read() {
    std::string text;
    Value stored;
    if (current_text(path(), text) && json::try_parse(text, stored) && stored.is_object()) data = std::move(stored);
  }

  // Private from the start: write_all() keeps the permissions of a file that exists.
  bool make_private(std::string& error) const {
    const Fd file(open(path().c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file && fchmod(file.get(), 0600) == 0) return true;
    error = "cannot write " + path() + ": " + std::strerror(errno);
    return false;
  }

  std::string dir_;
  Fd lock_;
};

// --- Talking to the sign-in server

// What came of a request to a sign-in endpoint. `error` is "" if it was accepted. `code` is the OAuth error of a
// refusal, or "" if the server couldn't be reached or had a problem of its own.
struct Reply {
  Value body;
  std::string code, error;

  bool ok() const { return error.empty(); }
};

std::string oauth_code(const std::string& error_body) {
  Value v;
  if (!json::try_parse(error_body, v)) return "";
  return v["error"].is_string() ? v["error"].as_str() : v["error"]["code"].as_str();
}

Reply post(const std::string& path, const Params& params) {
  HttpClient http;
  std::string body;
  const std::string form = encode(params);
  const HttpResult r = http.fetch(issuer() + path, {}, &form, body, g_cancel, kHttpMs);
  Reply reply;
  if (r.aborted) {
    reply.error = "interrupted";
  } else if (!r.error.empty()) {
    reply.error = "network error: " + r.error;
  } else if (r.status != 200) {
    if (r.status < 500) reply.code = oauth_code(r.error_body);
    reply.error = "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
  } else if (!body.empty() && !json::try_parse(body, reply.body)) {
    reply.error = "the sign-in server's reply isn't valid JSON";
  }
  return reply;
}

// Leaves the session untouched unless the reply is complete.
bool take_tokens(const Value& reply, Value& session, std::string& error) {
  for (const char* required : {"access_token", "refresh_token"}) {
    if (!reply[required].as_str().empty()) continue;
    error = "the sign-in server didn't send the tokens";
    return false;
  }
  for (const char* k : {"access_token", "refresh_token", "id_token", "token_type", "scope"})
    if (reply[k].is_string()) session.set(k, reply[k]);
  session.set("expires_at", now_s() + static_cast<int64_t>(reply["expires_in"].as_num(3600)));
  return true;
}

// "" once the token is revoked, else why it may not be. Tries three times unless the server refuses it.
std::string revoke(const std::string& refresh_token, const std::string& client_id) {
  const Params params{{"token", refresh_token}, {"token_type_hint", "refresh_token"}, {"client_id", client_id}};
  Reply reply = post("/api/accounts/oauth/revoke", params);
  for (const unsigned wait : {1u, 2u}) {
    if (reply.ok() || !reply.code.empty() || g_cancel.load()) break;
    sleep(wait);
    reply = post("/api/accounts/oauth/revoke", params);
  }
  return reply.error;
}

// --- The browser's way back

// Reads the first line of a request, without waiting long: browsers open connections they don't use.
std::string request_line(int fd) {
  using std::chrono::steady_clock;
  const auto deadline = steady_clock::now() + std::chrono::seconds(2);
  const auto readable = [&] {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - steady_clock::now()).count();
    pollfd p{fd, POLLIN, 0};
    return left > 0 && poll(&p, 1, static_cast<int>(left)) > 0;
  };
  std::string in;
  char buf[4096];
  while (in.find('\n') == std::string::npos && in.size() < 32768 && readable()) {
    const ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n <= 0) break;
    in.append(buf, static_cast<size_t>(n));
  }
  return in.substr(0, in.find_first_of("\r\n"));
}

void send_all(int fd, std::string_view rest) {
  while (!rest.empty()) {
    const ssize_t n = send(fd, rest.data(), rest.size(), 0);
    if (n <= 0) return;
    rest.remove_prefix(static_cast<size_t>(n));
  }
}

void respond(int fd, const char* status, const std::string& text) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>serane</title><p>" + text;
  send_all(fd, std::string("HTTP/1.1 ") + status +
                   "\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nReferrer-Policy: "
                   "no-referrer\r\nConnection: close\r\nContent-Length: " +
                   std::to_string(body.size()) + "\r\n\r\n" + body);
}

// The query of a request for the callback page, or nothing.
Value callback_params(const std::string& line) {
  const std::string start = std::string("GET ") + kCallback + "?";
  if (!line.starts_with(start)) return Value(Object{});
  return decode_query(std::string_view(line).substr(start.size(), line.rfind(" HTTP/") - start.size()));
}

// A web server on this machine for as long as one sign-in takes.
class CallbackServer {
 public:
  CallbackServer() : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
    if (fd_ && !listen_on_loopback()) fd_.reset();
  }

  bool listening() const { return static_cast<bool>(fd_); }
  std::string redirect_uri() const { return "http://127.0.0.1:" + std::to_string(port_) + kCallback; }

  // Waits for the browser to come back with our `state`. Anything else that connects is ignored.
  bool wait(const std::string& state, Value& params, std::string& error) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLoginWaitMs);
    while (!g_cancel.load()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        error = "timed out waiting for the browser";
        return false;
      }
      if (serve_one(state, params)) return true;
    }
    error = "interrupted";
    return false;
  }

 private:
  bool listen_on_loopback() {
    fcntl(fd_.get(), F_SETFD, FD_CLOEXEC);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    auto* generic = reinterpret_cast<sockaddr*>(&addr);
    if (bind(fd_.get(), generic, len) != 0 || listen(fd_.get(), 16) != 0 || getsockname(fd_.get(), generic, &len) != 0)
      return false;
    port_ = ntohs(addr.sin_port);
    return true;
  }

  // Answers a connection if one arrives shortly. True if it was the browser coming back.
  bool serve_one(const std::string& state, Value& params) const {
    pollfd p{fd_.get(), POLLIN, 0};
    if (poll(&p, 1, 100) <= 0) return false;
    const Fd client(accept(fd_.get(), nullptr, nullptr));
    if (!client) return false;
    fcntl(client.get(), F_SETFD, FD_CLOEXEC);
    Value got = callback_params(request_line(client.get()));
    if (got["state"].as_str() != state) {
      respond(client.get(), "404 Not Found", "Not found.");
      return false;
    }
    respond(client.get(), "200 OK", "You can close this tab and go back to serane.");
    params = std::move(got);
    return true;
  }

  Fd fd_;
  int port_ = 0;
};

// --- RS256, to check the ID token. Only public values are involved, so this doesn't need to run in constant time.

using Big = std::vector<uint32_t>;  // little-endian, always the same length as the modulus

Big to_big(const std::string& bytes, size_t words) {
  Big out(words, 0);
  for (size_t i = 0; i < bytes.size() && i / 4 < words; ++i)
    out[i / 4] |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[bytes.size() - 1 - i])) << (8 * (i % 4));
  return out;
}

std::string to_bytes(const Big& value, size_t len) {
  std::string out(len, '\0');
  for (size_t i = 0; i < len; ++i) out[len - 1 - i] = static_cast<char>(value[i / 4] >> (8 * (i % 4)) & 0xFF);
  return out;
}

bool less(const Big& a, const Big& b) {
  return std::lexicographical_compare(a.rbegin(), a.rend(), b.rbegin(), b.rend());
}

// Arithmetic modulo n, on numbers below n.
class Modulus {
 public:
  explicit Modulus(const Big& n) : n_(n) {}

  // base to the power e, for e of at least 1: from the top bit down, square, and multiply where the bit is set.
  Big power(const Big& base, uint32_t e) const {
    Big out = base;
    int bit = 31;
    while (!(e >> bit & 1)) --bit;
    while (bit-- > 0) {
      out = multiply(out, out);
      if (e >> bit & 1) out = multiply(out, base);
    }
    return out;
  }

 private:
  Big multiply(const Big& a, const Big& b) const {
    Big out(n_.size(), 0);
    for (size_t i = n_.size() * 32; i-- > 0;) {
      add(out, Big(out));
      if (b[i / 32] >> (i % 32) & 1) add(out, a);
    }
    return out;
  }

  void add(Big& a, const Big& b) const {
    uint64_t carry = 0;
    for (size_t i = 0; i < a.size(); ++i) {
      carry += static_cast<uint64_t>(a[i]) + b[i];
      a[i] = static_cast<uint32_t>(carry);
      carry >>= 32;
    }
    if (carry || !less(a, n_)) subtract_n(a);
  }

  void subtract_n(Big& a) const {
    uint64_t borrow = 0;
    for (size_t i = 0; i < a.size(); ++i) {
      const uint64_t d = static_cast<uint64_t>(a[i]) - n_[i] - borrow;
      a[i] = static_cast<uint32_t>(d);
      borrow = d >> 63;
    }
  }

  Big n_;
};

// PKCS #1 v1.5: what a signature of `signed_text` has to decrypt to, `len` bytes, padding included.
std::string padded_digest(const std::string& signed_text, size_t len) {
  const std::string info("\x30\x31\x30\x0d\x06\x09\x60\x86\x48\x01\x65\x03\x04\x02\x01\x05\x00\x04\x20", 19);
  const std::string tail = std::string(1, '\0') + info + sha256(signed_text);
  return std::string("\x00\x01", 2) + std::string(len - 2 - tail.size(), '\xff') + tail;
}

bool rsa_sha256_ok(std::string n_bytes, const std::string& e_bytes, const std::string& sig, const std::string& signed_text) {
  n_bytes.erase(0, n_bytes.find_first_not_of('\0'));
  const size_t len = n_bytes.size();
  if (len < 256 || len > 1024 || sig.size() != len || e_bytes.empty() || e_bytes.size() > 4) return false;
  if (!(static_cast<unsigned char>(n_bytes.back()) & 1)) return false;
  const size_t words = (len + 3) / 4;
  const Big n = to_big(n_bytes, words), s = to_big(sig, words);
  uint32_t e = 0;
  for (unsigned char c : e_bytes) e = e << 8 | c;
  if (e < 3 || !(e & 1) || !less(s, n)) return false;
  return to_bytes(Modulus(n).power(s, e), len) == padded_digest(signed_text, len);
}

// --- ID tokens

// header.payload.signature, each decoded.
struct Jwt {
  Value header;
  std::string signed_text, signature;
};

bool read_jwt(const std::string& token, Jwt& out, Value& claims) {
  const size_t a = token.find('.'), b = a == std::string::npos ? a : token.find('.', a + 1);
  if (b == std::string::npos) return false;
  std::string header, payload;
  if (!base64url_decode(token.substr(0, a), header) || !base64url_decode(token.substr(a + 1, b - a - 1), payload) ||
      !base64url_decode(token.substr(b + 1), out.signature) || !json::try_parse(header, out.header) ||
      !json::try_parse(payload, claims))
    return false;
  out.signed_text = token.substr(0, b);
  return true;
}

bool signed_by(const Jwt& jwt, const Value& key) {
  if (jwt.header["alg"].as_str() != "RS256" || key["kty"].as_str() != "RSA" ||
      key["kid"].as_str() != jwt.header["kid"].as_str() || (key["use"].is_string() && key["use"].as_str() != "sig"))
    return false;
  std::string n, e;
  return base64url_decode(key["n"].as_str(), n) && base64url_decode(key["e"].as_str(), e) &&
         rsa_sha256_ok(n, e, jwt.signature, jwt.signed_text);
}

// The audience is one id or a list of them.
bool meant_for(const Value& aud, const std::string& client_id) {
  if (aud.as_str() == client_id) return true;
  return std::ranges::any_of(aud.items(), [&](const Value& one) { return one.as_str() == client_id; });
}

}  // namespace

static const char kBase64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64url(std::string_view data) {
  std::string out = base64(data);
  std::erase(out, '=');
  std::ranges::replace(out, '+', '-');
  std::ranges::replace(out, '/', '_');
  return out;
}

bool base64url_decode(std::string_view text, std::string& out) {
  out.clear();
  uint32_t buf = 0;
  int bits = 0;
  for (char c : text) {
    const char* p = c ? std::strchr(kBase64Url, c) : nullptr;
    if (!p) return false;
    buf = (buf << 6 | static_cast<uint32_t>(p - kBase64Url)) & 0xFFFF;
    if ((bits += 6) >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>(buf >> bits & 0xFF));
    }
  }
  return text.size() % 4 != 1;
}

bool check_id_token(const std::string& token, const json::Value& jwks, const std::string& iss, const std::string& client_id,
                    const std::string& nonce, int64_t now, json::Value& claims, std::string& error) {
  Jwt jwt;
  if (!read_jwt(token, jwt, claims)) {
    error = "the ID token can't be read";
    return false;
  }
  if (!std::ranges::any_of(jwks["keys"].items(), [&](const Value& key) { return signed_by(jwt, key); })) {
    error = "the ID token's signature isn't valid";
    return false;
  }
  if (claims["iss"].as_str() != iss || client_id.empty() || !meant_for(claims["aud"], client_id) ||
      claims["sub"].as_str().empty() || nonce.empty() || claims["nonce"].as_str() != nonce ||
      claims["exp"].as_num() <= static_cast<double>(now - 60)) {
    error = "the ID token isn't for this sign-in";
    return false;
  }
  return true;
}

std::string chatgpt_base_url() {
  const std::string test = test_server();
  return test.empty() ? kResource : test + "/v1";
}

bool chatgpt_signed_in() {
  std::string text;
  Value v;
  return current_text(expand_home("~/.serane/chatgpt.json"), text) && json::try_parse(text, v) &&
         !v["session"]["refresh_token"].as_str().empty();
}

namespace {

// What the server says when a refresh token won't ever work again.
bool session_is_over(const std::string& code) {
  static constexpr std::string_view kDead[] = {"invalid_grant",         "invalid_refresh_token",
                                               "token_expired",         "refresh_token_expired",
                                               "refresh_token_invalidated", "refresh_token_reused"};
  return std::ranges::find(kDead, code) != std::end(kDead);
}

Reply request_refresh(const Store& store) {
  return post("/api/accounts/oauth/token", {{"grant_type", "refresh_token"},
                                            {"client_id", store.client_id()},
                                            {"refresh_token", store.refresh_token()},
                                            {"resource", kResource}});
}

// After a refresh that was refused or didn't get through. True if the access token can be used all the same.
bool after_failed_refresh(Store& store, const Reply& reply, bool still_works, std::string& error) {
  if (session_is_over(reply.code)) {
    std::string ignored;
    store.forget_session(ignored);
    error = "your ChatGPT sign-in has ended; run `serane login` to sign in again";
    return false;
  }
  if (still_works) {
    error.clear();
    return true;
  }
  error = "couldn't refresh the ChatGPT sign-in: " + reply.error;
  return false;
}

// Replaces the tokens in `store` with the ones in `reply`. True if the new access token can be used.
bool keep_new_tokens(Store& store, const Value& reply, std::string& token, std::string& error) {
  Value session = store.session();
  if (!take_tokens(reply, session, error)) return false;
  store.data.set("session", session);
  // The old refresh token no longer works, so the new one must not be lost.
  if (!store.save(error)) {
    error = "couldn't save the ChatGPT sign-in (" + error + "); you may need to run `serane login` again";
    return false;
  }
  token = session["access_token"].as_str();
  if (has_scope(session["scope"].as_str(), kPlanScope)) return true;
  error = "serane is no longer allowed to use your ChatGPT plan; run `serane login` to allow it again";
  return false;
}

// --- Signing in

void open_browser(const std::string& url) {
#ifdef __APPLE__
  const char* opener = "/usr/bin/open";
#else
  const char* opener = "xdg-open";
#endif
  if (test_server().empty()) run_process({opener, url}, "/", 10000, &g_cancel);
}

bool verify_id_token(const Value& session, const std::string& client_id, const std::string& nonce, Value& claims,
                     std::string& error) {
  HttpClient http;
  std::string keys;
  Value jwks;
  const HttpResult r = http.fetch(issuer() + "/.well-known/jwks.json", {}, nullptr, keys, g_cancel, kHttpMs);
  if (r.status != 200 || !r.error.empty() || !json::try_parse(keys, jwks)) {
    error = "couldn't get OpenAI's public keys";
    return false;
  }
  return check_id_token(session["id_token"].as_str(), jwks, issuer(), client_id, nonce, now_s(), claims, error);
}

// Why a step of signing in failed, if it did.
using Failure = std::optional<std::string>;

// One sign-in, step by step.
class SignIn {
 public:
  // Reads what outlasts a session, and makes a host id the first time. The lock isn't held after this, while the
  // user is in the browser.
  bool load(std::string& why) {
    Store store;
    if (store.data["host_id"].as_str().empty()) {
      store.data.set("host_id", new_host_id());
      if (!store.save(why)) return false;
    }
    host_id_ = store.data["host_id"].as_str();
    client_id_ = store.client_id();
    consent_ = store.data["need_consent"].as_bool();
    first_ = client_id_.empty();
    return true;
  }

  // Sends the user to the browser, and waits for what it brings back.
  Failure ask_browser(const std::function<void(const std::string&)>& show_url, Value& back) {
    const CallbackServer server;
    if (!server.listening()) return std::string("couldn't listen for the browser: ") + std::strerror(errno);
    redirect_ = server.redirect_uri();
    const std::string url = authorize_url();
    show_url(url);
    open_browser(url);
    std::string error;
    if (!server.wait(state_, back, error)) return error;
    return std::nullopt;
  }

  // Checks what the browser brought back, and takes the client id of a new registration.
  Failure accept_callback(const Value& back) {
    if (const std::string& e = back["error"].as_str(); !e.empty())
      return e == "access_denied" ? "it was declined in the browser" : e + " " + back["error_description"].as_str();
    const std::string& issued = back["client_id"].as_str();
    if (first_) client_id_ = issued;
    if (client_id_.empty() || client_id_ == kNewClient) return "the registration wasn't completed";
    if (!issued.empty() && issued != client_id_) return "the reply is for a different registration";
    if (back["code"].as_str().empty()) return "the browser came back without a code";
    return std::nullopt;
  }

  Failure exchange(const std::string& code) {
    const Reply reply = post("/api/accounts/oauth/token", {{"grant_type", "authorization_code"},
                                                           {"client_id", client_id_},
                                                           {"code", code},
                                                           {"code_verifier", verifier_},
                                                           {"redirect_uri", redirect_},
                                                           {"resource", kResource}});
    if (reply.code == "invalid_client")
      return reply.error + " (to register serane again, delete ~/.serane/chatgpt.json)";
    if (!reply.ok()) return reply.error;
    std::string error;
    if (!take_tokens(reply.body, session_, error)) return error;
    return std::nullopt;
  }

  // Checks the ID token and stores the session. The tokens are already issued, so a failure has to revoke() them.
  Failure finish() {
    std::string error;
    if (!verify_id_token(session_, client_id_, nonce_, claims_, error)) return error;
    const bool allowed = has_scope(session_["scope"].as_str(), kPlanScope);
    if (!keep(allowed, error)) return error;
    if (!allowed)
      return "you signed in, but didn't let serane use your ChatGPT plan. Run `serane login` to allow it, or use an API key";
    return std::nullopt;
  }

  void revoke_tokens() const { revoke(session_["refresh_token"].as_str(), client_id_); }

  std::string welcome() const {
    const std::string& email = claims_["email"].as_str();
    std::string out = "Signed in to ChatGPT" + (email.empty() ? "" : " as " + visible(email)) + ".\n";
    if (first_) out += "You're using your ChatGPT plan: requests count towards its limits, not an OpenAI API bill.\n";
    return out + "Manage usage: " + kUsage + "\n";
  }

 private:
  std::string authorize_url() const {
    Params params = {{"client_id", first_ ? kNewClient : client_id_}};
    if (first_) params.emplace_back("agent_name_hint", "serane");
    params.insert(params.end(), {{"ext_agent_host_id", host_id_},
                                 {"response_type", "code"},
                                 {"redirect_uri", redirect_},
                                 {"scope", kScopes},
                                 {"resource", kResource},
                                 {"state", state_},
                                 {"nonce", nonce_},
                                 {"code_challenge_method", "S256"},
                                 {"code_challenge", base64url(sha256(verifier_))}});
    if (consent_) params.emplace_back("prompt", "consent");
    return issuer() + "/api/accounts/authorize?" + encode(params);
  }

  // Without permission to use the plan there is no session to keep, but the registration is remembered.
  // An earlier session isn't revoked: that could end this one too, since they share a registration.
  bool keep(bool allowed, std::string& error) {
    Store store;
    session_.set("issuer", claims_["iss"]);
    session_.set("subject", claims_["sub"]);
    session_.set("email", claims_["email"]);
    store.data.set("host_id", host_id_);
    store.data.set("client_id", client_id_);
    store.data.set("need_consent", !allowed);
    store.data.set("session", allowed ? session_ : Value());
    return store.save(error);
  }

  // What outlasts a session: the ids, and whether to ask for consent again.
  std::string host_id_, client_id_;
  bool consent_ = false, first_ = false;
  // The secrets of this sign-in.
  std::string redirect_;
  const std::string state_ = base64url(random_bytes(32)), nonce_ = base64url(random_bytes(32)),
                    verifier_ = base64url(random_bytes(48));
  // What it got.
  Value session_{Object{}}, claims_;
};

}  // namespace

bool chatgpt_token(std::string& token, std::string& error, const std::string& rejected) {
  static std::mutex mu;  // a lock on a file doesn't hold between threads
  std::lock_guard<std::mutex> g(mu);
  Store store;
  if (!store.locked()) {
    error = g_cancel.load() ? "interrupted" : "couldn't lock " + store.path();
    return false;
  }
  if (store.refresh_token().empty()) {
    error = "not signed in to ChatGPT; run `serane login`";
    return false;
  }
  token = store.session()["access_token"].as_str();
  const int64_t left = static_cast<int64_t>(store.session()["expires_at"].as_num()) - now_s();
  // Another serane may have replaced the rejected token already.
  if (left > kRefreshEarly && (rejected.empty() || token != rejected)) return true;
  const Reply reply = request_refresh(store);
  if (!reply.ok()) return after_failed_refresh(store, reply, left > 0 && rejected.empty(), error);
  return keep_new_tokens(store, reply.body, token, error);
}

bool chatgpt_sign_in(const std::function<void(const std::string&)>& show_url, std::string& done, std::string& why) {
  SignIn flow;
  if (!flow.load(why)) return false;

  Value back;
  Failure failure = flow.ask_browser(show_url, back);
  if (!failure) failure = flow.accept_callback(back);
  if (!failure) failure = flow.exchange(back["code"].as_str());
  if (!failure) {
    failure = flow.finish();
    if (failure) flow.revoke_tokens();
  }
  if (failure) {
    why = "couldn't sign in: " + *failure;
    return false;
  }
  done = flow.welcome();
  return true;
}

int chatgpt_login() {
  std::string done, why;
  const bool ok = chatgpt_sign_in(
      [](const std::string& url) {
        std::printf("Continue with ChatGPT in your browser. If it doesn't open, go to:\n%s\n", url.c_str());
        std::fflush(stdout);
      },
      done, why);
  if (!ok) {
    std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
    return g_cancel.load() ? 130 : 1;
  }
  std::printf("%sTo use it: serane -s chatgpt\n", done.c_str());
  return 0;
}

bool chatgpt_sign_out(std::string& done, std::string& why) {
  Store store;
  if (!store.locked()) {
    why = "couldn't lock " + store.path();
    return false;
  }
  if (store.refresh_token().empty()) {
    done = "Not signed in to ChatGPT.\n";
    return true;
  }
  const std::string unconfirmed = revoke(store.refresh_token(), store.client_id());
  if (!store.forget_session(why)) {
    why = "couldn't delete the sign-in: " + why;
    return false;
  }
  done = "Signed out of ChatGPT.\n";
  if (!unconfirmed.empty())
    done += "OpenAI didn't confirm it (" + visible(unconfirmed) + "). To make sure, disconnect serane in ChatGPT's settings.\n";
  return unconfirmed.empty();
}

int chatgpt_logout() {
  std::string done, why;
  const bool ok = chatgpt_sign_out(done, why);
  std::fputs(done.c_str(), stdout);
  if (!why.empty()) std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
  return ok ? 0 : 1;
}

}  // namespace ax
