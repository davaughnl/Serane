// Model requests: building the body, sending it with retries, and recording usage.
#include "agent.hpp"
#include "image_context.hpp"
#include "agent_internal.hpp"

#include <cmath>

#include <fcntl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <random>
#include <thread>

#include "calls.hpp"
#include "fold.hpp"
#include "mcp.hpp"
#include "mcp_catalog.hpp"
#include "responses.hpp"
#include "completions.hpp"
#include "provider.hpp"
#include "task_group.hpp"
#include "term_ui.hpp"
#include "shell_policy.hpp"
#include "tags.hpp"

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;

bool retryable(long status) { return status == 408 || status == 409 || status == 429 || status >= 500; }

// Errors that the same request will keep getting, whatever the HTTP status, or that it shouldn't be sent again
// for: request_outcome_unknown (Lyber) means the request may have run and been charged.
bool used_up(const std::string& text) {
  for (const char* code : {"insufficient_quota", "subscription_sharing_usage_limit_exceeded", "request_outcome_unknown"})
    if (text.find(code) != std::string::npos) return true;
  return false;
}

// There is no one error code for this, so go by how providers word it.
bool says_too_long(const std::string& text) {
  for (const char* part : {"prompt is too long", "context_length_exceeded", "context window", "maximum context length",
                           "maximum prompt length"})
    if (text.find(part) != std::string::npos) return true;
  return false;
}

}  // namespace

std::string Agent::retention() const {
  const CacheInfo& c = info_.cache;
  if (cfg_.cache_retention == "none") return "none";
  if (cfg_.cache_retention == "long" && long_cache_ && *c.long_value) return "long";
  return "short";
}

void Agent::save_settings() {
  save(Value(Object{{"type", "settings"}, {"model", cfg_.model}, {"effort", cfg_.effort}}), true);
}

std::string Agent::request_effort() const {
  return info_.effort_updates && !base_effort_.empty() ? base_effort_ : cfg_.effort;
}

void Agent::mark_effort(Value& prompt) {
  if (!info_.effort_updates || base_effort_.empty()) return;
  std::string now = base_effort_;
  for (size_t i = messages_.size(); i-- > 0;)
    if (const Value* e = messages_[i].find("effort")) {
      now = e->as_str();
      break;
    }
  // Kept in the history, so every later request sends the same messages and the cache keeps matching.
  if (now != cfg_.effort) prompt.set("effort", cfg_.effort);
}

void Agent::append_messages(std::string& s, size_t count) const {
  ImageContext context(messages_, count);
  for (size_t i = 0; i < count; ++i) {
    if (i) s.push_back(',');
    const Value& m = context[i];
    const Value* effort = m.find("effort");
    if (!effort) {
      m.dump_to(s);
      continue;
    }
    if (info_.effort_updates) {  // otherwise the model doesn't take it, and gets the request's effort
      Value(Object{{"role", "system"}, {"content", Value(Array{})}, {"output_config", Value(Object{{"effort", *effort}})}})
          .dump_to(s);
      s.push_back(',');
    }
    Object rest;
    for (const auto& [k, v] : m.members())
      if (k != "effort") rest.emplace_back(k, v);
    Value(std::move(rest)).dump_to(s);
  }
}

bool Agent::wants_summaries() const {
  // Only OpenAI's own services are known to take this. Nobody watches a child agent think.
  return cfg_.show_thinking && cfg_.reasoning_summaries && !summaries_refused_ && !cfg_.policy && request_effort() != "default" &&
         (cfg_.provider == "openai" || cfg_.provider == "chatgpt");
}

std::string Agent::build_body(size_t count, bool compact_now, bool warm) {
  const CacheInfo& cache = info_.cache;
  const std::string kept = retention();
  const int configured_limit = configured_output_limit(cfg_.provider, cfg_.model, cfg_.max_tokens);
  const int output_limit = configured_limit ? configured_limit : cfg_.max_tokens;
  if (cfg_.api == Api::OpenAICompletions) {
    CompletionsRequest req{cfg_.model, request_effort(), output_limit, false, false, compact_now, cfg_.completions};
    if (const ProviderModel* model = find_provider_model(cfg_.provider, cfg_.model)) {
      req.reasoning = model->reasoning;
      req.images = model->images;
    }
    Value body = completions_body(req, system_.at(0)["text"].as_str(), tools_, messages_, count);
    if (cfg_.provider == "cerebras" && cfg_.model == "inkling-2-small") {
      if (!body.find("reasoning_effort")) body.set("reasoning_effort", "low");
      body.set("temperature", 1.0);
      body.set("top_p", 1.0);
    }
    return body.dump();
  }
  if (cfg_.api == Api::OpenAIResponses) {
    ResponsesRequest req{cfg_.model, request_effort(), session_, compact_now};
    if (kept == "none" || cache.style == CacheInfo::Style::OpenCode) req.cache_key.clear();  // OpenCode: see headers()
    req.custom_tools = info_.custom_tools;
    req.lite = info_.responses_lite;
    req.verbosity = info_.verbosity;
    req.summaries = wants_summaries() && !compact_now;
    switch (cache.style) {
      case CacheInfo::Style::OpenAIKey:
        if (kept == "long") req.extra.emplace_back("prompt_cache_retention", cache.long_value);
        break;
      case CacheInfo::Style::OpenAIOptions:
        // Explicit mode with no breakpoints caches nothing, and so writes nothing.
        if (kept == "none") req.extra.emplace_back("prompt_cache_options", Value(Object{{"mode", "explicit"}}));
        if (kept == "long") req.extra.emplace_back("prompt_cache_options", Value(Object{{"ttl", cache.long_value}}));
        break;
      case CacheInfo::Style::Vercel:
        // The gateway adds cache markers for providers that need them, such as Anthropic; others cache anyway.
        if (kept != "none") req.extra.emplace_back("caching", "auto");
        if (kept == "long") req.extra.emplace_back("cache_ttl", cache.long_value);
        break;
      default:
        break;
    }
    const std::string& instructions = system_.at(0)["text"].as_str();
    Value body = responses_body(req, instructions, tools_);
    if (configured_limit) body.set("max_output_tokens", output_limit);
    Array input;
    InputWriter writer(cfg_.model, req.custom_tools);
    ImageContext context(messages_, count);
    if (Value offered = tools_item(req, tools_); !offered.is_null()) input.push_back(std::move(offered));
    if (instructions_in_input(cfg_.model)) input.push_back(developer_item(instructions));
    for (size_t i = 0; i < count; ++i) {
      if (const Value* e = messages_[i].find("effort"); e && info_.effort_updates)
        input.push_back(Value(Object{{"type", "configuration_update"}, {"reasoning", Value(Object{{"effort", *e}})}}));
      writer.append(context[i], input);
    }
    if (compact_now) input.push_back(summary_request());
    body.set("input", Value(std::move(input)));
    return body.dump();
  }
  Object body{
      {"model", cfg_.model},
      // A warming request writes or reads the cache and stops: no output is billed. It can't be streamed.
      {"max_tokens", warm ? 0 : output_limit},
      {"stream", !warm},
  };
  // Automatic prompt caching: the whole prefix is reused across turns.
  if (kept != "none" && cfg_.messages.cache_control) {
    Object cc{{"type", "ephemeral"}};
    if (kept == "long") cc.emplace_back("ttl", cache.long_value);
    body.emplace_back("cache_control", Value(std::move(cc)));
  }
  if (cfg_.messages.thinking)
    body.emplace_back("thinking", Value(Object{{"type", "adaptive"}, {"display", cfg_.show_thinking ? "summarized" : "omitted"}}));
  if (cfg_.messages.effort) body.emplace_back("output_config", Value(Object{{"effort", request_effort()}}));
  body.emplace_back("system", system_);
  body.emplace_back("tools", tools_);
  if (fallbacks()) body.emplace_back("fallbacks", "default");
  if (compact_now) body.emplace_back("compaction", Value(Object{{"type", "summarize"}}));
  std::string s;
  s.reserve(64 * 1024);
  Value(std::move(body)).dump_to(s);
  s.pop_back();  // splice the history in without copying it into a temporary
  s += ",\"messages\":[";
  append_messages(s, count);
  s += "]}";
  return s;
}

bool Agent::headers(bool compact_now, const std::string& rejected_token, std::vector<std::string>& out, std::string& token,
                    std::string& error) {
  out = {"content-type: application/json", "accept: text/event-stream"};
  out.insert(out.end(), cfg_.provider_headers.begin(), cfg_.provider_headers.end());
  if (cfg_.get_token && !cfg_.get_token(token, error, rejected_token)) return false;
  if (cfg_.api != Api::AnthropicMessages) {
    const std::string key = cfg_.get_token ? token : cfg_.api_key;
    if (!key.empty()) out.push_back("authorization: Bearer " + key);
    // The server needn't send the tool definitions back with every response.
    if (cfg_.provider == "chatgpt") out.push_back("x-codex-exclude: tools");
    if (cfg_.provider == "chatgpt" && retention() != "none") {
      out.push_back("session-id: " + session_);
      out.push_back("x-client-request-id: " + session_);
    }
    if (info_.cache.style == CacheInfo::Style::OpenCode && retention() != "none")
      out.push_back("x-opencode-session: " + session_);
    // Keeps a conversation on the server, or the provider, that holds its cache.
    if (info_.cache.style == CacheInfo::Style::Vercel && retention() != "none")
      out.push_back("x-session-affinity: " + session_);
    return true;
  }
  out.push_back("anthropic-version: 2026-10-21");
  std::string betas;
  auto add_beta = [&betas](const char* b) { betas += betas.empty() ? b : std::string(",") + b; };
  if (fallbacks()) add_beta("server-side-fallback-2026-07-01");
  if (compact_now || starts_with_summary()) add_beta("compact-2026-09-04");
  if (info_.effort_updates) add_beta("mid-conversation-output-config-2026-07-01");
  if (!cfg_.api_key.empty()) {
    out.push_back("x-api-key: " + cfg_.api_key);
  } else if (!cfg_.auth_token.empty()) {
    out.push_back("authorization: Bearer " + cfg_.auth_token);
    add_beta("oauth-2025-04-20");
  }
  if (!betas.empty()) out.push_back("anthropic-beta: " + betas);
  return true;
}

bool Agent::request(StreamAccumulator& acc, size_t count, bool compact_now, Rejected& rejected) {
  stop_warming();
  rejected = {};
  interrupted_ = false;
  if (!prepare_tools()) return false;
  check_settings();
  std::string body;
  try { body = build_body(count, compact_now); }
  catch (const std::invalid_argument& e) { fe_->notice(Frontend::Level::Error, e.what()); return false; }
  const bool sent_long_cache = retention() == "long";
  const std::string url = cfg_.base_url + std::string(request_path(cfg_.api));
  std::string rejected_token;
  WritingProgress writing([this](const Writing& w) { fe_->tool_writing(w); });
  StreamCallbacks cbs = {
      [this](const Value& b) {
        if (b["type"].as_str() == "tool_use") timing_.mark(timing_.first_tool);
        if (cfg_.show_thinking || b["type"].as_str() != "thinking") fe_->block_start(b["type"].as_str());
      },
      [this](std::string_view kind, std::string_view text) {
        if (text.empty()) return;
        timing_.mark(timing_.first_delta);
        if (kind == "text") {
          timing_.mark(timing_.first_text);
          partial_ += text;
        }
        if (kind == "text") fe_->text_delta(text);
        else if (cfg_.show_thinking) fe_->thinking_delta(text);
      },
      [this](const Value& b) { if (cfg_.show_thinking || b["type"].as_str() != "thinking") fe_->block_stop(b); },
      [&writing](size_t block, const std::string& tool, bool raw, std::string_view text) { writing.feed(block, tool, raw, text); },
      wants_summaries(),
  };
  const bool own_summary = cfg_.api != Api::AnthropicMessages && compact_now;  // an ordinary reply, which isn't for the user
  if (own_summary) {
    cbs = {};
    fe_->block_start("compaction");
  }

  constexpr int kMaxAttempts = 5;
  Value parsed;  // the body, for the WebSocket, which sends it inside a message
  for (int attempt = 1;; ++attempt) {
    std::vector<std::string> hdrs;
    std::string token, sign_in_error;
    if (!headers(compact_now, rejected_token, hdrs, token, sign_in_error)) {
      fe_->notice(Frontend::Level::Error, sign_in_error);
      return false;
    }
    partial_.clear();
    acc = StreamAccumulator(cbs, cfg_.api);
    writing.reset();
    SseParser sse([&acc](std::string_view ev, std::string_view data) { acc.handle(ev, data); });
    const auto started = std::chrono::steady_clock::now();
    timing_ = {started};
    const std::atomic<bool>* interrupt = compact_now ? nullptr : fe_->send_now();
    HttpResult r;
    transport_ = "http";
    bool sent = false;
    if (cfg_.websocket && cfg_.api == Api::OpenAIResponses && !socket_.unsupported()) {
      if (parsed.is_null()) parsed = json::parse(body);
      r = socket_.stream(url, hdrs, parsed, [&acc](std::string_view type, std::string_view data) { acc.handle(type, data); },
                         *cancel_, interrupt);
      sent = !socket_.fell_back();
      if (sent) transport_ = socket_.last_was_incremental() ? "websocket-incremental" : "websocket";
    }
    if (!sent) r = http_.post_stream(url, hdrs, body, [&sse](std::string_view d) { sse.feed(d); }, *cancel_, 0, interrupt);
    if (r.error.empty() && !r.aborted && r.status >= 200 && r.status < 300) acc.finish();
    if (cfg_.provider == "cerebras" && acc.done && acc.error_type.empty() && acc.usage.output > 0 && acc.completion_seconds > 0) {
      const double rate = acc.usage.output / acc.completion_seconds;
      if (std::isfinite(rate)) generation_rate_sum_ += rate, ++generation_requests_;
    }
    if (acc.done && acc.error_type.empty()) request_started_ = started;  // a cache entry lasts from the start

    totals_ += acc.usage;  // even if it was cut off
    totals_ += acc.compaction_usage;
    {
      Usage used = acc.usage;
      used += acc.compaction_usage;
      ++requests_;
      const auto elapsed = std::chrono::steady_clock::now() - started;
      note_usage(used, compact_now, acc.done && acc.error_type.empty(), r.error.empty() ? r.status : 0,
                 body.size(), std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    }
    if (r.aborted && !(acc.done && acc.error_type.empty() && !cancel_->load())) {
      interrupted_ = !cancel_->load();
      return false;
    }
    if (acc.done && acc.error_type.empty()) {  // whatever happened to the connection after that
      if (own_summary) {
        // From here on, treat it like the Messages API's summaries.
        std::string text;
        for (const Value& b : acc.blocks)
          if (b["type"].as_str() == "text") text += b["text"].as_str();
        if (acc.stop_reason == "end_turn" && text.find_first_not_of(" \n") != std::string::npos) {
          text = "The earlier part of this conversation was replaced by this summary, written by the model:\n\n" + text;
          acc.blocks = {Value(Object{{"type", "compaction"}, {"content", tagged(kNoteTag, text)}})};
          acc.stop_reason = "compaction";
        }
        fe_->block_stop(Value(Object{{"type", "compaction"},
                                     {"content", acc.stop_reason == "compaction" ? Value("") : Value()}}));
      }
      return true;
    }
    std::string problem;
    bool can_retry = false;
    if (!r.error.empty()) {
      problem = "network error: " + r.error;
      can_retry = true;
    } else if (r.status < 200 || r.status >= 300) {
      problem = "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
      can_retry = retryable(r.status) && !used_up(r.error_body);
      if (r.status == 401 && cfg_.get_token && rejected_token.empty()) {
        rejected_token = token;  // get another one, once
        continue;
      }
      if (r.status == 400 && sent_long_cache &&
          (r.error_body.find("prompt_cache_retention") != std::string::npos ||
           r.error_body.find("prompt_cache_options") != std::string::npos || r.error_body.find("ttl") != std::string::npos)) {
        // Not every model or gateway takes it. Without it the cache still works, for less time.
        long_cache_ = false;
        body = build_body(count, compact_now);
        parsed = Value();
        fe_->notice(Frontend::Level::Info, "this model doesn't take the long prompt cache lifetime; using the default");
        continue;
      }
      if (r.status == 400 && wants_summaries() && r.error_body.find("reasoning.summary") != std::string::npos) {
        summaries_refused_ = true;  // OpenAI only gives them to verified organizations
        body = build_body(count, compact_now);
        parsed = Value();
        fe_->notice(Frontend::Level::Info, "OpenAI doesn't give this account reasoning summaries, so the model's thinking isn't shown");
        continue;
      }
      if (r.status == 400 || r.status == 413) {
        rejected.problem = problem;
        rejected.too_long = r.status == 413 || says_too_long(r.error_body);
        if (rejected.too_long) learn_window(r.error_body);
        return false;
      }
    } else if (!acc.error_type.empty()) {
      problem = acc.error_type + ": " + acc.error_message;
      can_retry = acc.error_type == "overloaded_error" || acc.error_type == "api_error" ||
                  acc.error_type == "rate_limit_error" || acc.error_type == "server_error" ||
                  acc.error_type == "rate_limit_exceeded" || acc.error_type == "subscription_sharing_usage_unavailable" ||
                  acc.error_type == "subscription_sharing_user_unavailable";
      if (cfg_.api != Api::AnthropicMessages && (says_too_long(problem) || acc.error_type == "invalid_prompt")) {
        if (acc.got_content) fe_->reply_discarded();
        rejected = {problem, says_too_long(problem)};
        if (rejected.too_long) learn_window(problem);
        return false;
      }
    } else {
      problem = "stream ended early";
      can_retry = true;
    }

    if (problem.find("subscription_sharing_usage_limit_exceeded") != std::string::npos)
      problem += " (manage usage: https://chatgpt.com/settings/usage)";
    if (!can_retry || attempt >= kMaxAttempts) {
      fe_->notice(Frontend::Level::Error, problem);
      return false;
    }
    // No tool runs until the whole reply is in, so it is safe to start over.
    if (acc.got_content) fe_->reply_discarded();
    double wait = r.retry_after > 0 ? r.retry_after : (1 << (attempt - 1));
    if (wait > 60) wait = 60;
    char msg[200];
    std::snprintf(msg, sizeof msg, "%s; retrying in %.0fs (%d/%d)", problem.substr(0, 120).c_str(), wait, attempt,
                  kMaxAttempts - 1);
    fe_->notice(Frontend::Level::Info, msg);
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long>(wait * 1000));
    while (std::chrono::steady_clock::now() < end) {
      if (cancel_->load()) return false;
      if (!compact_now && send_now()) {
        partial_.clear();  // the user was told to ignore it
        interrupted_ = true;
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
}

void Agent::log_usage(const Usage& u, const char* kind, bool ok, long status, size_t bytes, int64_t elapsed_ms) {
  const int64_t prompt = u.input + u.cache_read + u.cache_write;
  const std::optional<double> cost = request_cost(info_, u, retention() == "long");  // list prices
  if (prompt || u.output) ++(cost ? priced_requests_ : unpriced_requests_);
  if (cost) cost_ += *cost;
  if (cfg_.usage_log.empty() || (!prompt && !u.output && ok)) return;
  // Numbers only, never content: so that where the tokens went can be worked out afterwards.
  Value line(Object{{"time", static_cast<double>(std::time(nullptr))},
                    {"session", session_},
                    {"provider", cfg_.provider},
                    {"model", cfg_.model},
                    {"effort", cfg_.effort},
                    {"kind", kind},
                    {"ok", ok},
                    {"request_bytes", bytes},
                    {"elapsed_ms", elapsed_ms},
                    {"cache_retention", retention()},
                    {"tool_previews", cfg_.tool_previews},
                    {"feedback", cfg_.feedback},
                    {"woken", woken_},
                    {"feedback_ms", feedback_.metrics().elapsed_ms + feedback_.metrics().observation_ms},
                    {"feedback_check_ms", feedback_.metrics().elapsed_ms},
                    {"feedback_checks", feedback_.metrics().checks},
                    {"feedback_skipped", feedback_.metrics().skipped},
                    {"feedback_timed_out", feedback_.metrics().timed_out},
                    {"watch", cfg_.feedback && cfg_.watch},
                    {"full_snapshots", feedback_.metrics().full_snapshots},
                    {"incremental_snapshots", feedback_.metrics().incremental_snapshots},
                    {"watch_fallbacks", feedback_.metrics().watch_fallbacks},
                    {"tool_ms", tool_ms_},
                    {"parallel_reads", parallel_reads_},
                    {"tool_attempts", tool_attempts_},
                    {"tool_executions", tool_executions_},
                    {"input", u.input},
                    {"cache_read", u.cache_read},
                    {"cache_write", u.cache_write},
                    {"output", u.output},
                    {"reasoning", u.reasoning}});
  if (std::string_view(kind) == "reply") {
    if (timing_.first_delta >= 0) line.set("first_delta_ms", timing_.first_delta);
    if (timing_.first_text >= 0) line.set("first_text_ms", timing_.first_text);
    if (timing_.first_tool >= 0) line.set("first_tool_ms", timing_.first_tool);
    line.set("transport", transport_);
  }
  if (!ok && status) line.set("status", static_cast<double>(status));
  if (cost) line.set("cost_usd", *cost);
  if (!cfg_.role.empty()) line.set("role", cfg_.role);
  std::string text = line.dump();
  text += '\n';
  const int fd = open(cfg_.usage_log.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
  if (fd >= 0) {
    const ssize_t n = write(fd, text.data(), text.size());  // one write, so lines from several agents don't mix
    (void)n;
    close(fd);
  }
}

void Agent::note_usage(const Usage& u, bool compact_now, bool ok, long status, size_t bytes, int64_t elapsed_ms) {
  const auto now = std::chrono::steady_clock::now();
  const int64_t prompt = u.input + u.cache_read + u.cache_write;
  log_usage(u, compact_now ? "summary" : "reply", ok, status, bytes, elapsed_ms);
  if (ok && !compact_now) last_prompt_ = prompt;
  if (!ok || prompt == 0) return;  // says nothing about the cache

  // Each request repeats the one before it and adds to the end, so nearly all of its prompt should come
  // from the cache. Caches last a few minutes (5 for Anthropic's default, 5 to 10 for OpenAI's in-memory
  // one), and short prompts aren't cached at all, so only check what should certainly have been there.
  constexpr int64_t kMinChecked = 8192;
  constexpr auto kCacheLife = std::chrono::minutes(5);
  const int64_t expected = std::min(cache_base_, prompt);
  if (!compact_now && !cache_warned_ && expected >= kMinChecked && now - cache_time_ < kCacheLife &&
      u.cache_read < expected / 2) {
    cache_warned_ = true;
    fe_->notice(Frontend::Level::Warn, "prompt cache missed: " + fmt_tokens(u.cache_read) + " of " + fmt_tokens(prompt) +
                                           " input tokens came from the cache, where about " + fmt_tokens(expected) +
                                           " were expected; the rest is billed at the full rate");
  }
  cache_base_ = prompt;
  cache_time_ = now;
}

void Agent::check_settings() {
  if (info_model_ != cfg_.model) {  // another model: what was learned, and the effort, were the other one's
    info_ = configured_model_info(cfg_.provider, cfg_.model);
    info_model_ = cfg_.model;
    window_ = cfg_.context_window > 0 ? cfg_.context_window : info_.context_window;
    long_cache_ = true;
    compact_at_ = compact_threshold();
    base_effort_.clear();
  }
  if (base_effort_.empty()) base_effort_ = cfg_.effort;
  const std::string effort = request_effort();
  if (cache_model_ == cfg_.model && cache_effort_ == effort) return;
  if (!cache_model_.empty()) {
    // Providers cache a prefix for one model and one set of request settings.
    if (cache_base_ >= 8192)
      fe_->notice(Frontend::Level::Warn,
                  std::string(cache_model_ != cfg_.model ? "the model" : "the effort") +
                      " changed, so the next request can't reuse the prompt cache: about " + fmt_tokens(cache_base_) +
                      " tokens of context will be billed at the full rate once");
    cache_base_ = 0;
  }
  cache_model_ = cfg_.model;
  cache_effort_ = effort;
}

bool Agent::send(StreamAccumulator& acc, bool compact_now, Rejected& rejected) {
  if (request(acc, messages_.size(), compact_now, rejected)) return true;
  if (rejected.problem.empty()) return false;
  if (rejected.too_long && !compact_now && cfg_.auto_compact && compact_earlier()) return send(acc, false, rejected);
  if (cancel_->load()) {
    rejected = {};
    return false;
  }

  // The API has accepted everything up to its last reply, so a tool result after it may be to blame, and
  // would block every later request. Changing one is safe: no thinking depends on it yet. Try without
  // the most likely one, then without any. If that doesn't help, the cause is something else: put them back.
  const size_t from = unaccepted();
  std::vector<Value*> results, suspects;
  // Where the API counts a message: effort changes go before their prompts as messages of their own.
  size_t shift = 0;
  const bool shifted = cfg_.api == Api::AnthropicMessages && info_.effort_updates;
  for (size_t i = 0; shifted && i < from; ++i) shift += messages_[i].find("effort") ? 1 : 0;
  for (size_t i = from; i < messages_.size(); ++i) {
    if (shifted && messages_[i].find("effort")) ++shift;
    Value* content = messages_[i].find("content");
    if (!content || !content->is_array()) continue;
    for (size_t k = 0; k < content->size(); ++k) {
      Value& b = content->items_mut()[k];
      if (b["type"].as_str() != "tool_result") continue;
      results.push_back(&b);
      const std::string where = "messages." + std::to_string(i + shift) + ".content." + std::to_string(k);
      const size_t pos = rejected.problem.find(where);
      const size_t end = pos + where.size();
      if (pos != std::string::npos && (end >= rejected.problem.size() || rejected.problem[end] < '0' || rejected.problem[end] > '9'))
        suspects.push_back(&b);
    }
  }
  if (!results.empty() && suspects.empty()) {
    if (rejected.too_long) {
      suspects.push_back(*std::max_element(results.begin(), results.end(), [](Value* x, Value* y) {
        return (*x)["content"].dump().size() < (*y)["content"].dump().size();
      }));
    } else {
      for (Value* b : results)
        if ((*b)["content"].is_array()) suspects.push_back(b);  // images and the like
    }
  }
  std::vector<std::vector<Value*>> attempts;
  if (!suspects.empty()) attempts.push_back(suspects);
  if (suspects.size() != results.size()) attempts.push_back(results);

  std::vector<Value> originals;
  for (Value* b : results) originals.push_back(*b);
  bool ok = false;
  Rejected again;
  for (size_t n = 0; n < attempts.size() && !ok; ++n) {
    for (Value* b : attempts[n]) {
      b->set("content", "[pikachu: this call may have run, but the API didn't accept its result (" + rejected.problem.substr(0, 300) +
                            "). Check what it did before running it again, and ask for less output.]");
      b->set("is_error", true);
    }
    ok = request(acc, messages_.size(), compact_now, again);
    if (!ok && again.problem.empty()) break;  // cancelled, or a failure that says nothing about the results
  }
  if (ok) {
    for (size_t i = from; i < messages_.size(); ++i) change(i, 1, {Value(messages_[i])});  // save what was replaced
    known_mcp_ = {};
    feedback_.forget_content();
    fe_->notice(Frontend::Level::Warn, "The API didn't accept a tool result, so the model was told that instead: " + rejected.problem);
    return true;
  }
  for (size_t i = 0; i < results.size(); ++i) *results[i] = std::move(originals[i]);
  if (!attempts.empty() && again.problem.empty()) {
    rejected = {};  // already reported, or cancelled
    return false;
  }
  std::string hint;
  if (rejected.too_long)
    hint = " — the conversation no longer fits; " + std::string(compact_now ? "use /clear to start over"
                                                                             : "send something shorter, use /compact, or /clear to start over");
  fe_->notice(Frontend::Level::Error, rejected.problem + hint);
  return false;
}

}  // namespace ax
