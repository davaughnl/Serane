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
#include <random>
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

std::string new_host_id() {
  std::string b = random_bytes(16);
  b[6] = static_cast<char>((b[6] & 0x0F) | 0x40);  // UUID version 4
  b[8] = static_cast<char>((b[8] & 0x3F) | 0x80);
  std::string id = hex_encode(b);
  for (int at : {20, 16, 12, 8}) id.insert(at, 1, '-');
  return "urn:uuid:" + id;
}

// --- Query strings

using Params = std::vector<std::pair<std::string, std::string>>;

std::string url_encode(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || std::strchr("-_.~", c)) {
      out.push_back(static_cast<char>(c));
      continue;
    }
    char escaped[4];
    std::snprintf(escaped, sizeof escaped, "%%%02X", c);
    out += escaped;
  }
  return out;
}

std::string url_decode(std::string_view s) {
  const auto hex = [&](size_t at) { return std::isxdigit(static_cast<unsigned char>(s[at])) != 0; };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && hex(i + 1) && hex(i + 2)) {
      out.push_back(static_cast<char>(std::strtol(std::string(s.substr(i + 1, 2)).c_str(), nullptr, 16)));
      i += 2;
    } else {
      out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
  }
  return out;
}

std::string encode(const Params& params) {
  std::string out;
  for (const auto& [k, v] : params) out += (out.empty() ? "" : "&") + k + "=" + url_encode(v);
  return out;
}

// The pairs of a query string, as an object. A part without "=" is left out.
Value decode_query(std::string_view query) {
  Value out(Object{});
  while (!query.empty()) {
    const size_t amp = std::min(query.find('&'), query.size());
    const std::string_view pair = query.substr(0, amp);
    if (const size_t eq = pair.find('='); eq != std::string_view::npos)
      out.set(url_decode(pair.substr(0, eq)), url_decode(pair.substr(eq + 1)));
    query.remove_prefix(std::min(amp + 1, query.size()));
  }
  return out;
}

// --- The stored session

bool has_scope(const std::string& scopes, const std::string& scope) {
  return (" " + scopes + " ").find(" " + scope + " ") != std::string::npos;
}

// Refresh tokens can be used once, so only one serane may use one at a time. Waits for the lock unless
// cancelled; -1 if it can't be had.
int lock_file(const std::string& path) {
  const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    if ((errno != EINTR && errno != EWOULDBLOCK) || g_cancel.load()) {
      close(fd);
      return -1;
    }
    usleep(20000);
  }
  return fd;
}

// {"host_id", "client_id", "need_consent", "session": {...}}. The host and client ids
// outlive the session, so signing in again doesn't register serane again.
class Store {
 public:
  Store() : dir_(expand_home("~/.serane")) {
    if (dir_[0] != '/') return;
    mkdir(dir_.c_str(), 0700);
    lock_ = lock_file(dir_ + "/chatgpt.lock");
    std::string text;
    if (locked() && current_text(path(), text) && json::try_parse(text, data) && data.is_object()) return;
    data = Value(Object{});
  }
  ~Store() {
    if (locked()) close(lock_);
  }
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  bool locked() const { return lock_ >= 0; }
  std::string path() const { return dir_ + "/chatgpt.json"; }

  bool save(std::string& error) {
    if (!locked()) {
      error = "couldn't lock " + path();
      return false;
    }
    return make_private(error) && write_all(path(), data.dump() + "\n", error);
  }

  Value data;

 private:
  // Private from the start: write_all() keeps the permissions of a file that exists.
  bool make_private(std::string& error) const {
    const int fd = open(path().c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    const bool ok = fd >= 0 && fchmod(fd, 0600) == 0;
    if (!ok) error = "cannot write " + path() + ": " + std::strerror(errno);
    if (fd >= 0) close(fd);
    return ok;
  }

  std::string dir_;
  int lock_ = -1;
};

// --- Talking to the sign-in server

// Posts to one of the sign-in endpoints. False if the request failed or was refused; `code` is then the OAuth
// error, or "" if the server couldn't be reached or had a problem of its own.
bool post(const std::string& path, const Params& params, Value& reply, std::string& code, std::string& error) {
  HttpClient http;
  std::string body;
  const std::string form = encode(params);
  const HttpResult r = http.fetch(issuer() + path, {}, &form, body, g_cancel, kHttpMs);
  code.clear();
  if (r.aborted) {
    error = "interrupted";
  } else if (!r.error.empty()) {
    error = "network error: " + r.error;
  } else if (r.status == 200) {
    if (body.empty() || json::try_parse(body, reply)) return true;
    error = "the sign-in server's reply isn't valid JSON";
  } else {
    Value v;
    if (r.status < 500 && json::try_parse(r.error_body, v))
      code = v["error"].is_string() ? v["error"].as_str() : v["error"]["code"].as_str();
    error = "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
  }
  return false;
}

// Leaves the session untouched unless the reply is complete.
bool take_tokens(const Value& reply, Value& session, std::string& error) {
  if (reply["access_token"].as_str().empty() || reply["refresh_token"].as_str().empty()) {
    error = "the sign-in server didn't send the tokens";
    return false;
  }
  for (const char* k : {"access_token", "refresh_token", "id_token", "token_type", "scope"})
    if (reply[k].is_string()) session.set(k, reply[k]);
  session.set("expires_at", now_s() + static_cast<int64_t>(reply["expires_in"].as_num(3600)));
  return true;
}

bool revoke(const std::string& refresh_token, const std::string& client_id, std::string& error) {
  Value reply;
  std::string code;
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (attempt) sleep(1u << (attempt - 1));
    if (post("/api/accounts/oauth/revoke",
             {{"token", refresh_token}, {"token_type_hint", "refresh_token"}, {"client_id", client_id}}, reply, code, error))
      return true;
    if (!code.empty() || g_cancel.load()) break;
  }
  return false;
}

// --- The browser's way back

// Reads the first line of a request, without waiting long: browsers open connections they don't use.
std::string request_line(int fd) {
  using std::chrono::steady_clock;
  std::string in;
  const auto end = steady_clock::now() + std::chrono::seconds(2);
  while (in.find('\n') == std::string::npos && in.size() < 32768) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - steady_clock::now()).count();
    pollfd p{fd, POLLIN, 0};
    if (left <= 0 || poll(&p, 1, static_cast<int>(left)) <= 0) break;
    char buf[4096];
    const ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n <= 0) break;
    in.append(buf, static_cast<size_t>(n));
  }
  return in.substr(0, in.find_first_of("\r\n"));
}

void respond(int fd, const char* status, const std::string& text) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>serane</title><p>" + text;
  const std::string out = std::string("HTTP/1.1 ") + status +
                          "\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nReferrer-Policy: "
                          "no-referrer\r\nConnection: close\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\n\r\n" + body;
  for (size_t done = 0; done < out.size();) {
    const ssize_t n = send(fd, out.data() + done, out.size() - done, 0);
    if (n <= 0) break;
    done += static_cast<size_t>(n);
  }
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
    if (fd_ >= 0 && !listen_on_loopback()) shut();
  }
  ~CallbackServer() { shut(); }
  CallbackServer(const CallbackServer&) = delete;
  CallbackServer& operator=(const CallbackServer&) = delete;

  bool listening() const { return fd_ >= 0; }
  std::string redirect_uri() const { return "http://127.0.0.1:" + std::to_string(port_) + kCallback; }

  // Waits for the browser to come back with our `state`. Anything else that connects is ignored.
  bool wait(const std::string& state, Value& params, std::string& error) const {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLoginWaitMs);
    while (!g_cancel.load()) {
      if (std::chrono::steady_clock::now() >= end) {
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
    fcntl(fd_, F_SETFD, FD_CLOEXEC);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(fd_, 16) != 0 ||
        getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
      return false;
    port_ = ntohs(addr.sin_port);
    return true;
  }

  // Answers a connection if one arrives shortly. True if it was the browser coming back.
  bool serve_one(const std::string& state, Value& params) const {
    pollfd p{fd_, POLLIN, 0};
    if (poll(&p, 1, 100) <= 0) return false;
    const int fd = accept(fd_, nullptr, nullptr);
    if (fd < 0) return false;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    Value got = callback_params(request_line(fd));
    const bool ours = got["state"].as_str() == state;
    respond(fd, ours ? "200 OK" : "404 Not Found", ours ? "You can close this tab and go back to serane." : "Not found.");
    close(fd);
    if (ours) params = std::move(got);
    return ours;
  }

  void shut() {
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
  }

  int fd_;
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

// Replaces the tokens in `store`, which has `left` seconds on its access token. True if `token` can be used.
bool refresh(Store& store, int64_t left, bool rejected, std::string& token, std::string& error) {
  Value session = store.data["session"];
  Value reply;
  std::string code;
  if (!post("/api/accounts/oauth/token",
            {{"grant_type", "refresh_token"}, {"client_id", store.data["client_id"].as_str()},
             {"refresh_token", session["refresh_token"].as_str()}, {"resource", kResource}},
            reply, code, error)) {
    if (session_is_over(code)) {
      store.data.set("session", Value());
      std::string ignored;
      store.save(ignored);
      error = "your ChatGPT sign-in has ended; run `serane login` to sign in again";
      return false;
    }
    if (left > 0 && !rejected) {  // it still works for now
      error.clear();
      return true;
    }
    error = "couldn't refresh the ChatGPT sign-in: " + error;
    return false;
  }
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

// What outlasts a session: the ids, and whether to ask for consent again.
struct Registration {
  std::string host_id, client_id;
  bool consent = false, first = false;
};

// Makes a host id the first time.
bool load_registration(Registration& out, std::string& why) {
  Store store;
  if (store.data["host_id"].as_str().empty()) {
    store.data.set("host_id", new_host_id());
    if (!store.save(why)) return false;
  }
  out.host_id = store.data["host_id"].as_str();
  out.client_id = store.data["client_id"].as_str();
  out.consent = store.data["need_consent"].as_bool();
  out.first = out.client_id.empty();
  return true;
}

// The secrets of one sign-in.
struct Attempt {
  std::string redirect;
  std::string state = base64url(random_bytes(32)), nonce = base64url(random_bytes(32)),
              verifier = base64url(random_bytes(48));
};

std::string authorize_url(const Registration& reg, const Attempt& attempt) {
  Params params = {{"client_id", reg.first ? kNewClient : reg.client_id}};
  if (reg.first) params.emplace_back("agent_name_hint", "serane");
  params.insert(params.end(), {{"ext_agent_host_id", reg.host_id},
                               {"response_type", "code"},
                               {"redirect_uri", attempt.redirect},
                               {"scope", kScopes},
                               {"resource", kResource},
                               {"state", attempt.state},
                               {"nonce", attempt.nonce},
                               {"code_challenge_method", "S256"},
                               {"code_challenge", base64url(sha256(attempt.verifier))}});
  if (reg.consent) params.emplace_back("prompt", "consent");
  return issuer() + "/api/accounts/authorize?" + encode(params);
}

void open_browser(const std::string& url) {
#ifdef __APPLE__
  const char* opener = "/usr/bin/open";
#else
  const char* opener = "xdg-open";
#endif
  if (test_server().empty()) run_process({opener, url}, "/", 10000, &g_cancel);
}

// Why what the browser brought back can't be used, or "". Takes the client id of a new registration.
std::string check_callback(const Value& back, Registration& reg) {
  if (const std::string& e = back["error"].as_str(); !e.empty())
    return e == "access_denied" ? "it was declined in the browser" : e + " " + back["error_description"].as_str();
  const std::string& issued = back["client_id"].as_str();
  if (reg.first) reg.client_id = issued;
  if (reg.client_id.empty() || reg.client_id == kNewClient) return "the registration wasn't completed";
  if (!issued.empty() && issued != reg.client_id) return "the reply is for a different registration";
  if (back["code"].as_str().empty()) return "the browser came back without a code";
  return "";
}

bool exchange_code(const std::string& code, const Registration& reg, const Attempt& attempt, Value& session,
                   std::string& error) {
  Value reply;
  std::string refusal;
  if (!post("/api/accounts/oauth/token",
            {{"grant_type", "authorization_code"}, {"client_id", reg.client_id}, {"code", code},
             {"code_verifier", attempt.verifier}, {"redirect_uri", attempt.redirect}, {"resource", kResource}},
            reply, refusal, error)) {
    if (refusal == "invalid_client") error += " (to register serane again, delete ~/.serane/chatgpt.json)";
    return false;
  }
  return take_tokens(reply, session, error);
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

// Without permission to use the plan there is no session to keep, but the registration is remembered.
bool keep_session(const Registration& reg, Value session, const Value& claims, bool allowed, std::string& error) {
  // An earlier session isn't revoked: that could end this one too, since they share a registration.
  Store store;
  session.set("issuer", claims["iss"]);
  session.set("subject", claims["sub"]);
  session.set("email", claims["email"]);
  store.data.set("host_id", reg.host_id);
  store.data.set("client_id", reg.client_id);
  store.data.set("need_consent", !allowed);
  store.data.set("session", allowed ? session : Value());
  return store.save(error);
}

std::string welcome(const std::string& email, bool first) {
  std::string out = "Signed in to ChatGPT" + (email.empty() ? "" : " as " + visible(email)) + ".\n";
  if (first) out += "You're using your ChatGPT plan: requests count towards its limits, not an OpenAI API bill.\n";
  return out + "Manage usage: " + kUsage + "\n";
}

}  // namespace

bool chatgpt_token(std::string& token, std::string& error, const std::string& rejected) {
  static std::mutex mu;  // a lock on a file doesn't hold between threads
  std::lock_guard<std::mutex> g(mu);
  Store store;
  if (!store.locked()) {
    error = g_cancel.load() ? "interrupted" : "couldn't lock " + store.path();
    return false;
  }
  const Value& session = store.data["session"];
  if (session["refresh_token"].as_str().empty()) {
    error = "not signed in to ChatGPT; run `serane login`";
    return false;
  }
  token = session["access_token"].as_str();
  const int64_t left = static_cast<int64_t>(session["expires_at"].as_num()) - now_s();
  // Another serane may have replaced the rejected token already.
  if (left > kRefreshEarly && (rejected.empty() || token != rejected)) return true;
  return refresh(store, left, !rejected.empty(), token, error);
}

bool chatgpt_sign_in(const std::function<void(const std::string&)>& show_url, std::string& done, std::string& why) {
  Registration reg;
  if (!load_registration(reg, why)) return false;  // the lock isn't held while the user is in the browser

  const auto fail = [&](const std::string& reason) {
    why = "couldn't sign in: " + reason;
    return false;
  };
  Attempt attempt;
  Value back;
  std::string error;
  {
    const CallbackServer server;
    if (!server.listening()) return fail(std::string("couldn't listen for the browser: ") + std::strerror(errno));
    attempt.redirect = server.redirect_uri();
    const std::string url = authorize_url(reg, attempt);
    show_url(url);
    open_browser(url);
    if (!server.wait(attempt.state, back, error)) return fail(error);
  }
  if (const std::string reason = check_callback(back, reg); !reason.empty()) return fail(reason);

  Value session(Object{}), claims;
  if (!exchange_code(back["code"].as_str(), reg, attempt, session, error)) return fail(error);
  // Fails the sign-in after the tokens were issued, so they are revoked first.
  const auto abandon = [&](const std::string& reason) {
    std::string ignored;
    revoke(session["refresh_token"].as_str(), reg.client_id, ignored);
    return fail(reason);
  };
  if (!verify_id_token(session, reg.client_id, attempt.nonce, claims, error)) return abandon(error);
  const bool allowed = has_scope(session["scope"].as_str(), kPlanScope);
  if (!keep_session(reg, session, claims, allowed, error)) return abandon(error);
  if (!allowed)
    return abandon("you signed in, but didn't let serane use your ChatGPT plan. Run `serane login` to allow it, or use an API key");
  done = welcome(claims["email"].as_str(), reg.first);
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
  if (ok) std::printf("%sTo use it: serane -s chatgpt\n", done.c_str());
  else std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
  return ok ? 0 : g_cancel.load() ? 130 : 1;
}

bool chatgpt_sign_out(std::string& done, std::string& why) {
  std::string error;
  Store store;
  if (!store.locked()) {
    why = "couldn't lock " + store.path();
    return false;
  }
  const std::string token = store.data["session"]["refresh_token"].as_str();
  if (token.empty()) {
    done = "Not signed in to ChatGPT.\n";
    return true;
  }
  const bool revoked = revoke(token, store.data["client_id"].as_str(), error);
  store.data.set("session", Value());
  if (!store.save(why)) {
    why = "couldn't delete the sign-in: " + why;
    return false;
  }
  done = "Signed out of ChatGPT.\n";
  if (!revoked) done += "OpenAI didn't confirm it (" + visible(error) + "). To make sure, disconnect serane in ChatGPT's settings.\n";
  return revoked;
}

int chatgpt_logout() {
  std::string done, why;
  const bool ok = chatgpt_sign_out(done, why);
  std::fputs(done.c_str(), stdout);
  if (!why.empty()) std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
  return ok ? 0 : 1;
}

}  // namespace ax
