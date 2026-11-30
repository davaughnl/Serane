#include "agent.hpp"

#include <sys/utsname.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <thread>

#include "mcp.hpp"

namespace ax {

std::atomic<bool> g_cancel{false};

namespace {

using json::Array;
using json::Object;
using json::Value;

std::string system_prompt(const std::string& cwd) {
  utsname u{};
  uname(&u);
  char date[32];
  std::time_t t = std::time(nullptr);
  std::strftime(date, sizeof date, "%Y-%m-%d", std::localtime(&t));
  return std::string(
             "You are ax, a fast, minimal coding agent. You help with software engineering tasks in "
             "the user's working directory using the tools provided.\n\n"
             "Working style:\n"
             "- Explore before changing things: search with bash (rg, grep, find, ls) and read the "
             "relevant files.\n"
             "- Use edit_file for targeted changes to existing files and write_file for new files.\n"
             "- When you change code, check it (build, run tests, or run the program) if you can.\n"
             "- Keep going until the task is done, then reply with a short summary of what changed and "
             "anything left unverified.\n"
             "- Commands run without stdin or a TTY. Do not start interactive programs.\n"
             "- Do not run destructive commands (rm -rf, git reset --hard, force pushes) unless the user "
             "asked for them.\n"
             "- Tool results may end with [ax] notes from the harness: syntax checks after edits, files that "
             "changed while a command ran (not necessarily because of it), files that changed since you "
             "read them, and repeated failures. Use them as hints about where to look. They skip ignored "
             "files, and a syntax check does not replace a build or tests.\n"
             "- Tools named mcp__<server>__<tool> come from MCP servers the user configured.\n"
             "- Be concise. Use plain text or light Markdown.\n\n"
             "Environment:\n- Working directory: ") +
         cwd + "\n- Platform: " + u.sysname + " " + u.machine + "\n- Date: " + date + "\n";
}

bool retryable(long status) { return status == 408 || status == 409 || status == 429 || status >= 500; }

std::string api_error_text(const std::string& body) {
  Value v;
  if (json::try_parse(body, v)) {
    const Value& e = v["error"];
    if (e.is_object()) return e["type"].as_str() + ": " + e["message"].as_str();
  }
  return body.substr(0, 500);
}

}  // namespace

Agent::Agent(Config cfg, Frontend* frontend, McpManager* mcp, std::atomic<bool>* cancel)
    : cfg_(std::move(cfg)), fe_(frontend), mcp_(mcp), cancel_(cancel) {
  if (cfg_.cwd.empty()) cfg_.cwd = std::filesystem::current_path().string();
  feedback_ = Feedback(cfg_.cwd);
  system_ = Value(Array{Value(Object{{"type", "text"}, {"text", system_prompt(cfg_.cwd)}})});
}

void Agent::clear() {
  messages_.clear();
  feedback_.clear();
  on_demand_used_ = false;
}

bool Agent::compact() {
  if (messages_.empty()) return true;
  cancel_->store(false);
  StreamAccumulator acc{StreamCallbacks{}};
  if (!request(acc, true)) return false;
  bool ok = acc.stop_reason == "compaction";
  for (const Value& b : acc.blocks)
    if (b["type"].as_str() == "compaction" && b["content"].is_null()) ok = false;
  if (!ok) {
    fe_->notice(Frontend::Level::Warn, "compaction did not produce a summary (stop reason: " + acc.stop_reason + ")");
    return false;
  }
  // The summary replaces everything it covered and goes first, exactly as returned.
  messages_.clear();
  messages_.push_back(Value(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}}));
  on_demand_used_ = true;
  context_tokens_ = 0;
  return true;
}

std::string Agent::build_body(bool compact_now) {
  if (!tools_ready_) {
    Array defs = tool_definitions().items();
    if (mcp_)
      for (Value& d : mcp_->tool_definitions()) defs.push_back(std::move(d));
    tools_ = Value(std::move(defs));
    tools_ready_ = true;
  }
  Object body{
      {"model", cfg_.model},
      {"max_tokens", cfg_.max_tokens},
      {"stream", true},
      // Automatic prompt caching: the whole prefix is reused across turns.
      {"cache_control", Value(Object{{"type", "ephemeral"}})},
      {"thinking", Value(Object{{"type", "adaptive"},
                                {"display", cfg_.show_thinking ? "summarized" : "omitted"}})},
      {"output_config", Value(Object{{"effort", cfg_.effort}})},
      {"system", system_},
      {"tools", tools_},
  };
  if (fallbacks()) body.emplace_back("fallbacks", "default");
  if (compact_now) {
    // On-demand compaction cannot be combined with context_management.
    body.emplace_back("compaction", Value(Object{{"type", "summarize"}}));
  } else if (cfg_.auto_compact) {
    // Threshold compaction: the server summarizes older turns past ~150K input tokens.
    body.emplace_back("context_management",
                      Value(Object{{"edits", Value(Array{Value(Object{{"type", "compact_20260112"}})})}}));
  }
  std::string s;
  s.reserve(64 * 1024);
  Value(std::move(body)).dump_to(s);
  s.pop_back();  // splice the history in without copying it into a temporary
  s += ",\"messages\":[";
  for (size_t i = 0; i < messages_.size(); ++i) {
    if (i) s.push_back(',');
    messages_[i].dump_to(s);
  }
  s += "]}";
  return s;
}

bool Agent::request(StreamAccumulator& acc, bool compact_now) {
  std::vector<std::string> headers = {
      "content-type: application/json",
      "accept: text/event-stream",
      "anthropic-version: 2026-10-21",
  };
  std::string betas;
  auto add_beta = [&betas](const char* b) { betas += betas.empty() ? b : std::string(",") + b; };
  if (fallbacks()) add_beta("server-side-fallback-2026-07-01");
  if (cfg_.auto_compact) add_beta("compact-2026-01-12");
  if (compact_now || on_demand_used_) add_beta("compact-2026-09-04");
  if (!cfg_.api_key.empty()) {
    headers.push_back("x-api-key: " + cfg_.api_key);
  } else {
    headers.push_back("authorization: Bearer " + cfg_.auth_token);
    add_beta("oauth-2025-04-20");
  }
  if (!betas.empty()) headers.push_back("anthropic-beta: " + betas);

  const std::string body = build_body(compact_now);
  const std::string url = cfg_.base_url + "/v1/messages";
  StreamCallbacks cbs = {
      [this](const Value& b) { fe_->block_start(b["type"].as_str()); },
      [this](std::string_view kind, std::string_view text) {
        if (kind == "text") fe_->text_delta(text);
        else fe_->thinking_delta(text);
      },
      [this](const Value& b) { fe_->block_stop(b); },
  };

  constexpr int kMaxAttempts = 5;
  for (int attempt = 1;; ++attempt) {
    acc = StreamAccumulator(cbs);
    SseParser sse([&acc](std::string_view ev, std::string_view data) { acc.handle(ev, data); });
    HttpResult r = http_.post_stream(url, headers, body, [&sse](std::string_view d) { sse.feed(d); }, *cancel_);

    if (r.aborted) return false;
    std::string problem;
    bool can_retry = false;
    if (!r.error.empty()) {
      problem = "network error: " + r.error;
      can_retry = true;
    } else if (r.status < 200 || r.status >= 300) {
      problem = "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
      can_retry = retryable(r.status);
      if (r.status == 400 && r.error_body.find("prompt is too long") != std::string::npos)
        problem += " — the conversation no longer fits the context window; run /compact to summarize it, "
                   "or /clear to start over";
    } else if (!acc.error_type.empty()) {
      problem = acc.error_type + ": " + acc.error_message;
      can_retry = acc.error_type == "overloaded_error" || acc.error_type == "api_error" ||
                  acc.error_type == "rate_limit_error";
    } else if (!acc.done) {
      problem = "stream ended early";
      can_retry = true;
    } else {
      return true;
    }

    // Only retry when nothing was shown yet, so output is never duplicated.
    if (!can_retry || acc.got_content || attempt >= kMaxAttempts) {
      fe_->notice(Frontend::Level::Error, problem);
      return false;
    }
    double wait = r.retry_after > 0 ? r.retry_after : (1 << (attempt - 1));
    if (wait > 60) wait = 60;
    char msg[200];
    std::snprintf(msg, sizeof msg, "%s; retrying in %.0fs (%d/%d)", problem.substr(0, 120).c_str(), wait, attempt,
                  kMaxAttempts - 1);
    fe_->notice(Frontend::Level::Info, msg);
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long>(wait * 1000));
    while (std::chrono::steady_clock::now() < end) {
      if (cancel_->load()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
}

// Haiku has no server-side refusal fallback.
bool Agent::fallbacks() const { return cfg_.fallbacks && cfg_.model.find("haiku") == std::string::npos; }

bool Agent::needs_approval(const std::string& name, const json::Value& input) const {
  if (cfg_.yolo) return false;
  for (const auto& key : always_allow_)
    if (always_covers(key, name, input)) return false;
  if (name == "bash") return !can_auto_run(input["command"].as_str(), cfg_.cwd);
  if (is_builtin_tool(name)) return tool_needs_approval(name);
  if (mcp_)
    if (const McpTool* t = mcp_->find(name)) return !t->read_only;
  return true;
}

ToolResult Agent::execute(const std::string& name, const json::Value& input) {
  if (is_builtin_tool(name)) {
    if (!cfg_.feedback) return run_tool(name, input, ToolContext{cfg_.cwd, cancel_});
    feedback_.before(name, input);
    ToolResult res = run_tool(name, input, ToolContext{cfg_.cwd, cancel_});
    feedback_.after(name, input, res, cancel_);
    return res;
  }
  if (mcp_ && mcp_->has_tool(name)) return mcp_->call(name, input, *cancel_);
  return {"unknown tool: " + name, true, Value()};
}

std::string Agent::run_turn(const std::string& text) {
  return run_turn(Array{Value(Object{{"type", "text"}, {"text", text}})});
}

std::string Agent::run_turn(json::Array user_content) {
  const size_t rollback = messages_.size();
  messages_.push_back(Value(Object{{"role", "user"}, {"content", Value(std::move(user_content))}}));

  auto t0 = std::chrono::steady_clock::now();
  TurnStats stats;
  stats.stop_reason = "end_turn";
  StreamAccumulator acc{StreamCallbacks{}};
  cancel_->store(false);

  for (;;) {
    if (!request(acc)) {
      stats.stop_reason = cancel_->load() ? "cancelled" : "error";
      break;
    }
    stats.usage.input += acc.usage.input;
    stats.usage.output += acc.usage.output;
    stats.usage.cache_read += acc.usage.cache_read;
    stats.usage.cache_write += acc.usage.cache_write;
    context_tokens_ = acc.usage.input + acc.usage.cache_read + acc.usage.cache_write + acc.usage.output;

    if (acc.stop_reason == "refusal") {
      // A refusal can cut a tool call off mid-input; drop the whole turn so
      // the history stays valid for the next request.
      messages_.resize(rollback);
      fe_->notice(Frontend::Level::Warn, "The model declined this request; it was removed from the conversation.");
      stats.stop_reason = "refusal";
      break;
    }

    messages_.push_back(Value(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}}));
    if (acc.stop_reason == "pause_turn") continue;

    std::vector<size_t> tool_idx;
    for (size_t i = 0; i < acc.blocks.size(); ++i)
      if (acc.blocks[i]["type"].as_str() == "tool_use") tool_idx.push_back(i);
    if (tool_idx.empty()) {
      if (acc.stop_reason == "max_tokens") stats.stop_reason = "max_tokens";
      break;
    }

    Array results;
    bool stop = false;
    for (size_t i : tool_idx) {
      const Value& b = acc.blocks[i];
      const std::string& id = b["id"].as_str();
      const std::string& name = b["name"].as_str();
      const Value& input = b["input"];
      ToolResult res;
      fe_->tool_start(id, name, input);

      if (stop) {
        res = {"Not run: the user interrupted or declined an earlier tool call.", true, Value()};
      } else if (acc.stop_reason == "max_tokens") {
        res = {"Not run: the response hit max_tokens, so this input may be truncated. Retry with a smaller "
               "input (for example, write the file in parts).",
               true, Value()};
      } else if (auto it = acc.input_errors.find(i); it != acc.input_errors.end()) {
        res = {"Not run: the tool input was not valid JSON (" + it->second + "). Retry the call.", true, Value()};
      } else {
        bool allowed = true;
        std::string feedback;
        if (needs_approval(name, input)) {
          Frontend::Approval a = fe_->approve(id, name, input, feedback);
          if (a == Frontend::Approval::AllowAlways) {
            std::string key = always_key(name, input);
            if (!key.empty()) always_allow_.insert(key);
          }
          allowed = a != Frontend::Approval::Deny;
        }
        if (cancel_->load()) {
          res = {"Not run: the user interrupted.", true, Value()};
          stop = true;
        } else if (!allowed) {
          res = {feedback.empty() ? "The user denied this tool call." : "The user denied this tool call and said: " + feedback,
                 true, Value()};
          if (feedback.empty()) stop = true;  // a plain "no" hands control back
        } else {
          fe_->tool_running(id);
          res = execute(name, input);
          if (cancel_->load()) stop = true;
        }
      }
      fe_->tool_end(id, name, input, res);

      Object r{{"type", "tool_result"}, {"tool_use_id", id}};
      if (res.content.is_array() && res.content.size() > 0) r.emplace_back("content", res.content);
      else r.emplace_back("content", res.text.empty() ? std::string("(empty)") : res.text);
      if (res.is_error) r.emplace_back("is_error", true);
      results.push_back(Value(std::move(r)));
    }
    messages_.push_back(Value(Object{{"role", "user"}, {"content", Value(std::move(results))}}));
    if (stop) {
      stats.stop_reason = cancel_->load() ? "cancelled" : "end_turn";
      break;
    }
  }

  totals_.input += stats.usage.input;
  totals_.output += stats.usage.output;
  totals_.cache_read += stats.usage.cache_read;
  totals_.cache_write += stats.usage.cache_write;
  stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  fe_->turn_end(stats);
  return stats.stop_reason;
}

}  // namespace ax
