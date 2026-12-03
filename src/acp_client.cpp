// `ax -a <agent>`: ax's terminal UI in front of another ACP agent. The agent
// brings its own model access (Claude, ChatGPT or Gemini sign-in), so this works
// with existing subscriptions and no API key.
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

#include "acp.hpp"
#include "composer.hpp"
#include "term_ui.hpp"
#include "undo.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

std::string read_text(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return "";
  std::ostringstream ss;
  ss << f.rdbuf();
  return std::move(ss).str();
}

void add_user_agents(std::vector<AcpAgentSpec>& out, const std::string& path) {
  std::string text = read_text(path);
  if (text.empty()) return;
  Value v;
  if (!json::try_parse(text, v)) {
    std::fprintf(stderr, "gx: %s: invalid JSON\n", path.c_str());
    return;
  }
  const Value* map = v.find("agents");
  if (!map) map = &v;
  for (const auto& [id, a] : map->members()) {
    if (!a.is_object()) continue;
    for (size_t i = 0; i < out.size(); ++i)
      if (out[i].id == id) out.erase(out.begin() + static_cast<long>(i));
    if (a["disabled"].as_bool(false) || a["command"].as_str().empty()) continue;
    AcpAgentSpec s;
    s.id = id;
    s.label = a["label"].as_str().empty() ? id : a["label"].as_str();
    std::vector<std::string> argv{a["command"].as_str()};
    for (const Value& x : a["args"].items()) argv.push_back(x.as_str());
    s.launches.push_back(std::move(argv));
    for (const auto& [k, ev] : a["env"].members()) s.env.emplace_back(k, ev.as_str());
    s.install_hint = a["installHint"].as_str().empty() ? "couldn't find `" + a["command"].as_str() + "`"
                                                        : a["installHint"].as_str();
    out.push_back(std::move(s));
  }
}

// Text shown for a tool call's content when it finishes.
std::string content_text(const Value& content) {
  std::string out;
  for (const Value& c : content.items()) {
    const std::string& t = c["type"].as_str();
    if (t == "content" && c["content"]["type"].as_str() == "text") {
      out += c["content"]["text"].as_str() + "\n";
    } else if (t == "diff") {
      auto lines = [](const std::string& s) {
        size_t n = 0;
        for (char ch : s) n += ch == '\n';
        return n + (!s.empty() && s.back() != '\n');
      };
      out += "diff " + c["path"].as_str() + " (+" + std::to_string(lines(c["newText"].as_str())) + " -" +
             std::to_string(lines(c["oldText"].as_str())) + ")\n";
    } else if (t == "terminal") {
      out += "[terminal " + c["terminalId"].as_str() + "]\n";
    }
  }
  return out;
}

struct Client {
  Term& term;
  RpcPeer& peer;
  const fs::path cwd;
  std::mutex mu;
  std::deque<std::pair<Value, Value>> permissions;  // (id, params), handled on the main thread
  std::map<std::string, bool> tool_done;
  std::map<std::string, Value> tool_info;  // latest merged fields per toolCallId
  std::string stream_kind;  // "message" | "thought" | ""
  int64_t used = 0, size = 0;
  std::string cost;

  void end_stream() {
    if (stream_kind == "thought") term.style(ansi::reset);
    if (!stream_kind.empty()) term.ensure_newline();
    stream_kind.clear();
  }

  void remember(const Value& u) {
    Value& info = tool_info[u["toolCallId"].as_str()];
    for (const auto& [k, v] : u.members())
      if (k != "sessionUpdate" && !v.is_null()) info.set(k, v);
  }

  void render(const Value& u) {
    std::lock_guard<std::mutex> g(mu);
    const std::string& kind = u["sessionUpdate"].as_str();
    if (kind == "tool_call" || kind == "tool_call_update") remember(u);
    if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
      if (u["content"]["type"].as_str() != "text") return;
      std::string k = kind == "agent_message_chunk" ? "message" : "thought";
      if (stream_kind != k) {
        end_stream();
        if (k == "thought") term.style(ansi::dim);
        stream_kind = k;
      }
      term.out(u["content"]["text"].as_str());
    } else if (kind == "tool_call") {
      end_stream();
      const std::string& id = u["toolCallId"].as_str();
      term.styled(ansi::cyan, "● ");
      term.styled(ansi::bold, u["title"].as_str().empty() ? std::string("tool") : u["title"].as_str());
      if (!u["kind"].as_str().empty()) term.styled(ansi::dim, "  " + u["kind"].as_str());
      term.out("\n");
      tool_done[id] = false;
      finish_tool(u);
    } else if (kind == "tool_call_update") {
      finish_tool(u);
    } else if (kind == "plan") {
      end_stream();
      for (const Value& e : u["entries"].items()) {
        const std::string& st = e["status"].as_str();
        const char* box = st == "completed" ? "  [x] " : st == "in_progress" ? "  [~] " : "  [ ] ";
        term.styled(st == "completed" ? ansi::dim : ansi::reset, box + e["content"].as_str() + "\n");
      }
    } else if (kind == "usage_update") {
      used = static_cast<int64_t>(u["used"].as_num());
      size = static_cast<int64_t>(u["size"].as_num());
      if (u["cost"].is_object()) {
        char b[64];
        std::snprintf(b, sizeof b, "%.4f %s", u["cost"]["amount"].as_num(), u["cost"]["currency"].as_str().c_str());
        cost = b;
      }
    } else if (kind == "current_mode_update") {
      end_stream();
      term.styled(ansi::dim, "mode: " + u["currentModeId"].as_str() + "\n");
    }
  }

  void finish_tool(const Value& u) {
    const std::string& st = u["status"].as_str();
    if (st != "completed" && st != "failed") return;
    const std::string& id = u["toolCallId"].as_str();
    if (tool_done[id]) return;
    tool_done[id] = true;
    end_stream();
    std::string text = content_text(u["content"]);
    if (text.empty()) text = st == "failed" ? "failed" : "done";
    term.preview(text, st == "failed", 3);
  }

  void serve_fs(const Value& id, const std::string& method, const Value& p) {
    std::string path = p["path"].as_str();
    if (path.empty() || path[0] != '/') return peer.respond_error(id, -32602, "path must be absolute");
    if (method == "fs/read_text_file") {
      std::string data = read_text(path);
      std::error_code ec;
      if (data.empty() && !fs::exists(path, ec)) return peer.respond_error(id, -32002, "file not found: " + path);
      long line = static_cast<long>(p["line"].as_num(0)), limit = static_cast<long>(p["limit"].as_num(0));
      if (line > 1 || limit > 0) {
        std::string out;
        long n = 1, taken = 0;
        size_t pos = 0;
        while (pos < data.size()) {
          size_t nl = data.find('\n', pos);
          size_t end = nl == std::string::npos ? data.size() : nl + 1;
          if (n >= (line > 0 ? line : 1) && (limit <= 0 || taken < limit)) {
            out.append(data, pos, end - pos);
            ++taken;
          }
          ++n;
          pos = end;
        }
        data = std::move(out);
      }
      peer.respond(id, Value(Object{{"content", data}}));
    } else {
      std::string error;
      if (!write_all(path, p["content"].as_str(), error)) return peer.respond_error(id, -32603, error);
      peer.respond(id, Value(Object{}));
    }
  }

  // What the user is approving: the command, the diff, or the raw input.
  void show_details(const Value& call) {
    const Value& raw = call["rawInput"];
    bool shown = false;
    const Value& cmd = raw["command"];
    if (cmd.is_string() || cmd.is_array()) {
      std::string c;
      if (cmd.is_string()) c = cmd.as_str();
      else for (const Value& x : cmd.items()) c += (c.empty() ? "" : " ") + x.as_str();
      term.styled(ansi::cyan, "    $ " + c + "\n");
      shown = true;
    }
    for (const Value& item : call["content"].items()) {
      if (item["type"].as_str() != "diff") continue;
      shown = true;
      term.styled(ansi::bold, "    " + item["path"].as_str() + (item["oldText"].is_null() ? " (new file)" : "") + "\n");
      term.diff(line_diff(item["oldText"].as_str(), item["newText"].as_str()));
    }
    if (!shown && raw.is_object() && raw.size() > 0) {
      term.styled(ansi::dim, "    " + raw.dump() + "\n");
    }
  }

  // Runs on the main thread so Ctrl-C reaches the prompt.
  void ask_permission(const Value& id, const Value& p, bool auto_allow) {
    Value call;
    {
      std::lock_guard<std::mutex> g(mu);
      end_stream();
      call = tool_info[p["toolCall"]["toolCallId"].as_str()];
    }
    for (const auto& [k, v] : p["toolCall"].members())
      if (!v.is_null()) call.set(k, v);
    const Value& opts = p["options"];
    auto choose_kind = [&](const char* kind) -> bool {
      for (size_t i = 0; i < opts.size(); ++i)
        if (opts.at(i)["kind"].as_str() == kind) {
          peer.respond(id, Value(Object{{"outcome", Value(Object{{"outcome", "selected"}, {"optionId", opts.at(i)["optionId"]}})}}));
          return true;
        }
      return false;
    };
    auto cancelled = [&] { peer.respond(id, Value(Object{{"outcome", Value(Object{{"outcome", "cancelled"}})}})); };
    std::string title = call["title"].as_str();
    if (auto_allow) {
      term.styled(ansi::dim, "  auto-allowed (-y): " + title + "\n");
      if (!choose_kind("allow_once") && !choose_kind("allow_always")) cancelled();
      return;
    }
    term.styled(ansi::yellow, "  allow " + (title.empty() ? std::string("this action") : title) + "?\n");
    show_details(call);
    if (!can_ask_user()) {
      term.styled(ansi::yellow, "  rejected: approval needs a terminal (stdin is not a TTY); pass -y to allow\n");
      if (!choose_kind("reject_once")) cancelled();
      return;
    }
    discard_pending_input();
    std::string menu = "  ";
    for (size_t i = 0; i < opts.size(); ++i) menu += "[" + std::to_string(i + 1) + "] " + opts.at(i)["name"].as_str() + "  ";
    for (;;) {
      term.styled(ansi::dim, menu + "› ");
      std::string ans;
      ReadResult r = read_line(ans);
      term.mark_line_start();
      if (r != ReadResult::Line) {
        term.out("\n");
        if (r == ReadResult::Interrupted) g_cancel = true;
        return cancelled();
      }
      if (ans.find_first_not_of(" \t") == std::string::npos) continue;  // Enter alone never approves
      size_t pick = 0;
      if (std::isdigit(static_cast<unsigned char>(ans[0]))) {
        pick = static_cast<size_t>(std::atoi(ans.c_str()));
      } else {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ans[0])));
        for (size_t i = 0; i < opts.size() && !pick; ++i) {
          const std::string& k = opts.at(i)["kind"].as_str();
          if ((c == 'y' && k == "allow_once") || (c == 'a' && k == "allow_always") || (c == 'n' && k == "reject_once"))
            pick = i + 1;
        }
      }
      if (pick < 1 || pick > opts.size()) continue;
      peer.respond(id, Value(Object{{"outcome", Value(Object{{"outcome", "selected"},
                                                             {"optionId", opts.at(pick - 1)["optionId"]}})}}));
      return;
    }
  }

  bool auto_allow = false;  // -y
  bool cancelling = false;  // the turn has been cancelled, so nothing more may be approved
  Composer* composer = nullptr;

  // Drains queued permission requests; returns true if any were handled.

  bool pump() {
    std::pair<Value, Value> item;
    {
      std::lock_guard<std::mutex> g(mu);
      if (permissions.empty()) return false;
      item = std::move(permissions.front());
      permissions.pop_front();
    }
    if (cancelling) {
      peer.respond(item.first, Value(Object{{"outcome", Value(Object{{"outcome", "cancelled"}})}}));
      return true;
    }
    // What is typed into the message box must not be an answer.
    const bool ask = composer && !auto_allow;
    if (ask) composer->close();
    ask_permission(item.first, item.second, auto_allow);
    if (ask) composer->open();
    return true;
  }
};

Value acp_mcp_servers(const std::vector<McpServerConfig>& servers, bool http_ok) {
  Array out;
  for (const auto& s : servers) {
    Array kv;
    if (s.type == "http") {
      if (!http_ok) continue;
      for (const auto& [k, v] : s.headers) kv.push_back(Value(Object{{"name", k}, {"value", v}}));
      out.push_back(Value(Object{{"type", "http"}, {"name", s.name}, {"url", s.url}, {"headers", Value(std::move(kv))}}));
    } else {
      std::string cmd = which(s.command);
      if (cmd.empty()) continue;
      Array args;
      for (const auto& a : s.args) args.push_back(a);
      for (const auto& [k, v] : s.env) kv.push_back(Value(Object{{"name", k}, {"value", v}}));
      out.push_back(Value(Object{{"name", s.name}, {"command", cmd}, {"args", Value(std::move(args))},
                                 {"env", Value(std::move(kv))}}));
    }
  }
  return Value(std::move(out));
}

int run_interactive(const std::vector<std::string>& argv, const EnvList& env) {
  // Shares our terminal (fds 0-2) and process group so the login flow can prompt.
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.keep_keys = true;
  spec.new_process_group = false;
  std::string err;
  pid_t pid = spawn_child(spec, err);
  if (pid < 0) {
    std::fprintf(stderr, "gx: %s\n", err.c_str());
    return 1;
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

}  // namespace

std::vector<AcpAgentSpec> acp_agents() {
  std::vector<AcpAgentSpec> out = {
      {"claude", "Claude Code",
       {{"claude-agent-acp"}, {"npx", "-y", "@agentclientprotocol/claude-agent-acp"}},
       {},
       "needs Node.js and a Claude login: npm i -g @agentclientprotocol/claude-agent-acp"},
      {"codex", "Codex",
       {{"codex-acp"}, {"npx", "-y", "@agentclientprotocol/codex-acp"}},
       {},
       "needs Node.js and a ChatGPT login: npm i -g @agentclientprotocol/codex-acp"},
      {"gemini", "Gemini CLI",
       {{"gemini", "--acp"}, {"npx", "-y", "@google/gemini-cli", "--acp"}},
       {},
       "needs Node.js: npm i -g @google/gemini-cli"},
      {"fx", "fx", {{"~/.local/bin/fx", "acp"}, {"fx", "acp"}}, {}, "install fx from fx.sh"},
      {"opencode", "OpenCode", {{"~/.opencode/bin/opencode", "acp"}, {"opencode", "acp"}}, {}, "install it from opencode.ai"},
      {"grok", "Grok", {{"~/.grok/bin/grok", "agent", "stdio"}, {"grok", "agent", "stdio"}}, {},
       "install the Grok CLI from x.ai, then run grok login"},
  };
  // Point the adapters at the user's own CLIs when they are installed.
  if (std::string c = which("claude"); !c.empty()) out[0].env.emplace_back("CLAUDE_CODE_EXECUTABLE", c);
  if (std::string c = which("codex"); !c.empty()) out[1].env.emplace_back("CODEX_PATH", c);
  const char* home = std::getenv("HOME");
  if (home) {
    add_user_agents(out, std::string(home) + "/.gx/agents.json");
    add_user_agents(out, std::string(home) + "/.gx-cli/agents.json");
  }
  return out;
}

int run_acp_client(const std::string& agent_id, const Config& cfg, const std::string& prompt,
                   const std::vector<McpServerConfig>& mcp_servers) {
  Term term(cfg.color);
  std::vector<AcpAgentSpec> agents = acp_agents();
  const AcpAgentSpec* spec = nullptr;
  for (const auto& a : agents)
    if (a.id == agent_id) spec = &a;
  if (!spec) {
    std::string ids;
    for (const auto& a : agents) ids += (ids.empty() ? "" : ", ") + a.id;
    std::fprintf(stderr, "gx: unknown agent \"%s\" (known: %s)\n", agent_id.c_str(), ids.c_str());
    return 2;
  }
  const std::vector<std::string>* launch = nullptr;
  for (const auto& l : spec->launches)
    if (!which(l[0]).empty()) {
      launch = &l;
      break;
    }
  if (!launch) {
    std::fprintf(stderr, "gx: can't start %s: %s\n", spec->label.c_str(), spec->install_hint.c_str());
    return 1;
  }

  std::string cwd = fs::current_path().string();
  std::string err;
  Process proc;
  std::vector<std::string> argv = *launch;
  argv[0] = expand_home(argv[0]);
  if (!spawn_process(argv, spec->env, cwd, proc, err, /*keep_keys=*/true)) {
    std::fprintf(stderr, "gx: %s\n", err.c_str());
    return 1;
  }
  auto tail = StderrTail::start(proc.err);
  RpcPeer peer(proc.out, proc.in);
  Client cl{term, peer, cwd};
  cl.auto_allow = cfg.yolo;
  peer.start([&](const Value& msg) {
    const std::string& m = msg["method"].as_str();
    const Value* id = msg.find("id");
    const Value& p = msg["params"];
    if (m == "session/update") {
      cl.render(p["update"]);
    } else if (!id) {
      return;
    } else if (m == "session/request_permission") {
      std::lock_guard<std::mutex> g(cl.mu);
      cl.permissions.emplace_back(*id, p);
    } else if (m == "fs/read_text_file" || m == "fs/write_text_file") {
      cl.serve_fs(*id, m, p);
    } else {
      peer.respond_error(*id, -32601, "gx does not support " + m);
    }
  });

  auto fail = [&](const std::string& what) {
    term.ensure_newline();
    term.styled(ansi::red, "error: " + what + "\n");
    if (std::string t = tail->text(8); !t.empty()) term.styled(ansi::dim, t + "\n");
    terminate_process(proc);
    return 1;
  };

  term.styled(ansi::dim, "starting " + spec->label + "…\n");
  RpcPeer::Reply init = peer.call(
      "initialize",
      Value(Object{{"protocolVersion", 1},
                   {"clientCapabilities", Value(Object{{"fs", Value(Object{{"readTextFile", true}, {"writeTextFile", true}})},
                                                       {"terminal", false},
                                                       {"auth", Value(Object{{"terminal", true}})}})},
                   {"clientInfo", Value(Object{{"name", "gx"}, {"title", "gx"}, {"version", GX_VERSION}})}}),
      180000, &g_cancel);
  if (!init.ok) return fail("initialize: " + (init.message.empty() ? std::string("no response") : init.message));
  bool mcp_http = init.result["agentCapabilities"]["mcpCapabilities"]["http"].as_bool(false);

  Value new_params(Object{{"cwd", cwd}, {"mcpServers", acp_mcp_servers(mcp_servers, mcp_http)}});
  RpcPeer::Reply sess = peer.call("session/new", new_params, 120000, &g_cancel);
  // Offers the agent's sign-in methods; returns "" on success, else why it failed.
  // Agents can report an expired login at session/new or only once a prompt runs.
  auto sign_in = [&](const std::string& why) -> std::string {
    const Value& methods = init.result["authMethods"];
    term.ensure_newline();
    if (methods.size() == 0) return spec->label + " needs authentication: " + why;
    term.styled(ansi::yellow, spec->label + " needs you to sign in (" + why + "):\n");
    for (size_t i = 0; i < methods.size(); ++i) {
      const Value& m = methods.at(i);
      term.out("  [" + std::to_string(i + 1) + "] " + m["name"].as_str());
      if (!m["description"].as_str().empty()) term.styled(ansi::dim, " — " + m["description"].as_str());
      term.out("\n");
    }
    term.styled(ansi::dim, "  › ");
    std::string ans;
    ReadResult rr = read_line(ans);
    term.mark_line_start();
    if (rr != ReadResult::Line) return "sign-in cancelled; run `gx -a " + spec->id + "` in a terminal to sign in";
    size_t pick = ans.empty() ? 1 : static_cast<size_t>(std::atoi(ans.c_str()));
    if (pick < 1 || pick > methods.size()) return "no sign-in method chosen";
    const Value& m = methods.at(pick - 1);
    if (m["type"].as_str() == "terminal") {
      std::vector<std::string> cmd;
      for (const auto& a : *launch)
        if (a != "acp" && a != "--acp" && a != "--experimental-acp") cmd.push_back(a);
      cmd[0] = expand_home(cmd[0]);
      for (const Value& a : m["args"].items()) cmd.push_back(a.as_str());
      EnvList env = spec->env;
      for (const auto& [k, v] : m["env"].members()) env.emplace_back(k, v.as_str());
      if (run_interactive(cmd, env) != 0) return "sign-in did not complete";
    } else {
      RpcPeer::Reply a = peer.call("authenticate", Value(Object{{"methodId", m["id"]}}), 600000, &g_cancel);
      if (!a.ok) return "authenticate: " + a.message;
    }
    term.styled(ansi::green, "signed in\n");
    return "";
  };

  if (!sess.ok && sess.code == -32000) {
    if (std::string e = sign_in(sess.message); !e.empty()) return fail(e);
    sess = peer.call("session/new", new_params, 120000, &g_cancel);
  }
  if (!sess.ok) return fail("session/new: " + sess.message);
  const std::string sid = sess.result["sessionId"].as_str();
  Value config_opts = sess.result["configOptions"];
  Value modes = sess.result["modes"];

  {
    const Value& info = init.result["agentInfo"];
    std::string head = spec->label;
    if (!info["version"].as_str().empty()) head += " " + info["version"].as_str();
    for (const Value& o : config_opts.items())
      if (o["category"].as_str() == "model") head += " · " + o["currentValue"].as_str();
    if (!modes["currentModeId"].as_str().empty()) head += " · mode " + modes["currentModeId"].as_str();
    term.styled(ansi::dim, head + " · " + cwd + "\n");
    if (prompt.empty()) term.styled(ansi::dim, "Ctrl-C cancels a turn · /mode, /model, /help · /exit quits\n\n");
  }

  Composer composer(term, [](const std::string& text) {
    const std::string name = text.substr(0, text.find_first_of(" \t\n"));
    return name == "/exit" || name == "/quit" || name == "/help" || name == "/mode" || name == "/model" ||
           name == "/undo" || name == "/redo" || name == "/restore";
  });
  if (prompt.empty()) cl.composer = &composer;  // also while it signs in, so it must be closed then

  // The agent makes its own changes, so files are saved only before and after each turn.
  Undo undo(cwd);
  std::string undo_problem, note;
  auto save_files = [&](const Undo::Mark& mark, std::set<std::string>* changed) {
    if (!cfg.undo) return;
    if (undo.is_first()) term.styled(ansi::dim, "saving a first copy of this project's files, so changes can be undone\n");
    std::string e;
    const bool ok = undo.save(mark, e, changed ? nullptr : &g_cancel, changed);
    if (!ok && !g_cancel && e != undo_problem) term.styled(ansi::yellow, "file changes can't be undone from here on: " + e + "\n");
    undo_problem = ok ? "" : e;
  };

  std::string last_stop = "error";
  std::function<void(const std::string&, bool)> run_prompt = [&](const std::string& text, bool retried) {
    save_files({"", "", "changes gx didn't make"}, nullptr);
    Array content;
    if (!note.empty()) content.push_back(Value(Object{{"type", "text"}, {"text", "[Note from gx, not the user: " + note + "]"}}));
    content.push_back(Value(Object{{"type", "text"}, {"text", text}}));
    int64_t id = peer.begin("session/prompt",
                            Value(Object{{"sessionId", sid}, {"prompt", Value(std::move(content))}}));
    bool sent_cancel = false, stopped = false;
    last_stop = "error";
    cl.cancelling = false;
    if (cl.composer) composer.open();
    RpcPeer::Reply r;
    for (;;) {
      while (cl.pump()) {
      }
      const bool cancel = g_cancel.exchange(false);
      stopped = stopped || cancel;
      // Agents can't take a message during a turn, so sending one now ends the turn.
      if ((cancel || composer.send_now) && !sent_cancel) {
        cl.cancelling = true;
        peer.notify("session/cancel", Value(Object{{"sessionId", sid}}));
        sent_cancel = true;
      }
      if (peer.wait(id, 50, r)) break;
    }
    composer.close();
    std::set<std::string> changed;
    save_files({Undo::new_turn(), text, spec->label}, &changed);
    const std::string& reason = r.result["stopReason"].as_str();
    const bool sign_in_again = !r.ok && r.code == -32000 && !retried;
    if (!sign_in_again && (stopped || !r.ok || (reason != "end_turn" && !(reason == "cancelled" && sent_cancel)))) composer.stopped();
    if (!r.ok && r.code == -32000 && !retried) {
      {
        std::lock_guard<std::mutex> g(cl.mu);
        cl.end_stream();
      }
      std::string e = sign_in(r.message);
      if (e.empty()) return run_prompt(text, true);
      term.styled(ansi::red, "error: " + e + "\n");
      return;
    }
    std::lock_guard<std::mutex> g(cl.mu);
    cl.end_stream();
    if (!r.ok) {
      term.styled(ansi::red, "error: " + r.message + "\n");
      return;
    }
    note.clear();
    const std::string& stop = r.result["stopReason"].as_str();
    last_stop = stop;
    if (stop != "end_turn") term.styled(ansi::yellow, "[" + stop + "]\n");
    if (cl.size > 0 || !cl.cost.empty()) {
      std::string line = "  context " + fmt_tokens(cl.used);
      if (cl.size > 0) line += " / " + fmt_tokens(cl.size);
      if (!cl.cost.empty()) line += " · " + cl.cost;
      term.styled(ansi::dim, line + "\n");
    }
    if (!changed.empty()) {
      term.styled(ansi::dim, "  " + std::to_string(changed.size()) + (changed.size() == 1 ? " file" : " files") + " changed · " +
                                 (prompt.empty() ? "/undo" : "gx undo") + " puts " + (changed.size() == 1 ? "it" : "them") + " back\n");
      undo.tidy();
    }
  };

  auto set_option = [&](const std::string& category, const std::string& value) {
    for (const Value& o : config_opts.items()) {
      if (o["category"].as_str() != category) continue;
      RpcPeer::Reply r = peer.call("session/set_config_option",
                                   Value(Object{{"sessionId", sid}, {"configId", o["id"]}, {"value", value}}), 30000);
      if (!r.ok) {
        term.styled(ansi::red, "error: " + r.message + "\n");
      } else {
        config_opts = r.result["configOptions"];
        term.styled(ansi::dim, category + ": " + value + "\n");
      }
      return true;
    }
    return false;
  };

  auto list_options = [&](const std::string& category) {
    for (const Value& o : config_opts.items()) {
      if (o["category"].as_str() != category) continue;
      for (const Value& v : o["options"].items()) {
        auto show = [&](const Value& x) {
          bool cur = x["value"].as_str() == o["currentValue"].as_str();
          term.out(std::string(cur ? "  * " : "    ") + x["value"].as_str() + "  ");
          term.styled(ansi::dim, x["name"].as_str() + "\n");
        };
        if (v.find("options")) for (const Value& x : v["options"].items()) show(x);
        else show(v);
      }
    }
  };

  if (!prompt.empty()) {
    run_prompt(prompt, false);
  } else {
    for (;;) {
      std::string input;
      ReadResult r = ReadResult::Line;
      if (composer.next(input) || composer.finish_draft(input, r)) {
        if (!input.empty() && r == ReadResult::Line) term.prompt(input);
      } else {
        term.styled(ansi::bold, "›");
        term.out(" ");
        r = read_prompt(input, term);
      }
      if (r == ReadResult::Eof) break;
      if (r == ReadResult::Interrupted) {
        term.out("\n");
        continue;
      }
      if (input.find_first_not_of(" \t\r\n") == std::string::npos) continue;
      if (peer.closed()) return fail(spec->label + " exited");
      if (input == "/exit" || input == "/quit") break;
      if (input == "/help") {
        term.out("gx commands: /undo  /redo  /restore [id]  /mode [id]  /model [id]  /exit — anything else is sent to " + spec->label + "\n");
        continue;
      }
      const std::string word = input.substr(0, input.find_first_of(" \t"));
      if (word == "/undo" || word == "/redo" || word == "/restore") {
        std::string arg = input.substr(word.size()), news;
        arg.erase(0, std::min(arg.size(), arg.find_first_not_of(" \t")));
        arg.erase(arg.find_last_not_of(" \t") + 1);
        undo_command(term, undo, word.substr(1), arg, true, news);
        if (!news.empty()) note += (note.empty() ? "" : " ") + news;
        continue;
      }
      if (input.rfind("/mode", 0) == 0 && (input.size() == 5 || input[5] == ' ')) {
        std::string m = input.size() > 6 ? input.substr(6) : "";
        if (m.empty()) {
          for (const Value& x : modes["availableModes"].items())
            term.out(std::string(x["id"].as_str() == modes["currentModeId"].as_str() ? "  * " : "    ") +
                     x["id"].as_str() + "\n");
        } else {
          RpcPeer::Reply rr = peer.call("session/set_mode", Value(Object{{"sessionId", sid}, {"modeId", m}}), 30000);
          if (rr.ok) modes.set("currentModeId", m);
          term.styled(rr.ok ? ansi::dim : ansi::red, rr.ok ? "mode: " + m + "\n" : "error: " + rr.message + "\n");
        }
        continue;
      }
      if (input.rfind("/model", 0) == 0 && (input.size() == 6 || input[6] == ' ')) {
        std::string m = input.size() > 7 ? input.substr(7) : "";
        if (m.empty()) list_options("model");
        else if (!set_option("model", m)) term.styled(ansi::yellow, spec->label + " does not offer model selection\n");
        continue;
      }
      run_prompt(input, false);
      term.out("\n");
    }
    for (std::string unsent; composer.next(unsent);) term.styled(ansi::yellow, "not sent: " + unsent + "\n");
  }
  terminate_process(proc);
  return prompt.empty() ? 0 : exit_code(last_stop);
}

}  // namespace ax
