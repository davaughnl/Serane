#include "mcp.hpp"

#include <algorithm>
#include <cstdio>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string_view>
#include <sstream>

#include "http.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr const char* kModernVersion = "2026-07-28";
constexpr const char* kLegacyVersion = "2025-11-25";
constexpr int kConnectTimeoutMs = 30000;  // npx-launched servers can be slow to start
constexpr int kProbeTimeoutMs = 3000;
constexpr size_t kMaxImage = 10000000;  // base64 characters, the API's limit
constexpr int kCallTimeoutMs = 10 * 60 * 1000;

std::string read_text(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return "";
  std::ostringstream ss;
  ss << f.rdbuf();
  return std::move(ss).str();
}

std::string ax_dir() {
  const std::string dir = expand_home("~/.pikachu");
  return dir[0] == '~' ? ".pikachu" : dir;
}

// ${VAR} and ${VAR:-default}
std::string expand_vars(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{') {
      size_t end = s.find('}', i + 2);
      if (end != std::string::npos) {
        std::string expr = s.substr(i + 2, end - i - 2), def;
        size_t d = expr.find(":-");
        if (d != std::string::npos) {
          def = expr.substr(d + 2);
          expr = expr.substr(0, d);
        }
        const char* v = std::getenv(expr.c_str());
        out += (v && *v) ? std::string(v) : def;
        i = end + 1;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::string sanitize(const std::string& s) {
  std::string out;
  for (char c : s) out.push_back((std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_');
  return out;
}

std::string short_hash(const std::string& s) {
  uint32_t h = 2166136261u;  // FNV-1a
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  char buf[12];
  std::snprintf(buf, sizeof buf, "%08x", h);
  return buf;
}

Value client_info() {
  return Value(Object{{"name", "pikachu"}, {"version", PIKACHU_VERSION}});
}

// MCP content blocks -> Messages API tool_result content blocks.
// The type of a base64 image, from its first bytes: the API rejects one that doesn't match, whatever
// the server calls it. "" if it isn't an image the API takes.
std::string image_type(const std::string& data) {
  if (data.size() % 4 != 0) return "";
  size_t end = data.size();
  while (end > 0 && data.size() - end < 2 && data[end - 1] == '=') --end;
  for (size_t i = 0; i < end; ++i)
    if (!std::isalnum(static_cast<unsigned char>(data[i])) && data[i] != '+' && data[i] != '/') return "";
  auto starts = [&](std::string_view s, size_t at = 0) { return data.compare(at, s.size(), s) == 0; };
  if (starts("iVBORw0KGgo")) return "image/png";
  if (starts("/9j/")) return "image/jpeg";
  if (starts("R0lGOD")) return "image/gif";
  if (starts("UklGR") && data.size() >= 16 && starts("XRUJQ", 11)) return "image/webp";
  return "";
}

Value convert_content(const Value& result, std::string& plain) {
  Array blocks;
  for (const Value& c : result["content"].items()) {
    const std::string& t = c["type"].as_str();
    std::string text;
    if (t == "text") {
      text = c["text"].as_str();
    } else if (t == "image") {
      const std::string& data = c["data"].as_str();
      const std::string type = data.size() <= kMaxImage ? image_type(data) : "";
      if (type.empty()) {
        text = data.size() > kMaxImage ? "[image omitted: it is too large]"
                                       : "[image omitted: it isn't a valid PNG, JPEG, GIF or WebP]";
        plain += text + "\n";
        blocks.push_back(Value(Object{{"type", "text"}, {"text", text}}));
        continue;
      }
      blocks.push_back(Value(Object{
          {"type", "image"},
          {"source", Value(Object{{"type", "base64"},
                                  {"media_type", type},
                                  {"data", data}})},
      }));
      plain += "[image]\n";
      continue;
    } else if (t == "resource") {
      const Value& r = c["resource"];
      text = "[resource " + r["uri"].as_str() + "]\n" +
             (r.find("text") ? r["text"].as_str() : "(binary " + r["mimeType"].as_str() + " content omitted)");
    } else if (t == "resource_link") {
      text = "[resource link] " + c["uri"].as_str() +
             (c["name"].as_str().empty() ? "" : " (" + c["name"].as_str() + ")");
    } else if (t == "audio") {
      text = "[audio content omitted]";
    } else {
      text = c.dump();
    }
    plain += text + "\n";
    blocks.push_back(Value(Object{{"type", "text"}, {"text", text}}));
  }
  if (blocks.empty()) {
    const Value& sc = result["structuredContent"];
    std::string text = sc.is_null() ? "(no output)" : sc.dump();
    plain += text;
    blocks.push_back(Value(Object{{"type", "text"}, {"text", text}}));
  }
  return Value(std::move(blocks));
}

}  // namespace

std::string mcp_server_id(const std::string& name) {
  std::string id;
  for (char c : sanitize(name))
    if (c != '_' || (!id.empty() && id.back() != '_')) id.push_back(c);
  while (!id.empty() && id.back() == '_') id.pop_back();
  if (id.empty()) return "server-" + short_hash(name);
  return id.size() > 40 ? id.substr(0, 31) + "-" + short_hash(name) : id;
}

// ---------------------------------------------------------------- config

std::vector<McpServerConfig> parse_mcp_config(const std::string& text, const std::string& source,
                                              std::string& error) {
  std::vector<McpServerConfig> out;
  Value v;
  if (!json::try_parse(text, v, &error)) return out;
  const Value* map = v.find("mcpServers");
  if (!map) map = v.find("servers");
  if (!map) map = &v;
  if (!map->is_object()) {
    error = "expected an \"mcpServers\" object";
    return out;
  }
  for (const auto& [name, s] : map->members()) {
    if (!s.is_object() || s["disabled"].as_bool(false)) continue;
    McpServerConfig c;
    c.name = name;
    c.source = source;
    std::string type = s["type"].as_str();
    if (!s["url"].as_str().empty() && (type.empty() || type == "http" || type == "streamable-http" ||
                                        type == "streamableHttp")) {
      c.type = "http";
      c.url = expand_vars(s["url"].as_str());
      for (const auto& [k, hv] : s["headers"].members()) c.headers.emplace_back(k, expand_vars(hv.as_str()));
    } else if (type == "sse") {
      error = "server \"" + name + "\": the deprecated SSE transport is not supported; use streamable HTTP";
      continue;
    } else {
      c.command = expand_vars(s["command"].as_str());
      if (c.command.empty()) {
        error = "server \"" + name + "\" needs a \"command\" or \"url\"";
        continue;
      }
      for (const Value& a : s["args"].items()) c.args.push_back(expand_vars(a.as_str()));
      for (const auto& [k, ev] : s["env"].members()) c.env.emplace_back(k, expand_vars(ev.as_str()));
      c.cwd = expand_home(expand_vars(s["cwd"].as_str()));
    }
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<McpConfigFile> load_mcp_config(const std::string& cwd, std::vector<std::string>& warnings) {
  std::vector<McpConfigFile> files;
  for (auto [path, project] : {std::pair<std::string, bool>{ax_dir() + "/mcp.json", false},
                               std::pair<std::string, bool>{cwd + "/.mcp.json", true}}) {
    std::error_code ec;
    if (!fs::exists(path, ec)) continue;
    std::string err;
    McpConfigFile f{path, project, parse_mcp_config(read_text(path), path, err)};
    if (!err.empty()) warnings.push_back(path + ": " + err);
    files.push_back(std::move(f));
  }
  return files;
}

bool project_trusted(const std::string& cwd) {
  std::istringstream in(read_text(ax_dir() + "/trusted"));
  std::string line;
  while (std::getline(in, line))
    if (line == cwd) return true;
  return false;
}

void trust_project(const std::string& cwd) {
  std::error_code ec;
  fs::create_directories(ax_dir(), ec);
  std::ofstream(ax_dir() + "/trusted", std::ios::app) << cwd << "\n";
}

// ---------------------------------------------------------------- client

struct McpClient::Impl {
  // stdio
  Process proc;
  std::unique_ptr<RpcPeer> peer;
  std::shared_ptr<StderrTail> tail;
  // http
  std::mutex http_mu;
  HttpClient http;
  std::string session_id;  // legacy Mcp-Session-Id
  int64_t next_id = 1;
};

McpClient::McpClient(McpServerConfig cfg, PluginRequests requests) : cfg_(std::move(cfg)), impl_(std::make_unique<Impl>()), requests_(std::move(requests)) {}

McpClient::~McpClient() {
  if (impl_->proc.pid > 0) terminate_process(impl_->proc);
}

std::string McpClient::stderr_tail() const { return impl_->tail ? impl_->tail->text(5, impl_->peer && impl_->peer->closed()) : ""; }

void McpClient::notify(const std::string& method, json::Value params, const std::atomic<bool>* cancel) {
  if (impl_->peer) {
    impl_->peer->notify(method, std::move(params));
    return;
  }
  // HTTP: a notification is a POST that gets 202 with no body.
  std::lock_guard<std::mutex> g(impl_->http_mu);
  Value msg(Object{{"jsonrpc", "2.0"}, {"method", method}});
  if (!params.is_null()) msg.set("params", std::move(params));
  std::vector<std::string> h = {"content-type: application/json",
                                "accept: application/json, text/event-stream",
                                "mcp-protocol-version: " + (version_.empty() ? std::string(kLegacyVersion) : version_)};
  if (!impl_->session_id.empty()) h.push_back("mcp-session-id: " + impl_->session_id);
  for (const auto& [k, v] : cfg_.headers) h.push_back(k + ": " + v);
  static const std::atomic<bool> never{false};
  impl_->http.post_stream(cfg_.url, h, msg.dump(), [](std::string_view) {}, cancel ? *cancel : never, kConnectTimeoutMs);
}

RpcPeer::Reply McpClient::request(const std::string& method, json::Value params, int timeout_ms,
                                  const std::atomic<bool>* cancel) {
  if (modern_) {
    // 2026-07-28: no handshake; every request names its version and capabilities.
    if (!params.is_object()) params = Value(Object{});
    params.set("_meta", Value(Object{
                            {"io.modelcontextprotocol/protocolVersion", kModernVersion},
                            {"io.modelcontextprotocol/clientInfo", client_info()},
                            {"io.modelcontextprotocol/clientCapabilities", Value(Object{})},
                        }));
  }
  if (impl_->peer) {
    RpcPeer::Reply r = impl_->peer->call(method, params, timeout_ms, cancel);
    if (!r.ok && r.data.is_number() && (r.code == -32800 || r.message == "timed out")) {
      impl_->peer->notify("notifications/cancelled",
                          Value(Object{{"requestId", r.data}, {"reason", r.message}}));
    }
    return r;
  }

  // Streamable HTTP
  std::lock_guard<std::mutex> g(impl_->http_mu);
  int64_t id = impl_->next_id++;
  Value msg(Object{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}});
  if (!params.is_null()) msg.set("params", params);
  std::vector<std::string> h = {"content-type: application/json",
                                "accept: application/json, text/event-stream",
                                "mcp-method: " + method};
  std::string ver = modern_ ? kModernVersion : version_;
  if (!ver.empty()) h.push_back("mcp-protocol-version: " + ver);
  if (method == "tools/call" || method == "prompts/get") h.push_back("mcp-name: " + params["name"].as_str());
  if (method == "resources/read") h.push_back("mcp-name: " + params["uri"].as_str());
  if (!impl_->session_id.empty()) h.push_back("mcp-session-id: " + impl_->session_id);
  for (const auto& [k, v] : cfg_.headers) h.push_back(k + ": " + v);

  std::string body;
  RpcPeer::Reply reply;
  bool found = false;
  std::string ctype;
  SseParser sse([&](std::string_view, std::string_view data) {
    Value m;
    if (found || !json::try_parse(data, m)) return;
    if (m["id"].is_number() && static_cast<int64_t>(m["id"].as_num()) == id && !m.find("method")) {
      found = true;
      if (const Value* res = m.find("result")) {
        reply.ok = true;
        reply.result = *res;
      } else {
        reply.code = static_cast<int>(m["error"]["code"].as_num());
        reply.message = m["error"]["message"].as_str();
        reply.data = m["error"]["data"];
      }
    }
  });
  static const std::atomic<bool> never{false};
  bool sniffed = false, is_sse = false;
  HttpResult res = impl_->http.post_stream(
      cfg_.url, h, msg.dump(),
      [&](std::string_view chunk) {
        if (!sniffed) {
          sniffed = true;  // headers are complete once the body starts
          is_sse = chunk.find("event:") == 0 || chunk.find("data:") == 0 || chunk.find(':') == 0;
        }
        if (is_sse) sse.feed(chunk);
        else body.append(chunk);
      },
      cancel ? *cancel : never, timeout_ms);
  ctype = res.header("content-type");
  if (std::string sid = res.header("mcp-session-id"); !sid.empty()) impl_->session_id = sid;
  if (res.aborted) {
    reply.code = -32800;
    reply.message = "cancelled";
    return reply;
  }
  if (!res.error.empty() && !found) {
    reply.message = res.error;
    return reply;
  }
  if (res.status == 401 || res.status == 403) {
    reply.code = static_cast<int>(res.status);
    reply.message = "HTTP " + std::to_string(res.status) +
                    ": the server needs authorization (OAuth is not supported yet; set an "
                    "Authorization header in the server's \"headers\")";
    return reply;
  }
  if (res.status < 200 || res.status >= 300) {
    Value e;
    if (json::try_parse(res.error_body, e) && e["error"].is_object()) {
      reply.code = static_cast<int>(e["error"]["code"].as_num());
      reply.message = e["error"]["message"].as_str();
      reply.data = e["error"]["data"];
    } else {
      reply.code = static_cast<int>(res.status);
      reply.message = "HTTP " + std::to_string(res.status);
    }
    return reply;
  }
  if (!is_sse && ctype.find("text/event-stream") == std::string::npos) {
    Value m;
    if (json::try_parse(body, m)) {
      if (const Value* r = m.find("result")) {
        reply.ok = true;
        reply.result = *r;
      } else if (m["error"].is_object()) {
        reply.code = static_cast<int>(m["error"]["code"].as_num());
        reply.message = m["error"]["message"].as_str();
      }
      return reply;
    }
  } else if (!is_sse) {
    sse.feed(body);
  }
  if (!found && !reply.ok) reply.message = "no response from server";
  return reply;
}

bool McpClient::connect(const std::string& cwd, std::string& error, const std::atomic<bool>* cancel) {
  cwd_ = cwd;
  if (cfg_.type == "stdio") {
    std::vector<std::string> argv{cfg_.command};
    argv.insert(argv.end(), cfg_.args.begin(), cfg_.args.end());
    if (!spawn_process(argv, cfg_.env, cfg_.cwd.empty() ? cwd : cfg_.cwd, impl_->proc, error)) return false;
    impl_->tail = StderrTail::start(impl_->proc.err);
    impl_->peer = std::make_unique<RpcPeer>(impl_->proc.out, impl_->proc.in);
    RpcPeer* peer = impl_->peer.get();
    std::string root = "file://" + cwd;
    // Legacy servers may send requests; answer the cheap ones.
    peer->start([this, peer, root](const Value& msg) {
      const Value* id = msg.find("id");
      if (!id) return;  // notifications (logging, list_changed) are ignored for now
      const std::string& m = msg["method"].as_str();
      if (m == "ping") peer->respond(*id, Value(Object{}));
      else if (m == "roots/list")
        peer->respond(*id, Value(Object{{"roots", Value(Array{Value(Object{{"uri", root}, {"name", "workspace"}})})}}));
      else if (Value result; requests_ && requests_(m, result)) peer->respond(*id, std::move(result));
      else peer->respond_error(*id, -32601, "method not supported by pikachu: " + m);
    });
  }

  // Probe for a 2026-07-28 server; anything else falls back to initialize.
  modern_ = true;
  RpcPeer::Reply probe = request("server/discover", Value(Object{}), kProbeTimeoutMs, cancel);
  modern_ = false;
  bool modern = false;
  if (probe.ok) {
    for (const Value& v : probe.result["supportedVersions"].items())
      if (v.as_str() == kModernVersion) modern = true;
  }
  if (modern) {
    modern_ = true;
    version_ = kModernVersion;
  } else {
    if (impl_->peer && impl_->peer->closed()) {
      error = "server exited during startup";
      if (auto t = stderr_tail(); !t.empty()) error += ": " + t;
      return false;
    }
    RpcPeer::Reply init = request(
        "initialize",
        Value(Object{{"protocolVersion", kLegacyVersion},
                     {"capabilities", Value(Object{{"roots", Value(Object{{"listChanged", false}})}})},
                     {"clientInfo", client_info()}}),
        kConnectTimeoutMs, cancel);
    if (!init.ok) {
      error = "initialize failed: " + (init.message.empty() ? std::string("no response") : init.message);
      if (auto t = stderr_tail(); !t.empty()) error += "\n" + t;
      return false;
    }
    version_ = init.result["protocolVersion"].as_str();
    if (version_.empty()) version_ = kLegacyVersion;
    notify("notifications/initialized", Value(), cancel);
  }
  return list_tools(error, cancel);
}

bool McpClient::list_tools(std::string& error, const std::atomic<bool>* cancel) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);  // for all pages together
  tools_.clear();
  if (cfg_.id.empty()) cfg_.id = mcp_server_id(cfg_.name);
  std::set<std::string> names;
  std::string cursor;
  for (int page = 0; page < 50; ++page) {
    Value params(Object{});
    if (!cursor.empty()) params.set("cursor", cursor);
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) {
      error = "tools/list failed: timed out";
      return false;
    }
    RpcPeer::Reply r = request("tools/list", params, static_cast<int>(left), cancel);
    if (r.code == -32601) break;  // a server without tools, such as one that only answers hooks
    if (!r.ok) {
      error = "tools/list failed: " + r.message;
      return false;
    }
    for (const Value& t : r.result["tools"].items()) {
      McpTool tool;
      tool.server = cfg_.name;
      tool.name = t["name"].as_str();
      if (tool.name.empty()) continue;
      tool.api_name = "mcp__" + cfg_.id + "__" + sanitize(tool.name);
      if (tool.api_name.size() > 64 || names.count(tool.api_name))
        tool.api_name = tool.api_name.substr(0, 55) + "_" + short_hash(tool.name);
      if (!names.insert(tool.api_name).second) continue;
      tool.description = clip_text(t["description"].as_str(), 2000);
      tool.input_schema = t["inputSchema"].is_object() ? t["inputSchema"] : Value(Object{{"type", "object"}});
      if (!tool.input_schema.find("type")) tool.input_schema.set("type", "object");
      tool.read_only = t["annotations"]["readOnlyHint"].as_bool(false);
      tools_.push_back(std::move(tool));
    }
    cursor = r.result["nextCursor"].as_str();
    if (cursor.empty()) break;
  }
  return true;
}

ToolResult McpClient::call(const std::string& tool, const json::Value& args, const std::atomic<bool>& cancel,
                           json::Value* raw) {
  RpcPeer::Reply r = request("tools/call", Value(Object{{"name", tool}, {"arguments", args}}), kCallTimeoutMs, &cancel);
  if (!r.ok) {
    if (r.code == -32800) return {"MCP call interrupted by user", true, Value()};
    return {"MCP error" + (r.code ? " " + std::to_string(r.code) : std::string()) + ": " + r.message, true, Value()};
  }
  if (r.result["resultType"].as_str() == "input_required")
    return {"The MCP server asked for user input, which pikachu does not support yet.", true, Value()};
  if (raw) *raw = r.result;
  std::string plain;
  Value content = convert_content(r.result, plain);
  return {plain, r.result["isError"].as_bool(false), std::move(content)};
}

// ---------------------------------------------------------------- manager

McpManager::~McpManager() {
  stop_ = true;
  for (auto& t : threads_)
    if (t.joinable()) t.join();
}

void McpManager::start(std::vector<McpServerConfig> servers, const std::string& cwd) {
  // Decided before any connect, so which one connects first doesn't change what a name means.
  std::set<std::string> seen, ids;
  for (auto& cfg : servers) {
    if (!seen.insert(cfg.name).second) continue;
    cfg.id = mcp_server_id(cfg.name);
    if (ids.count(cfg.id)) cfg.id = cfg.id.substr(0, 31) + "-" + short_hash(cfg.name);
    if (!ids.insert(cfg.id).second) continue;
    auto e = std::make_unique<Entry>();
    PluginRequests requests;
    if (cfg.plugin)
      requests = [this](const std::string& method, Value& result) {
        std::lock_guard<std::mutex> g(requests_mu_);
        return requests_ && requests_(method, result);
      };
    e->client = std::make_unique<McpClient>(std::move(cfg), std::move(requests));
    Entry* raw = e.get();
    servers_.push_back(std::move(e));
    threads_.emplace_back([this, raw, cwd] {
      block_sigint();
      raw->ok = raw->client->connect(cwd, raw->error, &stop_);
      raw->done = true;
    });
  }
}

bool McpManager::wait_ready(const std::atomic<bool>* cancel) {
  if (ready_) return true;
  for (auto& e : servers_)
    while (!e->done) {
      if (cancel && cancel->load()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  for (auto& t : threads_)
    if (t.joinable()) t.join();
  threads_.clear();
  ready_ = true;
  return true;
}

void McpManager::join_finished() {
  for (size_t i = 0; i < threads_.size(); ++i)
    if (servers_[i]->done && threads_[i].joinable()) threads_[i].join();
}

bool McpManager::wait(const std::function<bool()>& stop, const std::string& server) {
  for (const auto& e : servers_) {
    const McpServerConfig& c = e->client->config();
    if (!server.empty() && server != c.id && server != c.name) continue;
    while (!e->done) {
      if (stop()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  return true;
}

size_t McpManager::finished() {
  join_finished();
  return static_cast<size_t>(std::count_if(servers_.begin(), servers_.end(), [](const auto& e) { return e->done.load(); }));
}

std::vector<McpServerView> McpManager::view() const {
  std::vector<McpServerView> out;
  for (const auto& e : servers_) {
    McpServerView v;
    v.id = e->client->config().id;
    v.name = e->client->config().name;
    if (e->done) v.state = e->ok ? McpServerView::Ready : McpServerView::Failed;
    if (v.state == McpServerView::Ready) v.tools = &e->client->tools();
    out.push_back(std::move(v));
  }
  return out;
}

std::vector<std::string> McpManager::failures() const {
  std::vector<std::string> out;
  for (auto& e : servers_)
    if (e->done && !e->ok) out.push_back(e->client->config().name + ": " + e->error);
  return out;
}

json::Array McpManager::tool_definitions() {
  wait_ready();
  Array defs;
  std::set<std::string> names;
  for (auto& e : servers_) {
    if (!e->ok) continue;
    for (const McpTool& t : e->client->tools()) {
      if (!names.insert(t.api_name).second) continue;
      defs.push_back(Value(Object{
          {"name", t.api_name},
          {"description", t.description.empty() ? "MCP tool " + t.name + " from " + t.server : t.description},
          {"eager_input_streaming", true},
          {"input_schema", t.input_schema},
      }));
    }
  }
  return defs;
}

const McpTool* McpManager::find(const std::string& api_name) const {
  for (auto& e : servers_) {
    if (!e->ok) continue;
    for (const McpTool& t : e->client->tools())
      if (t.api_name == api_name) return &t;
  }
  return nullptr;
}

bool McpManager::has_tool(const std::string& api_name) const { return find(api_name) != nullptr; }

ToolResult McpManager::call(const std::string& api_name, const json::Value& input, const std::atomic<bool>& cancel,
                            json::Value* raw) {
  for (auto& e : servers_) {
    if (!e->ok) continue;
    for (const McpTool& t : e->client->tools())
      if (t.api_name == api_name) return e->client->call(t.name, input, cancel, raw);
  }
  return {"unknown MCP tool: " + api_name, true, Value()};
}

void McpManager::serve_plugins(PluginRequests requests) {
  std::lock_guard<std::mutex> g(requests_mu_);
  requests_ = std::move(requests);
}

RpcPeer::Reply McpManager::ask(const std::string& server, const std::string& source, const std::string& method,
                               json::Value params, int timeout_ms, const std::atomic<bool>* cancel) {
  RpcPeer::Reply r;
  for (const auto& e : servers_) {
    const McpServerConfig& c = e->client->config();
    if (c.name != server || c.source != source) continue;
    while (!e->done) {
      if (cancel && cancel->load()) return r.message = "cancelled", r;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (e->ok) return e->client->request(method, std::move(params), timeout_ms, cancel);
    r.message = "its server didn't start: " + e->error;
    return r;
  }
  r.message = "its server isn't running; another MCP server may be named " + server;
  return r;
}

std::vector<std::string> McpManager::status_lines() const {
  std::vector<std::string> out;
  for (auto& e : servers_) {
    const auto& c = *e->client;
    if (e->ok) {
      out.push_back(c.config().name + ": " + std::to_string(c.tools().size()) + " tools (" + c.config().type +
                    ", MCP " + c.protocol() + ")");
    } else if (!e->done) {
      out.push_back(c.config().name + ": connecting…");
    } else {
      out.push_back(c.config().name + ": failed — " + e->error);
    }
  }
  return out;
}

}  // namespace ax
