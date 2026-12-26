// `serane acp`: newline-delimited JSON-RPC on stdin/stdout. stdout carries protocol
// messages only; diagnostics go to stderr.
#include <unistd.h>

#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include "acp.hpp"
#include "file_io.hpp"
#include "patch.hpp"
#include "permissions.hpp"
#include "plugins.hpp"
#include "provider.hpp"
#include "repl.hpp"
#include "web.hpp"

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr int kProtocolVersion = 1;

std::string relative(const std::string& path, const std::string& cwd) {
  if (path.rfind(cwd + "/", 0) == 0) return path.substr(cwd.size() + 1);
  return path;
}

// The ACP kind of a tool call, for the editor's icon.
std::string tool_kind(const std::string& name) {
  static const std::map<std::string, const char*> kinds = {
      {"search", "search"}, {"mcp", "search"}, {"read_file", "read"}, {"bash", "execute"}, {"process", "execute"}};
  if (const auto it = kinds.find(name); it != kinds.end()) return it->second;
  if (is_web_tool(name)) return "fetch";
  return is_file_write_tool(name) ? "edit" : "other";
}

std::string tool_title(const std::string& name, const Value& in, const std::string& cwd) {
  const std::string path = relative(in["path"].as_str(), cwd);
  if (name == "read_file") return "Read " + path;
  if (name == "write_file") return "Write " + path;
  if (name == "edit_file") return "Edit " + path;
  if (name == "bash") return "`" + tool_summary(name, in) + "`";
  if (name == "browser" || name == "computer") return name + " " + tool_summary(name, in);
  static const std::map<std::string, const char*> verbs = {
      {"web_search", "Search the web: "}, {"web_fetch", "Read "}, {"search", "Search "},
      {"apply_patch", "Patch "},          {"process", "Process "}, {"mcp", "MCP tools: "}};
  if (const auto verb = verbs.find(name); verb != verbs.end()) return verb->second + tool_summary(name, in);
  if (name.rfind("mcp__", 0) != 0) return name;
  const std::string rest = name.substr(5);
  const size_t separator = rest.find("__");
  if (const std::string tool = gx_tool(name, in); !tool.empty()) return rest.substr(0, separator) + ": " + tool;
  return separator == std::string::npos ? rest : rest.substr(0, separator) + ": " + rest.substr(separator + 2);
}

// The shapes ACP content comes in.
Value text_block(std::string text) { return Object{{"type", "text"}, {"text", std::move(text)}}; }
Value text_content(std::string text) { return Object{{"type", "content"}, {"content", text_block(std::move(text))}}; }
Value diff_content(const std::string& path, Value before, Value after) {
  return Object{{"type", "diff"}, {"path", path}, {"oldText", std::move(before)}, {"newText", std::move(after)}};
}
Value option(const char* id, std::string name, const char* kind) {
  return Object{{"optionId", id}, {"name", std::move(name)}, {"kind", kind}};
}

Value choice(const std::string& value, const std::string& name) { return Object{{"value", value}, {"name", name}}; }

Value select_option(const char* id, const char* name, const char* category, const std::string& current, Array options) {
  return Object{{"id", id},           {"name", name},     {"category", category}, {"type", "select"},
                {"currentValue", current}, {"options", std::move(options)}};
}

// What the provider reported, else what is built in; the current model is always among them.
Array model_choices(const Config& c, std::vector<std::string> ids) {
  if (ids.empty())
    if (const Provider* provider = find_provider(c.provider))
      for (const auto& model : provider->models) ids.push_back(model.id);
  Array out;
  bool listed = false;
  for (const auto& id : ids) {
    const std::string value = id.substr(0, id.find("  (translated from "));
    if (value.empty()) continue;
    out.push_back(choice(value, id));
    listed = listed || c.model == value;
  }
  if (!listed) out.push_back(choice(c.model, c.model));
  return out;
}

Value config_options(const Config& c, const std::vector<std::string>& discovered = {}) {
  Array efforts;
  for (const char* e : {"low", "medium", "high", "xhigh", "max"}) efforts.push_back(choice(e, e));
  return Array{select_option("model", "Model", "model", c.model, model_choices(c, discovered)),
               select_option("effort", "Effort", "thought_level", c.effort, std::move(efforts))};
}

Value modes(ApprovalMode current) {
  Array available;
  for (const ApprovalModeInfo& m : approval_modes()) {
    std::string title = m.name;
    title[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(title[0])));
    available.push_back(Object{{"id", m.name}, {"name", title}, {"description", m.about}});
  }
  return Object{{"availableModes", std::move(available)}, {"currentModeId", approval_mode_name(current)}};
}

// ACP prompt content -> Messages API user content.
Array convert_prompt(const Value& blocks) {
  Array out;
  for (const Value& b : blocks.items()) {
    const std::string& type = b["type"].as_str();
    const Value& resource = b["resource"];
    if (type == "text") out.push_back(text_block(b["text"].as_str()));
    else if (type == "resource_link") out.push_back(text_block("@" + b["uri"].as_str()));
    else if (type == "resource" && resource.find("text"))
      out.push_back(text_block("<context uri=\"" + resource["uri"].as_str() + "\">\n" + resource["text"].as_str() + "\n</context>"));
  }
  if (out.empty()) out.push_back(text_block("(empty prompt)"));
  return out;
}

// `text` in a code block with a fence longer than any run of backticks in it, so it can't end the block.
std::string fenced(const std::string& text) {
  std::string fence = "```";
  while (text.find(fence) != std::string::npos) fence += "`";
  return fence + "\n" + text + "\n" + fence;
}

Value write_preview(const std::string& path, const Value& in) {
  std::string old;
  Value before = current_text(path, old) ? Value(visible(old)) : Value();
  return diff_content(path, std::move(before), visible(in["content"].as_str()));
}

Array patch_preview(const Value& in, const std::string& cwd) {
  Array out;
  for (const PatchPreview& f : patch_previews(in, cwd))
    out.push_back(diff_content(f.path, f.exists ? Value(visible(f.before)) : Value(),
                               f.deleted ? std::string() : visible(f.after)));
  return out;
}

Array edit_preview(const std::string& path, const Value& in) {
  Array out;
  if (in["replace_all"].as_bool(false)) out.push_back(text_content("Replaces every occurrence:"));
  out.push_back(diff_content(path, visible(in["old_string"].as_str()), visible(in["new_string"].as_str())));
  return out;
}

// Calls with no diff to show: what will run or be read, then what there is to know about it.
std::string approval_text(const std::string& name, const Value& in, const std::string& about, const std::string& path,
                          const std::string& cwd) {
  const bool bash = name == "bash", process = name == "process";
  std::string text = bash ? in["command"].as_str() : name == "read_file" ? path : process ? about : in.dump();
  for (const DiffLine& l : approval_details(name, in, cwd))
    if (process || (bash && l.kind == '~')) text += "\n" + l.text;
  if (!about.empty() && !process) text += "\n" + about;
  return visible(text);
}

// What the user is approving, in full: editors may show only the title and content.
Array approval_content(const std::string& name, const Value& in, const std::string& about, const std::string& cwd) {
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, in);
  if (name == "write_file") return {write_preview(path, in)};
  if (name == "edit_file") return edit_preview(path, in);
  if (name == "apply_patch")
    if (Array diffs = patch_preview(in, cwd); !diffs.empty()) return diffs;
  return {text_content(fenced(approval_text(name, in, about, path, cwd)))};
}

// --- What a finished call shows

// The file as it was before the patch, found by its path, or by the path it was moved from.
const PatchPreview* find_preview(const std::vector<PatchPreview>& before, const std::string& path, bool moved) {
  for (const PatchPreview& p : before)
    if ((moved ? p.moved_from : p.path) == path) return &p;
  return nullptr;
}

Array patched_content(const ToolResult& r, const std::vector<PatchPreview>& before, const std::string& cwd) {
  Array out;
  for (const FileChange& c : r.changes) {
    std::string now;
    if (c.deleted) {
      if (find_preview(before, c.path, true)) continue;  // a move: shown with its new path
      out.push_back(text_content("Deleted " + relative(c.path, cwd)));
    } else if (current_text(c.path, now)) {
      const PatchPreview* p = find_preview(before, c.path, false);
      out.push_back(diff_content(c.path, p && p->exists ? Value(p->before) : Value(), now));
    }
  }
  if (r.is_error) out.push_back(text_content(r.text));
  return out;
}

Value output_content(const std::string& name, const std::string& output) {
  std::string text = output.size() > 20000 ? output.substr(0, 20000) + "\n…" : output;
  if (name == "bash" || name == "process") text = "```\n" + text + "\n```";
  return text_content(std::move(text));
}

Array result_content(const std::string& name, const Value& in, const ToolResult& r,
                     const std::vector<PatchPreview>& before, const std::string& cwd) {
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, in);
  if (!r.is_error && name == "edit_file")
    return {diff_content(path, in["old_string"].as_str(), in["new_string"].as_str())};
  if (!r.is_error && name == "write_file") return {diff_content(path, nullptr, in["content"].as_str())};
  if (name == "apply_patch" && !r.changes.empty()) return patched_content(r, before, cwd);
  return {output_content(name, r.text)};
}

// The files a call touches, for editors that follow along.
Array tool_locations(const std::string& name, const Value& input, const std::string& cwd) {
  const ToolContext context{cwd, nullptr};
  Array out;
  for (const std::string& path : tool_paths(context, name, input)) out.push_back(Object{{"path", path}});
  if (out.empty())
    if (std::string path = tool_path(context, name, input); !path.empty()) out.push_back(Object{{"path", path}});
  return out;
}

class AcpFrontend : public Frontend {
 public:
  AcpFrontend(RpcPeer& peer, std::string sid, std::string cwd, std::atomic<bool>* cancel)
      : peer_(peer), sid_(std::move(sid)), cwd_(std::move(cwd)), cancel_(cancel) {}
  void set_agent(Agent* a) { agent_ = a; }

  void text_delta(std::string_view text) override { chunk("agent_message_chunk", text); }
  void thinking_delta(std::string_view text) override { chunk("agent_thought_chunk", text); }

  void reply_discarded() override {  // what was sent can't be taken back
    chunk("agent_message_chunk", "\n\n*The reply above was cut off; ignore it. Asking again.*\n\n");
  }

  void tool_start(const std::string& id, const std::string& name, const Value& input) override {
    Object u{{"sessionUpdate", "tool_call"},
             {"toolCallId", id},
             {"title", tool_title(name, input, cwd_)},
             {"kind", tool_kind(name)},
             {"status", "pending"},
             {"rawInput", input}};
    if (Array locations = tool_locations(name, input, cwd_); !locations.empty())
      u.emplace_back("locations", std::move(locations));
    if (name == "apply_patch") patch_before_[id] = patch_previews(input, cwd_);  // so the end can show diffs
    update(std::move(u));
  }

  Approval approve(const std::string& id, const std::string& name, const Value& input, const std::string& about,
                   std::string& feedback) override {
    feedback.clear();
    Array options{option("allow", "Allow", "allow_once")};
    if (const std::string scope = always_label(name, input, cwd_); !scope.empty())
      options.push_back(option("always", "Always allow " + scope + " in this folder", "allow_always"));
    options.push_back(option("reject", "Reject", "reject_once"));
    const Value call = Object{{"toolCallId", id},
                              {"title", tool_title(name, input, cwd_)},
                              {"kind", tool_kind(name)},
                              {"rawInput", input},
                              {"content", approval_content(name, input, about, cwd_)}};
    Value params = Object{{"sessionId", sid_}, {"toolCall", call}, {"options", std::move(options)}};
    RpcPeer::Reply r = peer_.call("session/request_permission", std::move(params), -1, cancel_);
    if (!r.ok) return Approval::Deny;
    const Value& o = r.result["outcome"];
    if (o["outcome"].as_str() == "cancelled") {
      cancel_->store(true);
      return Approval::Deny;
    }
    const std::string& opt = o["optionId"].as_str();
    if (opt == "allow") return Approval::Allow;
    if (opt == "always") return Approval::AllowAlways;
    return Approval::Deny;  // anything unrecognized is a rejection
  }

  void tool_running(const std::string& id) override {
    update(Object{{"sessionUpdate", "tool_call_update"}, {"toolCallId", id}, {"status", "in_progress"}});
  }

  void tool_end(const std::string& id, const std::string& name, const Value& in, const ToolResult& r) override {
    const std::vector<PatchPreview> before = std::move(patch_before_[id]);
    patch_before_.erase(id);
    Array content = result_content(name, in, r, before, cwd_);
    update(Object{{"sessionUpdate", "tool_call_update"},
                  {"toolCallId", id},
                  {"status", r.is_error ? "failed" : "completed"},
                  {"content", std::move(content)}});
  }

  void notice(Level level, const std::string& message) override {
    if (level == Level::Info) return;  // retry chatter
    chunk("agent_message_chunk", std::string(level == Level::Error ? "\n\n**Error:** " : "\n\n") + message + "\n");
  }

  void turn_end(const TurnStats& s) override {
    last_ = s;
    if (!agent_) return;
    update(Object{{"sessionUpdate", "usage_update"}, {"used", agent_->context_tokens()}, {"size", 1000000}});
  }

  void update(Value u) { peer_.notify("session/update", Object{{"sessionId", sid_}, {"update", std::move(u)}}); }

 private:
  std::map<std::string, std::vector<PatchPreview>> patch_before_;  // apply_patch calls: their files as they were
  void chunk(const char* kind, std::string_view text) {
    if (text.empty()) return;
    update(Object{{"sessionUpdate", kind}, {"content", text_block(std::string(text))}});
  }

  RpcPeer& peer_;
  std::string sid_, cwd_;
  std::atomic<bool>* cancel_;
  Agent* agent_ = nullptr;

 public:
  TurnStats last_;  // of the last turn, for the prompt's response
};

struct Session {
  std::string id;
  std::atomic<bool> cancel{false};
  std::atomic<bool> busy{false};
  std::unique_ptr<McpManager> mcp;
  std::unique_ptr<AcpFrontend> fe;
  std::unique_ptr<Agent> agent;
  // Option changes land here and apply between turns (the worker owns Config).
  std::mutex mu;
  Config pending;
  bool has_pending = false;
  std::vector<std::string> models;  // provider results, guarded by mu
};

std::string new_session_id() {
  std::random_device rd;
  char buf[40];
  std::snprintf(buf, sizeof buf, "ax_%08x%08x", rd(), rd());
  return buf;
}

// Signing in happens in a terminal, so it's only offered to clients that can open one, which they say with
// `auth.terminal`. They run this program as they did to start it, with `args` added: `serane acp login`.
Array auth_methods(const Value& params, std::string provider) {
  if (!params["clientCapabilities"]["auth"]["terminal"].as_bool()) return {};
  if (const char* name = std::getenv("SERANE_PROVIDER"); provider.empty() && name) provider = name;
  const Provider* p = find_provider(provider);
  if (!provider.empty() && (!p || std::string(p->id) != "chatgpt")) return {};  // it wouldn't help
  return {Object{{"id", "chatgpt"},
                 {"name", "Sign in with ChatGPT"},
                 {"description", "Use your ChatGPT plan. This opens your browser."},
                 {"type", "terminal"},
                 {"args", Array{"login"}}}};
}

std::vector<McpServerConfig> mcp_from_acp(const Value& list) {
  std::vector<McpServerConfig> out;
  for (const Value& s : list.items()) {
    McpServerConfig c;
    c.name = s["name"].as_str();
    c.source = "ACP client";
    const std::string& type = s["type"].as_str();
    if (type == "http") {
      c.type = "http";
      c.url = s["url"].as_str();
      for (const Value& h : s["headers"].items()) c.headers.emplace_back(h["name"].as_str(), h["value"].as_str());
    } else if (type.empty() || type == "stdio") {
      c.command = s["command"].as_str();
      for (const Value& a : s["args"].items()) c.args.push_back(a.as_str());
      for (const Value& e : s["env"].items()) c.env.emplace_back(e["name"].as_str(), e["value"].as_str());
    } else {
      continue;  // sse: not advertised
    }
    if (!c.name.empty()) out.push_back(std::move(c));
  }
  return out;
}

// ACP has no other reasons; errors and denials were already shown to the user.
std::string acp_stop_reason(const std::string& stop) {
  if (stop == "max_turns") return "max_turn_requests";
  if (stop == "model_context_window_exceeded") return "max_tokens";
  return stop == "max_tokens" || stop == "refusal" || stop == "cancelled" ? stop : "end_turn";
}

// Takes up the options the client set since the last turn.
void apply_pending(Session& s) {
  std::lock_guard<std::mutex> g(s.mu);
  if (!s.has_pending) return;
  Config& c = s.agent->config();
  c.model = s.pending.model;
  c.effort = s.pending.effort;
  c.approvals = s.pending.approvals;
  s.has_pending = false;
}

std::string run_content(Session& s, Array content) {
  if (content.size() == 1 && content[0]["text"].as_str() == "/compact") {
    const bool ok = s.agent->compact();
    s.fe->update(Object{{"sessionUpdate", "agent_message_chunk"},
                        {"content", text_block(ok ? "Conversation compacted into a summary." : "Compaction failed.")}});
    return "end_turn";
  }
  if (const auto& plugins = s.agent->config().plugins; plugins && !content.empty())
    if (std::string text = plugins->expand(content[0]["text"].as_str()); !text.empty())
      content[0].set("text", std::move(text));
  for (const Value& block : content) s.agent->trust_links(block["text"].as_str());
  return s.agent->run_turn(std::move(content));
}

Value usage_report(const Usage& u) {
  const int64_t in = u.input + u.cache_read + u.cache_write;
  Value usage = Object{{"inputTokens", in},
                       {"outputTokens", u.output},
                       {"cachedReadTokens", u.cache_read},
                       {"cachedWriteTokens", u.cache_write},
                       {"totalTokens", in + u.output}};
  if (u.reasoning > 0) usage.set("thoughtTokens", u.reasoning);  // only where the API reports it
  return usage;
}

// Servers from the client, then the user's own config. Project .mcp.json
// only runs when the user already trusted this folder in the terminal.
// Also loads the plugins into `cfg`: a project's only if the user approved them in the terminal.
std::vector<McpServerConfig> session_servers(const Value& from_client, const std::string& cwd, Config& cfg) {
  std::vector<McpServerConfig> servers = mcp_from_acp(from_client);
  std::vector<std::string> warnings;
  for (auto& f : load_mcp_config(cwd, warnings)) {
    if (f.project && server_changes(cwd, f.servers)) continue;
    for (auto& c : f.servers) servers.push_back(std::move(c));
  }
  {
    PluginOptions options;
    options.taken = is_command;
    options.plugins = cfg.use_plugins;
    cfg.plugins = load_plugins(cwd, options, warnings);
    if (cfg.plugins)
      for (const Plugin& p : cfg.plugins->plugins()) servers.insert(servers.end(), p.servers.begin(), p.servers.end());
  }
  for (const auto& w : warnings) std::fprintf(stderr, "serane: %s\n", w.c_str());
  return servers;
}

Array slash_commands(const Config& cfg) {
  const auto command = [](std::string name, std::string about) {
    return Value(Object{{"name", std::move(name)}, {"description", std::move(about)}});
  };
  Array out{command("compact", "Summarize the conversation to free up context")};
  if (!cfg.plugins) return out;
  for (const Plugin& p : cfg.plugins->plugins())
    for (const PluginCommand& c : p.commands)
      if (c.server.empty())  // the others are for sessions in a terminal
        out.push_back(command(c.name.substr(1), c.about.empty() ? "From the plugin " + p.name : c.about));
  return out;
}

// Asks the provider for its models off the main thread, so session startup doesn't wait on it.
void discover_models(Session* session, const Config& cfg) {
  std::thread([session, cfg]() {
    std::vector<std::string> models;
    std::string error;
    if (!list_models(cfg, models, error) || models.empty()) return;
    std::lock_guard<std::mutex> g(session->mu);
    session->models = std::move(models);
    const Config& current = session->has_pending ? session->pending : session->agent->config();
    session->fe->update(Object{{"sessionUpdate", "config_option_update"},
                               {"configOptions", config_options(current, session->models)}});
  }).detach();
}

// The sessions of one client and the requests it makes about them.
class Server {
 public:
  Server(RpcPeer& peer, Config base, const std::string& provider_id, const std::string& model)
      : peer_(peer), base_(std::move(base)), provider_id_(provider_id), model_(model) {}

  // Runs on the reader thread.
  void handle(const Value& msg) {
    const std::string& method = msg["method"].as_str();
    const Value& params = msg["params"];
    const Value* idp = msg.find("id");
    const Value id = idp ? *idp : Value();

    if (method == "initialize") initialize(id, params);
    else if (method == "authenticate") peer_.respond(id, Object{});
    else if (method == "session/new") new_session(id, params);
    else if (method == "session/prompt") prompt(id, params);
    else if (method == "session/cancel") cancel(params);
    else if (method == "session/set_mode" || method == "session/set_config_option") configure(id, method, params);
    else if (idp) peer_.respond_error(id, -32601, "method not found: " + method);
  }

  void cancel_all() {
    for (auto& [k, s] : sessions_) s->cancel = true;
  }

 private:
  Session* find(const Value& params) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = sessions_.find(params["sessionId"].as_str());
    return it == sessions_.end() ? nullptr : it->second.get();
  }

  void initialize(const Value& id, const Value& params) {
    const Object prompts{{"image", false}, {"audio", false}, {"embeddedContext", true}};
    const Object capabilities{{"loadSession", false},
                              {"promptCapabilities", prompts},
                              {"mcpCapabilities", Object{{"http", true}, {"sse", false}}}};
    peer_.respond(id, Object{{"protocolVersion", kProtocolVersion},
                             {"agentCapabilities", capabilities},
                             {"agentInfo", Object{{"name", "serane"}, {"title", "Serane"}, {"version", SERANE_VERSION}}},
                             {"authMethods", auth_methods(params, provider_id_)}});
  }

  void new_session(const Value& id, const Value& params) {
    // Checked each time: the user may have signed in since.
    if (std::string why; !set_provider(base_, provider_id_, model_, why))
      return peer_.respond_error(id, -32000, "Authentication required: " + why);
    const std::string cwd = params["cwd"].as_str();
    std::error_code ec;
    if (cwd.empty() || !std::filesystem::is_directory(cwd, ec))
      return peer_.respond_error(id, -32602, "cwd must be an existing absolute directory");

    Config cfg = base_;
    cfg.cwd = cwd;
    std::vector<McpServerConfig> servers = session_servers(params["mcpServers"], cwd, cfg);
    auto s = std::make_unique<Session>();
    s->id = new_session_id();
    s->mcp = std::make_unique<McpManager>();
    s->mcp->start(std::move(servers), cwd);
    cfg.hooks = connect_hooks(cfg.plugins.get(), *s->mcp);
    s->fe = std::make_unique<AcpFrontend>(peer_, s->id, cwd, &s->cancel);
    s->agent = std::make_unique<Agent>(cfg, s->fe.get(), s->mcp.get(), &s->cancel);
    s->fe->set_agent(s->agent.get());

    Value result = Object{{"sessionId", s->id}, {"modes", modes(cfg.approvals)}, {"configOptions", config_options(cfg)}};
    Session* created = s.get();
    const std::string sid = s->id;
    {
      std::lock_guard<std::mutex> g(mu_);
      sessions_[sid] = std::move(s);
    }
    peer_.respond(id, std::move(result));
    discover_models(created, cfg);
    const Value update = Object{{"sessionUpdate", "available_commands_update"}, {"availableCommands", slash_commands(cfg)}};
    peer_.notify("session/update", Object{{"sessionId", sid}, {"update", update}});
  }

  // A turn runs on its own thread, so it can be cancelled and answer permission requests.
  void prompt(const Value& id, const Value& params) {
    Session* s = find(params);
    if (!s) return peer_.respond_error(id, -32002, "unknown session");
    if (s->busy.exchange(true)) return peer_.respond_error(id, -32602, "a prompt is already running in this session");
    std::thread([s, id, content = convert_prompt(params["prompt"]), &peer = peer_]() mutable {
      apply_pending(*s);
      const std::string stop = acp_stop_reason(run_content(*s, std::move(content)));
      s->busy = false;
      peer.respond(id, Object{{"stopReason", stop}, {"usage", usage_report(s->fe->last_.usage)}});
      s->fe->last_ = {};
    }).detach();
  }

  void cancel(const Value& params) {
    if (Session* s = find(params)) s->cancel = true;
  }

  void configure(const Value& id, const std::string& method, const Value& params) {
    Session* s = find(params);
    if (!s) return peer_.respond_error(id, -32002, "unknown session");
    std::lock_guard<std::mutex> g(s->mu);
    if (!s->has_pending) {
      s->pending = s->agent->config();  // safe: Config is only written here or between turns
      s->has_pending = true;
    }
    if (method == "session/set_mode") set_mode(*s, id, params["modeId"].as_str());
    else set_config(*s, id, params);
  }

  void set_mode(Session& s, const Value& id, const std::string& name) {
    ApprovalMode mode;
    if (!parse_approval_mode(name, mode)) return peer_.respond_error(id, -32602, "unknown mode: " + name);
    s.pending.approvals = mode;
    if (!s.busy) s.agent->config().approvals = mode;
    peer_.respond(id, Object{});
    s.fe->update(Object{{"sessionUpdate", "current_mode_update"}, {"currentModeId", name}});
  }

  void set_config(Session& s, const Value& id, const Value& params) {
    const std::string& key = params["configId"].as_str();
    const std::string& value = params["value"].as_str();
    std::string* field = key == "model" ? &s.pending.model : key == "effort" ? &s.pending.effort : nullptr;
    if (!field || value.empty()) return peer_.respond_error(id, -32602, "unknown config option: " + key);
    *field = value;
    peer_.respond(id, Object{{"configOptions", config_options(s.pending, s.models)}});
  }

  RpcPeer& peer_;
  Config base_;
  const std::string& provider_id_;
  const std::string& model_;
  std::mutex mu_;  // guards the map
  std::map<std::string, std::unique_ptr<Session>> sessions_;
};

}  // namespace

int run_acp_agent(Config base, const std::string& provider_id, const std::string& model) {
  RpcPeer peer(STDIN_FILENO, STDOUT_FILENO);
  std::mutex mu;
  std::condition_variable cv;
  bool closed = false;
  Server server(peer, std::move(base), provider_id, model);

  peer.start([&](const Value& msg) { server.handle(msg); }, [&] {
    std::lock_guard<std::mutex> g(mu);
    closed = true;
    cv.notify_all();
  });
  std::unique_lock<std::mutex> lk(mu);
  cv.wait(lk, [&] { return closed; });
  server.cancel_all();
  stop_all_processes();
  std::fflush(stdout);
  std::_Exit(0);  // detached workers and MCP children see EOF and stop
}

}  // namespace ax
