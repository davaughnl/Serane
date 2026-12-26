#include "mcp.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>

#include "file_io.hpp"
#include "http.hpp"

namespace fs = std::filesystem;

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr const char* kModernVersion = "2026-07-28";
constexpr const char* kLegacyVersion = "2025-11-25";
constexpr int kConnectTimeoutMs = 30000;  // npx-launched servers can be slow to start
constexpr int kProbeTimeoutMs = 3000;
constexpr int kCallTimeoutMs = 10 * 60 * 1000;
constexpr size_t kMaxImage = 10000000;  // base64 characters, the API's limit
constexpr int kCancelled = -32800, kMethodNotFound = -32601;
const std::atomic<bool> kNever{false};

std::string serane_dir() {
  const std::string dir = expand_home("~/.serane");
  return dir[0] == '~' ? ".serane" : dir;
}

// ${VAR} and ${VAR:-default}
std::string expand_vars(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    const size_t end = s.compare(i, 2, "${") == 0 ? s.find('}', i + 2) : std::string::npos;
    if (end == std::string::npos) {
      out.push_back(s[i++]);
      continue;
    }
    std::string name = s.substr(i + 2, end - i - 2), fallback;
    if (const size_t at = name.find(":-"); at != std::string::npos) {
      fallback = name.substr(at + 2);
      name.resize(at);
    }
    const char* value = std::getenv(name.c_str());
    out += value && *value ? std::string(value) : fallback;
    i = end + 1;
  }
  return out;
}

std::string sanitize(const std::string& s) {
  std::string out = s;
  for (char& c : out)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') c = '_';
  return out;
}

std::string short_hash(const std::string& s) {
  uint32_t h = 2166136261u;  // FNV-1a
  for (const unsigned char c : s) h = (h ^ c) * 16777619u;
  char buf[12];
  std::snprintf(buf, sizeof buf, "%08x", h);
  return buf;
}

Value client_info() { return Value(Object{{"name", "serane"}, {"version", SERANE_VERSION}}); }

// The type of a base64 image from its first bytes: the API rejects one that doesn't match, whatever the
// server calls it. "" if it isn't an image the API takes.
std::string image_type(const std::string& data) {
  if (data.size() % 4 != 0) return "";
  size_t end = data.size();
  while (end > 0 && data.size() - end < 2 && data[end - 1] == '=') --end;
  for (size_t i = 0; i < end; ++i)
    if (!std::isalnum(static_cast<unsigned char>(data[i])) && data[i] != '+' && data[i] != '/') return "";
  const auto starts = [&](std::string_view s, size_t at = 0) { return data.compare(at, s.size(), s) == 0; };
  if (starts("iVBORw0KGgo")) return "image/png";
  if (starts("/9j/")) return "image/jpeg";
  if (starts("R0lGOD")) return "image/gif";
  if (starts("UklGR") && data.size() >= 16 && starts("XRUJQ", 11)) return "image/webp";
  return "";
}

// One MCP content block as text.
std::string block_text(const Value& block) {
  const std::string& type = block["type"].as_str();
  if (type == "text") return block["text"].as_str();
  if (type == "resource") {
    const Value& r = block["resource"];
    return "[resource " + r["uri"].as_str() + "]\n" +
           (r.find("text") ? r["text"].as_str() : "(binary " + r["mimeType"].as_str() + " content omitted)");
  }
  if (type == "resource_link") {
    const std::string& name = block["name"].as_str();
    return "[resource link] " + block["uri"].as_str() + (name.empty() ? "" : " (" + name + ")");
  }
  return type == "audio" ? "[audio content omitted]" : block.dump();
}

// MCP content blocks -> Messages API tool_result content blocks. `plain` gets the same as text.
Value convert_content(const Value& result, std::string& plain) {
  Array blocks;
  const auto add_text = [&](const std::string& text) { blocks.push_back(Value(Object{{"type", "text"}, {"text", text}})); };
  for (const Value& block : result["content"].items()) {
    std::string text;
    if (block["type"].as_str() == "image") {
      const std::string& data = block["data"].as_str();
      const bool large = data.size() > kMaxImage;
      const std::string type = large ? "" : image_type(data);
      if (!type.empty()) {
        blocks.push_back(Value(Object{
            {"type", "image"}, {"source", Value(Object{{"type", "base64"}, {"media_type", type}, {"data", data}})}}));
        plain += "[image]\n";
        continue;
      }
      text = large ? "[image omitted: it is too large]" : "[image omitted: it isn't a valid PNG, JPEG, GIF or WebP]";
    } else {
      text = block_text(block);
    }
    plain += text + "\n";
    add_text(text);
  }
  if (blocks.empty()) {
    const Value& structured = result["structuredContent"];
    const std::string text = structured.is_null() ? "(no output)" : structured.dump();
    plain += text;
    add_text(text);
  }
  return Value(std::move(blocks));
}

// The result or error of a JSON-RPC response.
void read_response(const Value& message, RpcPeer::Reply& reply) {
  if (const Value* result = message.find("result")) {
    reply.ok = true;
    reply.result = *result;
    return;
  }
  reply.code = static_cast<int>(message["error"]["code"].as_num());
  reply.message = message["error"]["message"].as_str();
  reply.data = message["error"]["data"];
}

// What an HTTP status that isn't a success means.
void read_failure(const HttpResult& res, RpcPeer::Reply& reply) {
  reply.code = static_cast<int>(res.status);
  reply.message = "HTTP " + std::to_string(res.status);
  if (res.status == 401 || res.status == 403) {
    reply.message +=
        ": the server needs authorization (OAuth is not supported yet; set an Authorization header in the server's "
        "\"headers\")";
  } else if (Value body; json::try_parse(res.error_body, body) && body["error"].is_object()) {
    read_response(body, reply);
  }
}

// One entry of the servers object. False if it is wrong, with `error` set.
bool parse_server(const Value& entry, McpServerConfig& c, std::string& error) {
  const std::string& type = entry["type"].as_str();
  const std::string& url = entry["url"].as_str();
  if (!url.empty() && (type.empty() || type == "http" || type == "streamable-http" || type == "streamableHttp")) {
    c.type = "http";
    c.url = expand_vars(url);
    for (const auto& [k, v] : entry["headers"].members()) c.headers.emplace_back(k, expand_vars(v.as_str()));
    return true;
  }
  if (type == "sse") {
    error = "server \"" + c.name + "\": the deprecated SSE transport is not supported; use streamable HTTP";
    return false;
  }
  c.command = expand_vars(entry["command"].as_str());
  if (c.command.empty()) {
    error = "server \"" + c.name + "\" needs a \"command\" or \"url\"";
    return false;
  }
  for (const Value& a : entry["args"].items()) c.args.push_back(expand_vars(a.as_str()));
  for (const auto& [k, v] : entry["env"].members()) c.env.emplace_back(k, expand_vars(v.as_str()));
  c.cwd = expand_home(expand_vars(entry["cwd"].as_str()));
  return true;
}

}  // namespace

std::string mcp_server_id(const std::string& name) {
  std::string id;
  for (const char c : sanitize(name))
    if (c != '_' || (!id.empty() && id.back() != '_')) id.push_back(c);
  while (!id.empty() && id.back() == '_') id.pop_back();
  if (id.empty()) return "server-" + short_hash(name);
  return id.size() > 40 ? id.substr(0, 31) + "-" + short_hash(name) : id;
}

// ---------------------------------------------------------------- config

std::vector<McpServerConfig> parse_mcp_config(const std::string& text, const std::string& source, std::string& error) {
  std::vector<McpServerConfig> out;
  Value root;
  if (!json::try_parse(text, root, &error)) return out;
  const Value* map = root.find("mcpServers");
  if (!map) map = root.find("servers");
  if (!map) map = &root;
  if (!map->is_object()) {
    error = "expected an \"mcpServers\" object";
    return out;
  }
  for (const auto& [name, entry] : map->members()) {
    if (!entry.is_object() || entry["disabled"].as_bool(false)) continue;
    McpServerConfig c;
    c.name = name;
    c.source = source;
    if (parse_server(entry, c, error)) out.push_back(std::move(c));
  }
  return out;
}

std::vector<McpConfigFile> load_mcp_config(const std::string& cwd, std::vector<std::string>& warnings) {
  std::vector<McpConfigFile> files;
  const std::pair<std::string, bool> paths[] = {{serane_dir() + "/mcp.json", false}, {cwd + "/.mcp.json", true}};
  for (const auto& [path, project] : paths) {
    std::error_code ec;
    if (!fs::exists(path, ec)) continue;
    std::string error;
    files.push_back({path, project, parse_mcp_config(read_text_or_empty(path), path, error)});
    if (!error.empty()) warnings.push_back(path + ": " + error);
  }
  return files;
}

bool project_trusted(const std::string& cwd) {
  std::istringstream in(read_text_or_empty(serane_dir() + "/trusted"));
  for (std::string line; std::getline(in, line);)
    if (line == cwd) return true;
  return false;
}

void trust_project(const std::string& cwd) {
  std::error_code ec;
  fs::create_directories(serane_dir(), ec);
  std::ofstream(serane_dir() + "/trusted", std::ios::app) << cwd << "\n";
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

McpClient::McpClient(McpServerConfig cfg, PluginRequests requests)
    : cfg_(std::move(cfg)), impl_(std::make_unique<Impl>()), requests_(std::move(requests)) {}

McpClient::~McpClient() {
  if (impl_->proc.pid > 0) terminate_process(impl_->proc);
}

std::string McpClient::stderr_tail() const {
  return impl_->tail ? impl_->tail->text(5, impl_->peer && impl_->peer->closed()) : "";
}

std::vector<std::string> McpClient::http_headers(const std::string& version) const {
  std::vector<std::string> h = {"content-type: application/json", "accept: application/json, text/event-stream"};
  if (!version.empty()) h.push_back("mcp-protocol-version: " + version);
  if (!impl_->session_id.empty()) h.push_back("mcp-session-id: " + impl_->session_id);
  for (const auto& [k, v] : cfg_.headers) h.push_back(k + ": " + v);
  return h;
}

void McpClient::notify(const std::string& method, const std::atomic<bool>* cancel) {
  if (impl_->peer) {
    impl_->peer->notify(method, Value());
    return;
  }
  // Over HTTP a notification is a POST that gets 202 with no body.
  const std::lock_guard<std::mutex> lock(impl_->http_mu);
  const Value message(Object{{"jsonrpc", "2.0"}, {"method", method}});
  const auto headers = http_headers(version_.empty() ? kLegacyVersion : version_);
  impl_->http.post_stream(cfg_.url, headers, message.dump(), [](std::string_view) {}, cancel ? *cancel : kNever,
                          kConnectTimeoutMs);
}

RpcPeer::Reply McpClient::request(const std::string& method, json::Value params, int timeout_ms,
                                  const std::atomic<bool>* cancel) {
  if (modern_) {
    // 2026-07-28: no handshake; every request names its version and capabilities.
    if (!params.is_object()) params = Value(Object{});
    params.set("_meta", Value(Object{{"io.modelcontextprotocol/protocolVersion", kModernVersion},
                                     {"io.modelcontextprotocol/clientInfo", client_info()},
                                     {"io.modelcontextprotocol/clientCapabilities", Value(Object{})}}));
  }
  if (!impl_->peer) return http_request(method, params, timeout_ms, cancel);
  RpcPeer::Reply reply = impl_->peer->call(method, params, timeout_ms, cancel);
  if (!reply.ok && reply.data.is_number() && (reply.code == kCancelled || reply.message == "timed out"))
    impl_->peer->notify("notifications/cancelled", Value(Object{{"requestId", reply.data}, {"reason", reply.message}}));
  return reply;
}

// Streamable HTTP: the answer comes as JSON or as a stream of events.
RpcPeer::Reply McpClient::http_request(const std::string& method, const Value& params, int timeout_ms,
                                       const std::atomic<bool>* cancel) {
  const std::lock_guard<std::mutex> lock(impl_->http_mu);
  const int64_t id = impl_->next_id++;
  Value message(Object{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}});
  if (!params.is_null()) message.set("params", params);
  auto headers = http_headers(modern_ ? kModernVersion : version_);
  headers.push_back("mcp-method: " + method);
  if (method == "tools/call" || method == "prompts/get") headers.push_back("mcp-name: " + params["name"].as_str());
  if (method == "resources/read") headers.push_back("mcp-name: " + params["uri"].as_str());

  RpcPeer::Reply reply;
  bool found = false, sniffed = false, is_sse = false;
  std::string body;
  SseParser sse([&](std::string_view, std::string_view data) {
    Value m;
    if (found || !json::try_parse(data, m)) return;
    if (!m["id"].is_number() || static_cast<int64_t>(m["id"].as_num()) != id || m.find("method")) return;
    found = true;
    read_response(m, reply);
  });
  const HttpResult res = impl_->http.post_stream(
      cfg_.url, headers, message.dump(),
      [&](std::string_view chunk) {
        if (!sniffed) {
          sniffed = true;
          is_sse = chunk.find("event:") == 0 || chunk.find("data:") == 0 || chunk.find(':') == 0;
        }
        if (is_sse) sse.feed(chunk);
        else body.append(chunk);
      },
      cancel ? *cancel : kNever, timeout_ms);
  if (const std::string session = res.header("mcp-session-id"); !session.empty()) impl_->session_id = session;

  if (res.aborted) {
    reply.code = kCancelled;
    reply.message = "cancelled";
  } else if (!res.error.empty() && !found) {
    reply.message = res.error;
  } else if (res.status < 200 || res.status >= 300) {
    read_failure(res, reply);
  } else {
    if (!is_sse) {
      Value m;
      if (res.header("content-type").find("text/event-stream") != std::string::npos) sse.feed(body);
      else if (json::try_parse(body, m)) {
        if (m.find("result") || m["error"].is_object()) read_response(m, reply);
        return reply;
      }
    }
    if (!found && !reply.ok) reply.message = "no response from server";
  }
  return reply;
}

bool McpClient::start_stdio(const std::string& cwd, std::string& error) {
  std::vector<std::string> argv{cfg_.command};
  argv.insert(argv.end(), cfg_.args.begin(), cfg_.args.end());
  if (!spawn_process(argv, cfg_.env, cfg_.cwd.empty() ? cwd : cfg_.cwd, impl_->proc, error)) return false;
  impl_->tail = StderrTail::start(impl_->proc.err);
  impl_->peer = std::make_unique<RpcPeer>(impl_->proc.out, impl_->proc.in);
  RpcPeer* peer = impl_->peer.get();
  // Legacy servers may send requests; answer the cheap ones.
  peer->start([this, peer, root = "file://" + cwd](const Value& message) {
    const Value* id = message.find("id");
    if (!id) return;  // notifications (logging, list_changed) are ignored
    const std::string& method = message["method"].as_str();
    Value result;
    if (method == "ping") {
      peer->respond(*id, Value(Object{}));
    } else if (method == "roots/list") {
      const Value workspace(Object{{"uri", root}, {"name", "workspace"}});
      peer->respond(*id, Value(Object{{"roots", Value(Array{workspace})}}));
    } else if (requests_ && requests_(method, result)) {
      peer->respond(*id, std::move(result));
    } else {
      peer->respond_error(*id, kMethodNotFound, "method not supported by serane: " + method);
    }
  });
  return true;
}

// Probes for a 2026-07-28 server; anything else falls back to initialize.
bool McpClient::handshake(std::string& error, const std::atomic<bool>* cancel) {
  modern_ = true;
  const RpcPeer::Reply probe = request("server/discover", Value(Object{}), kProbeTimeoutMs, cancel);
  modern_ = false;
  if (probe.ok)
    for (const Value& v : probe.result["supportedVersions"].items())
      if (v.as_str() == kModernVersion) modern_ = true;
  if (modern_) {
    version_ = kModernVersion;
    return true;
  }
  if (impl_->peer && impl_->peer->closed()) {
    error = "server exited during startup";
    if (const std::string tail = stderr_tail(); !tail.empty()) error += ": " + tail;
    return false;
  }
  const Value capabilities(Object{{"roots", Value(Object{{"listChanged", false}})}});
  const RpcPeer::Reply init = request(
      "initialize",
      Value(Object{{"protocolVersion", kLegacyVersion}, {"capabilities", capabilities}, {"clientInfo", client_info()}}),
      kConnectTimeoutMs, cancel);
  if (!init.ok) {
    error = "initialize failed: " + (init.message.empty() ? std::string("no response") : init.message);
    if (const std::string tail = stderr_tail(); !tail.empty()) error += "\n" + tail;
    return false;
  }
  version_ = init.result["protocolVersion"].as_str();
  if (version_.empty()) version_ = kLegacyVersion;
  notify("notifications/initialized", cancel);
  return true;
}

bool McpClient::connect(const std::string& cwd, std::string& error, const std::atomic<bool>* cancel) {
  if (cfg_.type == "stdio" && !start_stdio(cwd, error)) return false;
  return handshake(error, cancel) && list_tools(error, cancel);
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
    const RpcPeer::Reply reply = request("tools/list", params, static_cast<int>(left), cancel);
    if (reply.code == kMethodNotFound) break;  // a server without tools, such as one that only answers hooks
    if (!reply.ok) {
      error = "tools/list failed: " + reply.message;
      return false;
    }
    for (const Value& t : reply.result["tools"].items()) {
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
    cursor = reply.result["nextCursor"].as_str();
    if (cursor.empty()) break;
  }
  return true;
}

ToolResult McpClient::call(const std::string& tool, const json::Value& args, const std::atomic<bool>& cancel,
                           json::Value* raw) {
  const RpcPeer::Reply reply =
      request("tools/call", Value(Object{{"name", tool}, {"arguments", args}}), kCallTimeoutMs, &cancel);
  if (!reply.ok) {
    if (reply.code == kCancelled) return {"MCP call interrupted by user", true, Value()};
    const std::string code = reply.code ? " " + std::to_string(reply.code) : "";
    return {"MCP error" + code + ": " + reply.message, true, Value()};
  }
  if (reply.result["resultType"].as_str() == "input_required")
    return {"The MCP server asked for user input, which serane does not support yet.", true, Value()};
  if (raw) *raw = reply.result;
  std::string plain;
  Value content = convert_content(reply.result, plain);
  return {plain, reply.result["isError"].as_bool(false), std::move(content)};
}

// ---------------------------------------------------------------- manager

McpManager::~McpManager() {
  stop_ = true;
  for (std::thread& t : threads_)
    if (t.joinable()) t.join();
}

void McpManager::start(std::vector<McpServerConfig> servers, const std::string& cwd) {
  // Names are settled before any connect, so which connects first doesn't change what a name means.
  std::set<std::string> names, ids;
  for (McpServerConfig& cfg : servers) {
    if (!names.insert(cfg.name).second) continue;
    cfg.id = mcp_server_id(cfg.name);
    if (ids.count(cfg.id)) cfg.id = cfg.id.substr(0, 31) + "-" + short_hash(cfg.name);
    if (!ids.insert(cfg.id).second) continue;
    PluginRequests requests;
    if (cfg.plugin)
      requests = [this](const std::string& method, Value& result) {
        const std::lock_guard<std::mutex> lock(requests_mu_);
        return requests_ && requests_(method, result);
      };
    servers_.push_back(std::make_unique<Entry>());
    Entry* entry = servers_.back().get();
    entry->client = std::make_unique<McpClient>(std::move(cfg), std::move(requests));
    threads_.emplace_back([this, entry, cwd] {
      block_sigint();
      entry->ok = entry->client->connect(cwd, entry->error, &stop_);
      entry->done = true;
    });
  }
}

bool McpManager::wait_ready(const std::atomic<bool>* cancel) {
  if (ready_) return true;
  if (!wait([cancel] { return cancel && cancel->load(); })) return false;
  join_finished();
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
  for (const auto& e : servers_)
    if (e->done && !e->ok) out.push_back(e->client->config().name + ": " + e->error);
  return out;
}

json::Array McpManager::tool_definitions() {
  wait_ready();
  Array definitions;
  std::set<std::string> names;
  for (const auto& e : servers_) {
    if (!e->ok) continue;
    for (const McpTool& t : e->client->tools()) {
      if (!names.insert(t.api_name).second) continue;
      definitions.push_back(Value(Object{
          {"name", t.api_name},
          {"description", t.description.empty() ? "MCP tool " + t.name + " from " + t.server : t.description},
          {"eager_input_streaming", true},
          {"input_schema", t.input_schema},
      }));
    }
  }
  return definitions;
}

std::pair<McpClient*, const McpTool*> McpManager::locate(const std::string& api_name) const {
  for (const auto& e : servers_) {
    if (!e->ok) continue;
    for (const McpTool& t : e->client->tools())
      if (t.api_name == api_name) return {e->client.get(), &t};
  }
  return {nullptr, nullptr};
}

const McpTool* McpManager::find(const std::string& api_name) const { return locate(api_name).second; }

bool McpManager::has_tool(const std::string& api_name) const { return find(api_name) != nullptr; }

ToolResult McpManager::call(const std::string& api_name, const json::Value& input, const std::atomic<bool>& cancel,
                            json::Value* raw) {
  const auto [client, tool] = locate(api_name);
  if (!tool) return {"unknown MCP tool: " + api_name, true, Value()};
  return client->call(tool->name, input, cancel, raw);
}

void McpManager::serve_plugins(PluginRequests requests) {
  const std::lock_guard<std::mutex> lock(requests_mu_);
  requests_ = std::move(requests);
}

RpcPeer::Reply McpManager::ask(const std::string& server, const std::string& source, const std::string& method,
                               json::Value params, int timeout_ms, const std::atomic<bool>* cancel) {
  RpcPeer::Reply reply;
  for (const auto& e : servers_) {
    const McpServerConfig& c = e->client->config();
    if (c.name != server || c.source != source) continue;
    while (!e->done) {
      if (cancel && cancel->load()) {
        reply.message = "cancelled";
        return reply;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (e->ok) return e->client->request(method, std::move(params), timeout_ms, cancel);
    reply.message = "its server didn't start: " + e->error;
    return reply;
  }
  reply.message = "its server isn't running; another MCP server may be named " + server;
  return reply;
}

std::vector<std::string> McpManager::status_lines() const {
  std::vector<std::string> out;
  for (const auto& e : servers_) {
    const McpClient& c = *e->client;
    const std::string& name = c.config().name;
    if (e->ok)
      out.push_back(name + ": " + std::to_string(c.tools().size()) + " tools (" + c.config().type + ", MCP " + c.protocol() + ")");
    else if (!e->done) out.push_back(name + ": connecting…");
    else out.push_back(name + ": failed — " + e->error);
  }
  return out;
}

}  // namespace ax
