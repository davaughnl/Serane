#include "chatgpt.hpp"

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
#include <cstring>
#include <ctime>
#include <mutex>
#include <random>
#include <vector>

#include "agent.hpp"
#include "http.hpp"
#include "rpc.hpp"
#include "tools.hpp"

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

// Tests use a local server in place of OpenAI's. Nothing but this machine is accepted.
std::string test_server() {
  const char* url = std::getenv("GX_TEST_CHATGPT");
  return url && std::strncmp(url, "http://127.0.0.1:", 17) == 0 ? url : "";
}

std::string issuer() {
  const std::string test = test_server();
  return test.empty() ? "https://auth.openai.com" : test;
}

int64_t now_s() { return static_cast<int64_t>(std::time(nullptr)); }

std::string random_bytes(size_t n) {
  std::random_device rnd;
  std::string out;
  for (size_t i = 0; i < n; ++i) out.push_back(static_cast<char>(rnd() & 0xFF));
  return out;
}

std::string new_host_id() {
  std::string b = random_bytes(16);
  b[6] = static_cast<char>((b[6] & 0x0F) | 0x40);  // UUID version 4
  b[8] = static_cast<char>((b[8] & 0x3F) | 0x80);
  std::string out = "urn:uuid:";
  char hex[3];
  for (size_t i = 0; i < b.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += "-";
    std::snprintf(hex, sizeof hex, "%02x", static_cast<unsigned char>(b[i]));
    out += hex;
  }
  return out;
}

std::string url_encode(const std::string& s) {
  std::string out;
  char hex[4];
  for (unsigned char c : s) {
    if (std::isalnum(c) || std::strchr("-_.~", c)) {
      out.push_back(static_cast<char>(c));
    } else {
      std::snprintf(hex, sizeof hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

std::string url_decode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      out.push_back(static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16)));
      i += 2;
    } else {
      out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
  }
  return out;
}

using Params = std::vector<std::pair<std::string, std::string>>;

std::string encode(const Params& params) {
  std::string out;
  for (const auto& [k, v] : params) out += (out.empty() ? "" : "&") + k + "=" + url_encode(v);
  return out;
}

bool has_scope(const std::string& scopes, const std::string& scope) {
  return (" " + scopes + " ").find(" " + scope + " ") != std::string::npos;
}

// ------------------------------------------------------------ storage

// {"host_id", "client_id", "need_consent", "session": {...}}. The host and client ids
// outlive the session, so signing in again doesn't register ax again.
class Store {
 public:
  Store() : dir_(expand_home("~/.gx-cli")) {
    if (dir_[0] != '/') return;
    mkdir(dir_.c_str(), 0700);
    // Refresh tokens can be used once, so only one ax may use one at a time.
    lock_ = open((dir_ + "/chatgpt.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    while (lock_ >= 0 && flock(lock_, LOCK_EX | LOCK_NB) != 0) {
      if ((errno != EINTR && errno != EWOULDBLOCK) || g_cancel.load()) {
        close(lock_);
        lock_ = -1;
        break;
      }
      usleep(20000);
    }
    std::string text;
    if (lock_ >= 0 && current_text(path(), text) && json::try_parse(text, data) && data.is_object()) return;
    data = Value(Object{});
  }
  ~Store() {
    if (lock_ >= 0) close(lock_);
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
    // Private from the start: write_all() keeps the permissions of a file that exists.
    const int fd = open(path().c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 || fchmod(fd, 0600) != 0) {
      error = "cannot write " + path() + ": " + std::strerror(errno);
      if (fd >= 0) close(fd);
      return false;
    }
    close(fd);
    return write_all(path(), data.dump() + "\n", error);
  }

  Value data;

 private:
  std::string dir_;
  int lock_ = -1;
};

// ---------------------------------------------------------- requests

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

// Puts a token reply in the session, all at once. False if it isn't complete.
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
    if (!code.empty() || g_cancel.load()) return false;
  }
  return false;
}

// ---------------------------------------------------------- callback

int listen_local(int& port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof addr;
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(fd, 16) != 0 ||
      getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    close(fd);
    return -1;
  }
  port = ntohs(addr.sin_port);
  return fd;
}

// Reads the first line of a request, without waiting long: browsers open connections they don't use.
std::string request_line(int fd) {
  std::string in;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (in.find('\n') == std::string::npos && in.size() < 32768) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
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
  const std::string body = "<!doctype html><meta charset=utf-8><title>gx</title><p>" + text;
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

// Waits for the browser to come back with our `state`. Anything else that connects is ignored.
bool wait_for_callback(int server, const std::string& state, Value& params, std::string& error) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLoginWaitMs);
  while (!g_cancel.load()) {
    if (std::chrono::steady_clock::now() >= end) {
      error = "timed out waiting for the browser";
      return false;
    }
    pollfd p{server, POLLIN, 0};
    if (poll(&p, 1, 100) <= 0) continue;
    const int fd = accept(server, nullptr, nullptr);
    if (fd < 0) continue;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    const std::string line = request_line(fd);
    const std::string start = std::string("GET ") + kCallback + "?";
    Value got(Object{});
    if (line.rfind(start, 0) == 0) {
      const std::string query = line.substr(start.size(), line.rfind(" HTTP/") - start.size());
      for (size_t pos = 0; pos < query.size();) {
        const size_t amp = std::min(query.find('&', pos), query.size()), eq = query.find('=', pos);
        if (eq < amp) got.set(url_decode(query.substr(pos, eq - pos)), url_decode(query.substr(eq + 1, amp - eq - 1)));
        pos = amp + 1;
      }
    }
    const bool ours = got["state"].as_str() == state;
    if (ours) respond(fd, "200 OK", "You can close this tab and go back to gx.");
    else respond(fd, "404 Not Found", "Not found.");
    close(fd);
    if (ours) {
      params = std::move(got);
      return true;
    }
  }
  error = "interrupted";
  return false;
}

// -------------------------------------------------------------- RS256

using Big = std::vector<uint32_t>;  // little-endian, always the same length as the modulus

Big to_big(const std::string& bytes, size_t words) {
  Big out(words, 0);
  for (size_t i = 0; i < bytes.size() && i / 4 < words; ++i)
    out[i / 4] |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[bytes.size() - 1 - i])) << (8 * (i % 4));
  return out;
}

bool less(const Big& a, const Big& b) {
  for (size_t i = a.size(); i-- > 0;)
    if (a[i] != b[i]) return a[i] < b[i];
  return false;
}

// a = a + b mod n, for a and b below n.
void add_mod(Big& a, const Big& b, const Big& n) {
  uint64_t carry = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    carry += static_cast<uint64_t>(a[i]) + b[i];
    a[i] = static_cast<uint32_t>(carry);
    carry >>= 32;
  }
  if (!carry && less(a, n)) return;
  uint64_t borrow = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const uint64_t d = static_cast<uint64_t>(a[i]) - n[i] - borrow;
    a[i] = static_cast<uint32_t>(d);
    borrow = d >> 63;
  }
}

Big mul_mod(const Big& a, const Big& b, const Big& n) {
  Big out(n.size(), 0);
  for (size_t i = n.size() * 32; i-- > 0;) {
    add_mod(out, Big(out), n);
    if (b[i / 32] >> (i % 32) & 1) add_mod(out, a, n);
  }
  return out;
}

// Only public values are involved, so this doesn't need to run in constant time.
bool rsa_sha256_ok(std::string n_bytes, const std::string& e_bytes, const std::string& sig, const std::string& signed_text) {
  while (!n_bytes.empty() && n_bytes[0] == 0) n_bytes.erase(0, 1);
  const size_t len = n_bytes.size();
  if (len < 256 || len > 1024 || sig.size() != len || e_bytes.empty() || e_bytes.size() > 4) return false;
  if (!(static_cast<unsigned char>(n_bytes.back()) & 1)) return false;
  const size_t words = (len + 3) / 4;
  const Big n = to_big(n_bytes, words), s = to_big(sig, words);
  uint32_t e = 0;
  for (unsigned char c : e_bytes) e = e << 8 | c;
  if (e < 3 || !(e & 1) || !less(s, n)) return false;
  Big m = s;
  int bit = 31;
  while (!(e >> bit & 1)) --bit;
  while (bit-- > 0) {
    m = mul_mod(m, m, n);
    if (e >> bit & 1) m = mul_mod(m, s, n);
  }
  std::string got(len, '\0');
  for (size_t i = 0; i < len; ++i) got[len - 1 - i] = static_cast<char>(m[i / 4] >> (8 * (i % 4)) & 0xFF);

  // PKCS #1 v1.5: the whole block has to match, padding included.
  const std::string info("\x30\x31\x30\x0d\x06\x09\x60\x86\x48\x01\x65\x03\x04\x02\x01\x05\x00\x04\x20", 19);
  const std::string tail = std::string(1, '\0') + info + sha256(signed_text);
  const std::string want = std::string("\x00\x01", 2) + std::string(len - 2 - tail.size(), '\xff') + tail;
  return got == want;
}

}  // namespace

std::string sha256(std::string_view data) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
      0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
      0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
      0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::string m(data);
  m.push_back('\x80');
  while (m.size() % 64 != 56) m.push_back('\0');
  const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
  for (int i = 7; i >= 0; --i) m.push_back(static_cast<char>(bits >> (8 * i) & 0xFF));
  auto rot = [](uint32_t x, int n) { return x >> n | x << (32 - n); };
  for (size_t at = 0; at < m.size(); at += 64) {
    uint32_t w[64];
    for (size_t i = 0; i < 16; ++i) {
      w[i] = 0;
      for (size_t j = 0; j < 4; ++j) w[i] = w[i] << 8 | static_cast<unsigned char>(m[at + i * 4 + j]);
    }
    for (size_t i = 16; i < 64; ++i)
      w[i] = w[i - 16] + (rot(w[i - 15], 7) ^ rot(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
             (rot(w[i - 2], 17) ^ rot(w[i - 2], 19) ^ w[i - 2] >> 10);
    uint32_t v[8];
    std::memcpy(v, h, sizeof v);
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t t1 = v[7] + (rot(v[4], 6) ^ rot(v[4], 11) ^ rot(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
      const uint32_t t2 = (rot(v[0], 2) ^ rot(v[0], 13) ^ rot(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
      std::memmove(v + 1, v, 7 * sizeof v[0]);
      v[4] += t1;
      v[0] = t1 + t2;
    }
    for (size_t i = 0; i < 8; ++i) h[i] += v[i];
  }
  std::string out;
  for (uint32_t x : h)
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>(x >> (8 * i) & 0xFF));
  return out;
}

static const char kBase64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64url(std::string_view data) {
  std::string out;
  uint32_t buf = 0;
  int bits = 0;
  for (unsigned char c : data) {
    buf = (buf << 8 | c) & 0xFFFF;
    for (bits += 8; bits >= 6; bits -= 6) out.push_back(kBase64Url[buf >> (bits - 6) & 63]);
  }
  if (bits) out.push_back(kBase64Url[buf << (6 - bits) & 63]);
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
  const size_t a = token.find('.'), b = a == std::string::npos ? a : token.find('.', a + 1);
  std::string head, payload, sig;
  Value header;
  if (b == std::string::npos || !base64url_decode(token.substr(0, a), head) ||
      !base64url_decode(token.substr(a + 1, b - a - 1), payload) || !base64url_decode(token.substr(b + 1), sig) ||
      !json::try_parse(head, header) || !json::try_parse(payload, claims)) {
    error = "the ID token can't be read";
    return false;
  }
  bool ok = false;
  for (const Value& key : jwks["keys"].items()) {
    std::string n, e;
    if (header["alg"].as_str() != "RS256" || key["kty"].as_str() != "RSA" || key["kid"].as_str() != header["kid"].as_str() ||
        (key["use"].is_string() && key["use"].as_str() != "sig") || !base64url_decode(key["n"].as_str(), n) ||
        !base64url_decode(key["e"].as_str(), e))
      continue;
    ok = ok || rsa_sha256_ok(n, e, sig, token.substr(0, b));
  }
  if (!ok) {
    error = "the ID token's signature isn't valid";
    return false;
  }
  bool for_us = claims["aud"].as_str() == client_id;
  for (const Value& aud : claims["aud"].items()) for_us = for_us || aud.as_str() == client_id;
  if (claims["iss"].as_str() != iss || client_id.empty() || !for_us || claims["sub"].as_str().empty() ||
      nonce.empty() || claims["nonce"].as_str() != nonce || claims["exp"].as_num() <= static_cast<double>(now - 60)) {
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
  return current_text(expand_home("~/.gx-cli/chatgpt.json"), text) && json::try_parse(text, v) &&
         !v["session"]["refresh_token"].as_str().empty();
}

bool chatgpt_token(std::string& token, std::string& error, const std::string& rejected) {
  static std::mutex mu;  // a lock on a file doesn't hold between threads
  std::lock_guard<std::mutex> g(mu);
  Store store;
  if (!store.locked()) {
    error = g_cancel.load() ? "interrupted" : "couldn't lock " + store.path();
    return false;
  }
  Value session = store.data["session"];
  if (session["refresh_token"].as_str().empty()) {
    error = "not signed in to ChatGPT; run `gx login`";
    return false;
  }
  token = session["access_token"].as_str();
  const int64_t left = static_cast<int64_t>(session["expires_at"].as_num()) - now_s();
  // Another ax may have replaced the rejected token already.
  if (left > kRefreshEarly && (rejected.empty() || token != rejected)) return true;

  Value reply;
  std::string code;
  if (!post("/api/accounts/oauth/token",
            {{"grant_type", "refresh_token"}, {"client_id", store.data["client_id"].as_str()},
             {"refresh_token", session["refresh_token"].as_str()}, {"resource", kResource}},
            reply, code, error)) {
    for (const char* dead : {"invalid_grant", "invalid_refresh_token", "token_expired", "refresh_token_expired",
                             "refresh_token_invalidated", "refresh_token_reused"})
      if (code == dead) {
        store.data.set("session", Value());
        std::string ignored;
        store.save(ignored);
        error = "your ChatGPT sign-in has ended; run `gx login` to sign in again";
        return false;
      }
    if (left > 0 && rejected.empty()) {  // it still works for now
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
    error = "couldn't save the ChatGPT sign-in (" + error + "); you may need to run `gx login` again";
    return false;
  }
  token = session["access_token"].as_str();
  if (!has_scope(session["scope"].as_str(), kPlanScope)) {
    error = "gx is no longer allowed to use your ChatGPT plan; run `gx login` to allow it again";
    return false;
  }
  return true;
}

int chatgpt_login() {
  std::string error, host_id, client_id;
  bool consent = false, first = false;
  {
    Store store;
    if (store.data["host_id"].as_str().empty()) {
      store.data.set("host_id", new_host_id());
      if (!store.save(error)) {
        std::fprintf(stderr, "gx: %s\n", error.c_str());
        return 1;
      }
    }
    host_id = store.data["host_id"].as_str();
    client_id = store.data["client_id"].as_str();
    consent = store.data["need_consent"].as_bool();
    first = client_id.empty();
  }  // don't hold the lock while the user is in the browser

  auto fail = [&](const std::string& why) {
    std::fprintf(stderr, "gx: couldn't sign in: %s\n", visible(why).c_str());
    return g_cancel.load() ? 130 : 1;
  };
  int port = 0;
  const int server = listen_local(port);
  if (server < 0) return fail(std::string("couldn't listen for the browser: ") + std::strerror(errno));
  const std::string redirect = "http://127.0.0.1:" + std::to_string(port) + kCallback;
  const std::string state = base64url(random_bytes(32)), nonce = base64url(random_bytes(32)),
                    verifier = base64url(random_bytes(48));
  Params params = {{"client_id", first ? kNewClient : client_id}};
  if (first) params.emplace_back("agent_name_hint", "gx");
  params.insert(params.end(), {{"ext_agent_host_id", host_id},
                               {"response_type", "code"},
                               {"redirect_uri", redirect},
                               {"scope", kScopes},
                               {"resource", kResource},
                               {"state", state},
                               {"nonce", nonce},
                               {"code_challenge_method", "S256"},
                               {"code_challenge", base64url(sha256(verifier))}});
  if (consent) params.emplace_back("prompt", "consent");
  const std::string url = issuer() + "/api/accounts/authorize?" + encode(params);
  std::printf("Continue with ChatGPT in your browser. If it doesn't open, go to:\n%s\n", url.c_str());
  std::fflush(stdout);
#ifdef __APPLE__
  const char* opener = "/usr/bin/open";
#else
  const char* opener = "xdg-open";
#endif
  if (test_server().empty()) run_process({opener, url}, "/", 10000, &g_cancel);

  Value back, reply, jwks, claims;
  const bool came_back = wait_for_callback(server, state, back, error);
  close(server);
  if (!came_back) return fail(error);
  if (const std::string& e = back["error"].as_str(); !e.empty())
    return fail(e == "access_denied" ? "it was declined in the browser" : e + " " + back["error_description"].as_str());
  const std::string& issued = back["client_id"].as_str();
  if (first) client_id = issued;
  if (client_id.empty() || client_id == kNewClient) return fail("the registration wasn't completed");
  if (!issued.empty() && issued != client_id) return fail("the reply is for a different registration");
  if (back["code"].as_str().empty()) return fail("the browser came back without a code");

  std::string code;
  if (!post("/api/accounts/oauth/token",
            {{"grant_type", "authorization_code"}, {"client_id", client_id}, {"code", back["code"].as_str()},
             {"code_verifier", verifier}, {"redirect_uri", redirect}, {"resource", kResource}},
            reply, code, error)) {
    if (code == "invalid_client") error += " (to register gx again, delete ~/.gx-cli/chatgpt.json)";
    return fail(error);
  }
  Value session(Object{});
  if (!take_tokens(reply, session, error)) return fail(error);
  HttpClient http;
  std::string keys;
  const HttpResult r = http.fetch(issuer() + "/.well-known/jwks.json", {}, nullptr, keys, g_cancel, kHttpMs);
  if (r.status != 200 || !r.error.empty() || !json::try_parse(keys, jwks)) {
    error = "couldn't get OpenAI's public keys";
  } else if (check_id_token(session["id_token"].as_str(), jwks, issuer(), client_id, nonce, now_s(), claims, error)) {
    error.clear();
  }
  if (!error.empty()) {
    std::string ignored;
    revoke(session["refresh_token"].as_str(), client_id, ignored);
    return fail(error);
  }

  const bool allowed = has_scope(session["scope"].as_str(), kPlanScope);
  {
    // An earlier session isn't revoked: that could end this one too, since they share a registration.
    Store store;
    session.set("issuer", claims["iss"]);
    session.set("subject", claims["sub"]);
    session.set("email", claims["email"]);
    store.data.set("host_id", host_id);
    store.data.set("client_id", client_id);
    store.data.set("need_consent", !allowed);
    store.data.set("session", allowed ? session : Value());
    if (!store.save(error)) {
      std::string ignored;
      revoke(session["refresh_token"].as_str(), client_id, ignored);
      return fail(error);
    }
  }
  std::string ignored;
  if (!allowed) {
    revoke(session["refresh_token"].as_str(), client_id, ignored);
    return fail("you signed in, but didn't let gx use your ChatGPT plan. Run `gx login` to allow it, or use an API key");
  }
  const std::string& email = claims["email"].as_str();
  std::printf("Signed in to ChatGPT%s.\n", email.empty() ? "" : (" as " + visible(email)).c_str());
  if (first) std::puts("You're using your ChatGPT plan: requests count towards its limits, not an OpenAI API bill.");
  std::printf("Manage usage: %s\nTo use it: gx -p chatgpt\n", kUsage);
  return 0;
}

int chatgpt_logout() {
  std::string error;
  Store store;
  if (!store.locked()) {
    std::fprintf(stderr, "gx: couldn't lock %s\n", store.path().c_str());
    return 1;
  }
  const std::string token = store.data["session"]["refresh_token"].as_str();
  if (token.empty()) {
    std::puts("Not signed in to ChatGPT.");
    return 0;
  }
  const bool revoked = revoke(token, store.data["client_id"].as_str(), error);
  std::string why;
  store.data.set("session", Value());
  if (!store.save(why)) {
    std::fprintf(stderr, "gx: couldn't delete the sign-in: %s\n", why.c_str());
    return 1;
  }
  std::puts("Signed out of ChatGPT.");
  if (!revoked)
    std::printf("OpenAI didn't confirm it (%s). To make sure, disconnect gx in ChatGPT's settings.\n", visible(error).c_str());
  return revoked ? 0 : 1;
}

}  // namespace ax
