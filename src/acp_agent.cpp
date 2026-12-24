// `ax acp`: newline-delimited JSON-RPC on stdin/stdout. stdout carries protocol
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
#include "patch.hpp"
#include "plugins.hpp"
#include "repl.hpp"

#include "provider.hpp"
#include "web.hpp"
#include "file_io.hpp"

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

std::string tool_kind(const std::string& name) {
  if (name == "search") return "search";
  if (name == "read_file") return "read";
  if (name == "mcp") return "search";
  if (is_web_tool(name)) return "fetch";
  if (is_file_write_tool(name)) return "edit";
  if (name == "bash" || name == "process") return "execute";
  return "other";
}

std::string tool_title(const std::string& name, const Value& in, const std::string& cwd) {
  const std::string& p = in["path"].as_str();
  if (name == "browser" || name == "computer") return name + " " + tool_summary(name, in);
  if (name == "web_search") return "Search the web: " + tool_summary(name, in);
  if (name == "web_fetch") return "Read " + tool_summary(name, in);
  if (name == "search") return "Search " + tool_summary(name, in);
  if (name == "read_file") return "Read " + relative(p, cwd);
  if (name == "write_file") return "Write " + relative(p, cwd);
  if (name == "edit_file") return "Edit " + relative(p, cwd);
  if (name == "apply_patch") return "Patch " + tool_summary(name, in);
  if (name == "bash") return "`" + tool_summary(name, in) + "`";
  if (name == "process") return "Process " + tool_summary(name, in);
  if (name == "mcp") return "MCP tools: " + tool_summary(name, in);
  if (name.rfind("mcp__", 0) == 0) {
    std::string rest = name.substr(5);
    size_t sep = rest.find("__");
    if (const std::string tool = gx_tool(name, in); !tool.empty()) return rest.substr(0, sep) + ": " + tool;
    return sep == std::string::npos ? rest : rest.substr(0, sep) + ": " + rest.substr(sep + 2);
  }
  return name;
}

Value config_options(const Config& c, const std::vector<std::string>& discovered = {}) {
  Array models;
  bool listed = false;
  const Provider* provider = find_provider(c.provider);
  std::vector<std::string> ids = discovered;
  if (ids.empty() && provider)
    for (const auto& model : provider->models) ids.push_back(model.id);
  for (const auto& id : ids) {
    const auto suffix = id.find("  (translated from ");
    const std::string value = id.substr(0, suffix);
    if (value.empty()) continue;
    models.push_back(Value(Object{{"value", value}, {"name", id}}));
    if (c.model == value) listed = true;
  }
  if (!listed) models.push_back(Value(Object{{"value", c.model}, {"name", c.model}}));
  Array efforts;
  for (const char* e : {"low", "medium", "high", "xhigh", "max"})
    efforts.push_back(Value(Object{{"value", e}, {"name", e}}));
  return Value(Array{
      Value(Object{{"id", "model"}, {"name", "Model"}, {"category", "model"}, {"type", "select"},
                   {"currentValue", c.model}, {"options", Value(std::move(models))}}),
      Value(Object{{"id", "effort"}, {"name", "Effort"}, {"category", "thought_level"}, {"type", "select"},
                   {"currentValue", c.effort}, {"options", Value(std::move(efforts))}}),
  });
}

Value modes(ApprovalMode current) {
  Array available;
  for (const ApprovalModeInfo& m : approval_modes()) {
    std::string title = m.name;
    title[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(title[0])));
    available.push_back(Value(Object{{"id", m.name}, {"name", title}, {"description", m.about}}));
  }
  return Value(Object{{"availableModes", Value(std::move(available))}, {"currentModeId", approval_mode_name(current)}});
}

// ACP prompt content -> Messages API user content.
Array convert_prompt(const Value& blocks) {
  Array out;
  for (const Value& b : blocks.items()) {
    const std::string& t = b["type"].as_str();
    if (t == "text") {
      out.push_back(Value(Object{{"type", "text"}, {"text", b["text"].as_str()}}));
    } else if (t == "resource_link") {
      out.push_back(Value(Object{{"type", "text"}, {"text", "@" + b["uri"].as_str()}}));
    } else if (t == "resource") {
      const Value& r = b["resource"];
      if (r.find("text"))
        out.push_back(Value(Object{{"type", "text"},
                                   {"text", "<context uri=\"" + r["uri"].as_str() + "\">\n" + r["text"].as_str() +
                                                "\n</context>"}}));
    }
  }
  if (out.empty()) out.push_back(Value(Object{{"type", "text"}, {"text", "(empty prompt)"}}));
  return out;
}

// What the user is approving, in full: editors may show only the title and content.
Array approval_content(const std::string& name, const Value& in, const std::string& about, const std::string& cwd) {
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, in);
  if (name == "write_file") {
    std::string old;
    Value before = current_text(path, old) ? Value(visible(old)) : Value();
    return {Value(Object{{"type", "diff"}, {"path", path}, {"oldText", std::move(before)},
                         {"newText", visible(in["content"].as_str())}})};
  }
  Array out;
  if (name == "apply_patch") {
    for (const PatchPreview& f : patch_previews(in, cwd))
      out.push_back(Value(Object{{"type", "diff"}, {"path", f.path},
                                 {"oldText", f.exists ? Value(visible(f.before)) : Value()},
                                 {"newText", f.deleted ? std::string() : visible(f.after)}}));
    if (!out.empty()) return out;
  }
  if (name == "edit_file") {
    if (in["replace_all"].as_bool(false))
      out.push_back(Value(Object{{"type", "content"}, {"content", Value(Object{{"type", "text"}, {"text", "Replaces every occurrence:"}})}}));
    out.push_back(Value(Object{{"type", "diff"}, {"path", path}, {"oldText", visible(in["old_string"].as_str())},
                               {"newText", visible(in["new_string"].as_str())}}));
    return out;
  }
  std::string text = name == "bash" ? in["command"].as_str() : name == "read_file" ? path : name == "process" ? about : in.dump();
  for (const DiffLine& l : approval_details(name, in, cwd))
    if (name == "process" || (name == "bash" && l.kind == '~')) text += "\n" + l.text;
  if (!about.empty() && name != "process") text += "\n" + about;
  text = visible(text);
  std::string fence = "```";  // longer than any run of backticks in the text, so it can't end the block
  while (text.find(fence) != std::string::npos) fence += "`";
  out.push_back(Value(Object{{"type", "content"},
                             {"content", Value(Object{{"type", "text"}, {"text", fence + "\n" + text + "\n" + fence}})}}));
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
    Array locations;
    for (const std::string& path : tool_paths(ToolContext{cwd_, nullptr}, name, input))
      locations.push_back(Value(Object{{"path", path}}));
    if (locations.empty())
      if (std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input); !path.empty())
        locations.push_back(Value(Object{{"path", path}}));
    if (!locations.empty()) u.emplace_back("locations", Value(std::move(locations)));
    if (name == "apply_patch") patch_before_[id] = patch_previews(input, cwd_);  // so the end can show diffs
    update(Value(std::move(u)));
  }

  Approval approve(const std::string& id, const std::string& name, const Value& input, const std::string& about,
                   std::string& feedback) override {
    feedback.clear();
    Array options{Value(Object{{"optionId", "allow"}, {"name", "Allow"}, {"kind", "allow_once"}})};
    std::string scope = always_label(name, input, cwd_);
    if (!scope.empty())
      options.push_back(Value(Object{{"optionId", "always"}, {"name", "Always allow " + scope + " this session"},
                                     {"kind", "allow_always"}}));
    options.push_back(Value(Object{{"optionId", "reject"}, {"name", "Reject"}, {"kind", "reject_once"}}));
    Value params(Object{
        {"sessionId", sid_},
        {"toolCall", Value(Object{{"toolCallId", id}, {"title", tool_title(name, input, cwd_)},
                                  {"kind", tool_kind(name)}, {"rawInput", input},
                                  {"content", Value(approval_content(name, input, about, cwd_))}})},
        {"options", Value(std::move(options))},
    });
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
    update(Value(Object{{"sessionUpdate", "tool_call_update"}, {"toolCallId", id}, {"status", "in_progress"}}));
  }

  void tool_end(const std::string& id, const std::string& name, const Value& in, const ToolResult& r) override {
    Array content;
    struct Forget {  // whatever happens below
      std::map<std::string, std::vector<PatchPreview>>& m;
      const std::string& id;
      ~Forget() { m.erase(id); }
    } forget{patch_before_, id};
    std::string path = tool_path(ToolContext{cwd_, nullptr}, name, in);
    if (!r.is_error && name == "edit_file") {
      content.push_back(Value(Object{{"type", "diff"}, {"path", path}, {"oldText", in["old_string"].as_str()},
                                     {"newText", in["new_string"].as_str()}}));
    } else if (name == "apply_patch" && !r.changes.empty()) {
      const std::vector<PatchPreview> before = std::move(patch_before_[id]);
      auto find = [&](const std::string& path, bool moved) -> const PatchPreview* {
        for (const PatchPreview& p : before)
          if ((moved ? p.moved_from : p.path) == path) return &p;
        return nullptr;
      };
      for (const FileChange& c : r.changes) {
        std::string now;
        if (c.deleted) {
          if (find(c.path, true)) continue;  // a move: shown with its new path
          content.push_back(Value(Object{{"type", "content"}, {"content", Value(Object{{"type", "text"}, {"text", "Deleted " + relative(c.path, cwd_)}})}}));
        } else if (current_text(c.path, now)) {
          const PatchPreview* p = find(c.path, false);
          content.push_back(Value(Object{{"type", "diff"}, {"path", c.path},
                                         {"oldText", p && p->exists ? Value(p->before) : Value()}, {"newText", now}}));
        }
      }
      if (r.is_error) content.push_back(Value(Object{{"type", "content"}, {"content", Value(Object{{"type", "text"}, {"text", r.text}})}}));
    } else if (!r.is_error && name == "write_file") {
      content.push_back(Value(Object{{"type", "diff"}, {"path", path}, {"oldText", nullptr},
                                     {"newText", in["content"].as_str()}}));
    } else {
      std::string text = r.text.size() > 20000 ? r.text.substr(0, 20000) + "\n…" : r.text;
      if (name == "bash" || name == "process") text = "```\n" + text + "\n```";
      content.push_back(Value(Object{{"type", "content"}, {"content", Value(Object{{"type", "text"}, {"text", text}})}}));
    }
    update(Value(Object{{"sessionUpdate", "tool_call_update"},
                        {"toolCallId", id},
                        {"status", r.is_error ? "failed" : "completed"},
                        {"content", Value(std::move(content))}}));
  }

  void notice(Level level, const std::string& message) override {
    if (level == Level::Info) return;  // retry chatter
    chunk("agent_message_chunk", std::string(level == Level::Error ? "\n\n**Error:** " : "\n\n") + message + "\n");
  }

  void turn_end(const TurnStats& s) override {
    last_ = s;
    if (!agent_) return;
    update(Value(Object{{"sessionUpdate", "usage_update"}, {"used", agent_->context_tokens()}, {"size", 1000000}}));
  }

  void update(Value u) { peer_.notify("session/update", Value(Object{{"sessionId", sid_}, {"update", std::move(u)}})); }

 private:
  std::map<std::string, std::vector<PatchPreview>> patch_before_;  // apply_patch calls: their files as they were
  void chunk(const char* kind, std::string_view text) {
    if (text.empty()) return;
    update(Value(Object{{"sessionUpdate", kind}, {"content", Value(Object{{"type", "text"}, {"text", text}})}}));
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
// `auth.terminal`. They run this program as they did to start it, with `args` added: `pikachu acp login`.
Array auth_methods(const Value& params, std::string provider) {
  if (!params["clientCapabilities"]["auth"]["terminal"].as_bool()) return {};
  if (const char* name = std::getenv("PIKACHU_PROVIDER"); provider.empty() && name) provider = name;
  const Provider* p = find_provider(provider);
  if (!provider.empty() && (!p || std::string(p->id) != "chatgpt")) return {};  // it wouldn't help
  return {Value(Object{{"id", "chatgpt"},
                       {"name", "Sign in with ChatGPT"},
                       {"description", "Use your ChatGPT plan. This opens your browser."},
                       {"type", "terminal"},
                       {"args", Value(Array{"login"})}})};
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

}  // namespace

int run_acp_agent(Config base, const std::string& provider_id, const std::string& model) {
  RpcPeer peer(STDIN_FILENO, STDOUT_FILENO);
  std::mutex mu;
  std::condition_variable cv;
  bool closed = false;
  std::map<std::string, std::unique_ptr<Session>> sessions;

  auto find = [&](const Value& params) -> Session* {
    std::lock_guard<std::mutex> g(mu);
    auto it = sessions.find(params["sessionId"].as_str());
    return it == sessions.end() ? nullptr : it->second.get();
  };

  auto handle = [&](const Value& msg) {
    const std::string& method = msg["method"].as_str();
    const Value& params = msg["params"];
    const Value* idp = msg.find("id");
    Value id = idp ? *idp : Value();

    if (method == "initialize") {
      peer.respond(id, Value(Object{
                           {"protocolVersion", kProtocolVersion},
                           {"agentCapabilities",
                            Value(Object{{"loadSession", false},
                                         {"promptCapabilities",
                                          Value(Object{{"image", false}, {"audio", false}, {"embeddedContext", true}})},
                                         {"mcpCapabilities", Value(Object{{"http", true}, {"sse", false}})}})},
                           {"agentInfo", Value(Object{{"name", "pikachu"}, {"title", "pikachu"}, {"version", PIKACHU_VERSION}})},
                           {"authMethods", Value(auth_methods(params, provider_id))},
                       }));
    } else if (method == "authenticate") {
      peer.respond(id, Value(Object{}));
    } else if (method == "session/new") {
      if (std::string why; !set_provider(base, provider_id, model, why)) {  // checked each time: the user may have signed in since
        peer.respond_error(id, -32000, "Authentication required: " + why);
        return;
      }
      std::string cwd = params["cwd"].as_str();
      std::error_code ec;
      if (cwd.empty() || !std::filesystem::is_directory(cwd, ec)) {
        peer.respond_error(id, -32602, "cwd must be an existing absolute directory");
        return;
      }
      auto s = std::make_unique<Session>();
      s->id = new_session_id();
      Config cfg = base;
      cfg.cwd = cwd;
      // Servers from the client, then the user's own config. Project .mcp.json
      // only runs when the user already trusted this folder in the terminal.
      std::vector<McpServerConfig> servers = mcp_from_acp(params["mcpServers"]);
      std::vector<std::string> warnings;
      for (auto& f : load_mcp_config(cwd, warnings)) {
        if (f.project && !project_trusted(cwd)) continue;
        for (auto& c : f.servers) servers.push_back(std::move(c));
      }
      if (cfg.use_plugins) {  // a project's only if the user approved them in the terminal
        cfg.plugins = load_plugins(cwd, {{}, is_command}, warnings);
        if (cfg.plugins)
          for (const Plugin& p : cfg.plugins->plugins()) servers.insert(servers.end(), p.servers.begin(), p.servers.end());
      }
      for (const auto& w : warnings) std::fprintf(stderr, "pikachu: %s\n", w.c_str());
      s->mcp = std::make_unique<McpManager>();
      s->mcp->start(std::move(servers), cwd);
      cfg.hooks = connect_hooks(cfg.plugins.get(), *s->mcp);
      s->fe = std::make_unique<AcpFrontend>(peer, s->id, cwd, &s->cancel);
      s->agent = std::make_unique<Agent>(cfg, s->fe.get(), s->mcp.get(), &s->cancel);
      s->fe->set_agent(s->agent.get());
      Value result(Object{{"sessionId", s->id}, {"modes", modes(cfg.approvals)}, {"configOptions", config_options(cfg)}});
      Session* created = s.get();
      {
        std::lock_guard<std::mutex> g(mu);
        sessions[s->id] = std::move(s);
      }
      std::string sid = result["sessionId"].as_str();
      peer.respond(id, std::move(result));
      // Do not block session startup on the provider's model endpoint.
      std::thread([created, cfg]() {
        std::vector<std::string> models;
        std::string error;
        if (!list_models(cfg, models, error) || models.empty()) return;
        std::lock_guard<std::mutex> g(created->mu);
        created->models = std::move(models);
        const Config& current = created->has_pending ? created->pending : created->agent->config();
        created->fe->update(Value(Object{{"sessionUpdate", "config_option_update"},
                                         {"configOptions", config_options(current, created->models)}}));
      }).detach();
      Array commands{Value(Object{{"name", "compact"}, {"description", "Summarize the conversation to free up context"}})};
      if (cfg.plugins)
        for (const Plugin& p : cfg.plugins->plugins())
          for (const PromptCommand& c : p.commands)
            commands.push_back(Value(Object{{"name", c.name.substr(1)}, {"description", c.about.empty() ? "From the plugin " + p.name : c.about}}));
      peer.notify("session/update", Value(Object{{"sessionId", sid},
                                                 {"update", Value(Object{{"sessionUpdate", "available_commands_update"},
                                                                         {"availableCommands", Value(std::move(commands))}})}}));
    } else if (method == "session/prompt") {
      Session* s = find(params);
      if (!s) return peer.respond_error(id, -32002, "unknown session");
      if (s->busy.exchange(true)) return peer.respond_error(id, -32602, "a prompt is already running in this session");
      Array content = convert_prompt(params["prompt"]);
      std::thread([s, id, content = std::move(content), &peer]() mutable {
        {
          std::lock_guard<std::mutex> g(s->mu);
          if (s->has_pending) {
            Config& c = s->agent->config();
            c.model = s->pending.model;
            c.effort = s->pending.effort;
            c.approvals = s->pending.approvals;
            s->has_pending = false;
          }
        }
        std::string stop;
        if (content.size() == 1 && content[0]["text"].as_str() == "/compact") {
          bool ok = s->agent->compact();
          s->fe->update(Value(Object{{"sessionUpdate", "agent_message_chunk"},
                                     {"content", Value(Object{{"type", "text"},
                                                              {"text", ok ? "Conversation compacted into a summary." : "Compaction failed."}})}}));
          stop = "end_turn";
        } else {
          if (const auto& plugins = s->agent->config().plugins; plugins && !content.empty())
            if (std::string text = plugins->expand(content[0]["text"].as_str()); !text.empty()) content[0].set("text", std::move(text));
          for (const Value& block : content) s->agent->trust_links(block["text"].as_str());
          stop = s->agent->run_turn(std::move(content));
        }
        // A failed generation must reject session/prompt even if we already
        // streamed a diagnostic. Clients use end_turn to trigger subsequent work.
        if (stop == "error" || stop == "incomplete") {
          s->fe->last_ = {};
          s->busy = false;
          peer.respond_error(id, -32000, "Generation failed (" + stop + ")");
          return;
        }
        if (stop == "max_turns") stop = "max_turn_requests";
        else if (stop == "model_context_window_exceeded") stop = "max_tokens";
        else if (stop != "max_tokens" && stop != "refusal" && stop != "cancelled")
          stop = "end_turn";  // ACP has no other reasons; errors and denials were already shown to the user
        s->busy = false;
        const Usage& u = s->fe->last_.usage;
        const int64_t in = u.input + u.cache_read + u.cache_write;
        Value usage(Object{{"inputTokens", in},
                           {"outputTokens", u.output},
                           {"cachedReadTokens", u.cache_read},
                           {"cachedWriteTokens", u.cache_write},
                           {"totalTokens", in + u.output}});
        if (u.reasoning > 0) usage.set("thoughtTokens", u.reasoning);  // only where the API reports it
        peer.respond(id, Value(Object{{"stopReason", stop}, {"usage", std::move(usage)}}));
        s->fe->last_ = {};
      }).detach();
    } else if (method == "session/cancel") {
      if (Session* s = find(params)) s->cancel = true;
    } else if (method == "session/set_mode" || method == "session/set_config_option") {
      Session* s = find(params);
      if (!s) return peer.respond_error(id, -32002, "unknown session");
      std::lock_guard<std::mutex> g(s->mu);
      if (!s->has_pending) {
        s->pending = s->agent->config();  // safe: Config is only written here or between turns
        s->has_pending = true;
      }
      if (method == "session/set_mode") {
        const std::string& m = params["modeId"].as_str();
        ApprovalMode mode;
        if (!parse_approval_mode(m, mode)) return peer.respond_error(id, -32602, "unknown mode: " + m);
        s->pending.approvals = mode;
        if (!s->busy) s->agent->config().approvals = mode;
        peer.respond(id, Value(Object{}));
        s->fe->update(Value(Object{{"sessionUpdate", "current_mode_update"}, {"currentModeId", m}}));
      } else {
        const std::string& key = params["configId"].as_str();
        const std::string& val = params["value"].as_str();
        if (key == "model" && !val.empty()) s->pending.model = val;
        else if (key == "effort" && !val.empty()) s->pending.effort = val;
        else return peer.respond_error(id, -32602, "unknown config option: " + key);
        peer.respond(id, Value(Object{{"configOptions", config_options(s->pending, s->models)}}));
      }
    } else if (idp) {
      peer.respond_error(id, -32601, "method not found: " + method);
    }
  };

  peer.start(handle, [&] {
    std::lock_guard<std::mutex> g(mu);
    closed = true;
    cv.notify_all();
  });
  std::unique_lock<std::mutex> lk(mu);
  cv.wait(lk, [&] { return closed; });
  for (auto& [k, s] : sessions) s->cancel = true;
  stop_all_processes();
  std::fflush(stdout);
  std::_Exit(0);  // detached workers and MCP children see EOF and stop
}

}  // namespace ax
