// Model requests: building the body, sending it with retries, and recording usage.
#include "agent.hpp"
#include "image_context.hpp"
#include "agent_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <initializer_list>
#include <iterator>

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "responses.hpp"
#include "completions.hpp"
#include "provider.hpp"
#include "term_ui.hpp"
#include "tags.hpp"

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr int kMaxAttempts = 5;
// Below this, a prompt may not be cached at all.
constexpr int64_t kMinCached = 8192;

template <size_t N>
bool mentions(const std::string& text, const char* const (&parts)[N]) {
  return std::any_of(parts, parts + N, [&](const char* part) { return text.find(part) != std::string::npos; });
}

bool retryable_status(long status) { return status == 408 || status == 409 || status == 429 || status >= 500; }

// Errors that the same request will keep getting, whatever the HTTP status, or that it shouldn't be sent again
// for: request_outcome_unknown (Lyber) means the request may have run and been charged.
bool used_up(const std::string& text) {
  static const char* const codes[] = {"insufficient_quota", "subscription_sharing_usage_limit_exceeded",
                                      "request_outcome_unknown"};
  return mentions(text, codes);
}

// There is no one error code for this, so go by how providers word it.
bool says_too_long(const std::string& text) {
  static const char* const phrases[] = {"prompt is too long", "context_length_exceeded", "context window",
                                        "maximum context length", "maximum prompt length"};
  return mentions(text, phrases);
}

// Error types in a stream that are worth sending the request again for.
bool retryable_stream_error(const std::string& type) {
  static const char* const types[] = {"overloaded_error", "api_error", "rate_limit_error", "server_error",
                                      "rate_limit_exceeded", "subscription_sharing_usage_unavailable",
                                      "subscription_sharing_user_unavailable"};
  return std::any_of(std::begin(types), std::end(types), [&](const char* t) { return type == t; });
}

// ---- request bodies ----

// The prompt cache settings a Responses request carries, which depend on how the provider takes them.
void add_cache_fields(ResponsesRequest& req, CacheInfo::Style style, const std::string& kept, const char* long_value) {
  const bool none = kept == "none", longer = kept == "long";
  auto add = [&req](const char* key, Value value) { req.extra.emplace_back(key, std::move(value)); };
  switch (style) {
    case CacheInfo::Style::OpenAIKey:
      if (longer) add("prompt_cache_retention", long_value);
      break;
    case CacheInfo::Style::OpenAIOptions:
      // Explicit mode with no breakpoints caches nothing, and so writes nothing.
      if (none) add("prompt_cache_options", Value(Object{{"mode", "explicit"}}));
      if (longer) add("prompt_cache_options", Value(Object{{"ttl", long_value}}));
      break;
    case CacheInfo::Style::Vercel:
      // The gateway adds cache markers for providers that need them, such as Anthropic; others cache anyway.
      if (!none) add("caching", "auto");
      if (longer) add("cache_ttl", long_value);
      break;
    default:
      break;
  }
}

// The first `count` messages as Responses input items, after what has to lead them.
template <class Messages>
Array responses_input(const ResponsesRequest& req, const std::string& instructions, const Value& tools,
                      const Messages& messages, size_t count, bool effort_updates) {
  Array input;
  InputWriter writer(req.model, req.custom_tools);
  ImageContext context(messages, count);
  if (Value offered = tools_item(req, tools); !offered.is_null()) input.push_back(std::move(offered));
  if (instructions_in_input(req.model)) input.push_back(developer_item(instructions));
  for (size_t i = 0; i < count; ++i) {
    if (const Value* e = messages[i].find("effort"); e && effort_updates)
      input.push_back(Value(Object{{"type", "configuration_update"}, {"reasoning", Value(Object{{"effort", *e}})}}));
    writer.append(context[i], input);
  }
  return input;
}

// Some models need settings of their own on Chat Completions.
void tune_completions(const std::string& provider, const std::string& model, Value& body) {
  if (provider != "cerebras" || model != "inkling-2-small") return;
  if (!body.find("reasoning_effort")) body.set("reasoning_effort", "low");
  body.set("temperature", 1.0);
  body.set("top_p", 1.0);
}

// Serializes `head` with the history spliced in as "messages", without copying it into a temporary.
template <class AppendMessages>
std::string with_messages(Object head, AppendMessages append) {
  std::string s;
  s.reserve(64 * 1024);
  Value(std::move(head)).dump_to(s);
  s.pop_back();
  s += ",\"messages\":[";
  append(s);
  s += "]}";
  return s;
}

// ---- headers ----

// Headers that tie a conversation to its prompt cache.
void add_session_headers(const std::string& provider, CacheInfo::Style style, const std::string& session,
                         std::vector<std::string>& out) {
  auto add = [&](const char* name) { out.push_back(name + session); };
  if (provider == "chatgpt") {
    add("session-id: ");
    add("x-client-request-id: ");
  }
  if (style == CacheInfo::Style::OpenCode) add("x-opencode-session: ");
  // Keeps a conversation on the server, or the provider, that holds its cache.
  if (style == CacheInfo::Style::Vercel) add("x-session-affinity: ");
}

// The anthropic-beta header for the betas in use, if any.
void add_beta_header(std::initializer_list<std::pair<bool, const char*>> betas, std::vector<std::string>& out) {
  std::string list;
  for (const auto& [wanted, beta] : betas)
    if (wanted) list += list.empty() ? beta : std::string(",") + beta;
  if (!list.empty()) out.push_back("anthropic-beta: " + list);
}

// ---- replies ----

bool answered(const HttpResult& r) { return r.error.empty() && r.status >= 200 && r.status < 300; }

// A summary written as an ordinary reply: from here on, treat it like the Messages API's summaries.
template <class Tag>
void as_compaction(StreamAccumulator& acc, Tag tag) {
  std::string text;
  for (const Value& b : acc.blocks)
    if (b["type"].as_str() == "text") text += b["text"].as_str();
  if (acc.stop_reason != "end_turn" || text.find_first_not_of(" \n") == std::string::npos) return;
  text = "The earlier part of this conversation was replaced by this summary, written by the model:\n\n" + text;
  acc.blocks = {Value(Object{{"type", "compaction"}, {"content", tag(std::move(text))}})};
  acc.stop_reason = "compaction";
}

// What went wrong with a reply that didn't finish.
std::string describe_failure(const HttpResult& r, const StreamAccumulator& acc) {
  if (!r.error.empty()) return "network error: " + r.error;
  if (!answered(r)) return "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
  if (!acc.error_type.empty()) return acc.error_type + ": " + acc.error_message;
  return "stream ended early";
}

bool worth_retrying(const HttpResult& r, const StreamAccumulator& acc) {
  if (!r.error.empty()) return true;
  if (!answered(r)) return retryable_status(r.status) && !used_up(r.error_body);
  return acc.error_type.empty() || retryable_stream_error(acc.error_type);
}

// Waits before the next attempt, unless `stop` says not to make it.
template <class Stop>
bool pause(double seconds, Stop stop) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long>(seconds * 1000));
  while (std::chrono::steady_clock::now() < end) {
    if (stop()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return true;
}

std::string retry_notice(const std::string& problem, double wait, int attempt) {
  char msg[200];
  std::snprintf(msg, sizeof msg, "%s; retrying in %.0fs (%d/%d)", problem.substr(0, 120).c_str(), wait, attempt,
                kMaxAttempts - 1);
  return msg;
}

// Appends in one write, so lines from several agents don't mix.
void append_line(const std::string& path, std::string text) {
  text += '\n';
  const int fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return;
  const ssize_t n = write(fd, text.data(), text.size());
  (void)n;
  close(fd);
}

// ---- rejected requests ----

// The tool results after the last accepted reply, and those the API's complaint points at.
struct ToolResults {
  std::vector<Value*> all, suspects;
};

// Whether `problem` names exactly this place, not a longer index that starts the same way.
bool names_place(const std::string& problem, const std::string& where) {
  const size_t pos = problem.find(where);
  if (pos == std::string::npos) return false;
  const size_t end = pos + where.size();
  return end >= problem.size() || problem[end] < '0' || problem[end] > '9';
}

// `shifted`: effort changes go before their prompts as messages of their own, which moves where the API counts.
template <class Messages>
ToolResults tool_results_from(Messages& messages, size_t from, bool shifted, const std::string& problem) {
  ToolResults out;
  size_t shift = 0;
  for (size_t i = 0; shifted && i < from; ++i) shift += messages[i].find("effort") ? 1 : 0;
  for (size_t i = from; i < messages.size(); ++i) {
    if (shifted && messages[i].find("effort")) ++shift;
    Value* content = messages[i].find("content");
    if (!content || !content->is_array()) continue;
    for (size_t k = 0; k < content->size(); ++k) {
      Value& block = content->items_mut()[k];
      if (block["type"].as_str() != "tool_result") continue;
      out.all.push_back(&block);
      if (names_place(problem, "messages." + std::to_string(i + shift) + ".content." + std::to_string(k)))
        out.suspects.push_back(&block);
    }
  }
  return out;
}

// When the complaint names none: the biggest if it was too long, else those with images and the like.
void guess_suspects(ToolResults& results, bool too_long) {
  if (results.all.empty() || !results.suspects.empty()) return;
  if (too_long) {
    results.suspects.push_back(*std::max_element(results.all.begin(), results.all.end(), [](Value* x, Value* y) {
      return (*x)["content"].dump().size() < (*y)["content"].dump().size();
    }));
    return;
  }
  for (Value* b : results.all)
    if ((*b)["content"].is_array()) results.suspects.push_back(b);
}

void withhold(Value& result, const std::string& problem) {
  result.set("content", "[serane: this call may have run, but the API didn't accept its result (" + problem.substr(0, 300) +
                            "). Check what it did before running it again, and ask for less output.]");
  result.set("is_error", true);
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
    tune_completions(cfg_.provider, cfg_.model, body);
    return body.dump();
  }

  if (cfg_.api == Api::OpenAIResponses) {
    ResponsesRequest req{cfg_.model, request_effort(), session_, compact_now};
    if (kept == "none" || cache.style == CacheInfo::Style::OpenCode) req.cache_key.clear();  // OpenCode: see headers()
    req.custom_tools = info_.custom_tools;
    req.lite = info_.responses_lite;
    req.verbosity = info_.verbosity;
    req.summaries = wants_summaries() && !compact_now;
    add_cache_fields(req, cache.style, kept, cache.long_value);
    const std::string& instructions = system_.at(0)["text"].as_str();
    Value body = responses_body(req, instructions, tools_);
    if (configured_limit) body.set("max_output_tokens", output_limit);
    Array input = responses_input(req, instructions, tools_, messages_, count, info_.effort_updates);
    if (compact_now) input.push_back(summary_request());
    body.set("input", Value(std::move(input)));
    return body.dump();
  }

  // A warming request writes or reads the cache and stops: no output is billed. It can't be streamed.
  Object body{{"model", cfg_.model}, {"max_tokens", warm ? 0 : output_limit}, {"stream", !warm}};
  auto field = [&body](const char* key, Value value) { body.emplace_back(key, std::move(value)); };
  // Automatic prompt caching: the whole prefix is reused across turns.
  if (kept != "none" && cfg_.messages.cache_control) {
    Object control{{"type", "ephemeral"}};
    if (kept == "long") control.emplace_back("ttl", cache.long_value);
    field("cache_control", Value(std::move(control)));
  }
  if (cfg_.messages.thinking)
    field("thinking", Value(Object{{"type", "adaptive"}, {"display", cfg_.show_thinking ? "summarized" : "omitted"}}));
  if (cfg_.messages.effort) field("output_config", Value(Object{{"effort", request_effort()}}));
  field("system", system_);
  field("tools", tools_);
  if (fallbacks()) field("fallbacks", "default");
  if (compact_now) field("compaction", Value(Object{{"type", "summarize"}}));
  return with_messages(std::move(body), [&](std::string& s) { append_messages(s, count); });
}

bool Agent::headers(bool compact_now, const std::string& rejected_token, std::vector<std::string>& out, std::string& token,
                    std::string& error) {
  out = {"content-type: application/json", "accept: text/event-stream"};
  out.insert(out.end(), cfg_.provider_headers.begin(), cfg_.provider_headers.end());
  if (cfg_.api == Api::AnthropicMessages) {
    out.push_back("anthropic-version: 2026-10-21");
    add_beta_header({{fallbacks(), "server-side-fallback-2026-07-01"},
                     {compact_now || starts_with_summary(), "compact-2026-09-04"},
                     {info_.effort_updates, "mid-conversation-output-config-2026-07-01"}},
                    out);
    return add_credentials(cfg_, rejected_token, out, token, error);
  }
  if (!add_credentials(cfg_, rejected_token, out, token, error)) return false;
  // The server needn't send the tool definitions back with every response.
  if (cfg_.provider == "chatgpt") out.push_back("x-codex-exclude: tools");
  if (retention() != "none") add_session_headers(cfg_.provider, info_.cache.style, session_, out);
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

  // What the user sees of the reply as it arrives.
  const auto visible_block = [this](const Value& b) { return cfg_.show_thinking || b["type"].as_str() != "thinking"; };
  StreamCallbacks cbs = {
      [this, visible_block](const Value& b) {
        if (b["type"].as_str() == "tool_use") timing_.mark(timing_.first_tool);
        if (visible_block(b)) fe_->block_start(b["type"].as_str());
      },
      [this](std::string_view kind, std::string_view text) {
        if (text.empty()) return;
        timing_.mark(timing_.first_delta);
        if (kind == "text") {
          timing_.mark(timing_.first_text);
          partial_ += text;
          fe_->text_delta(text);
        } else if (cfg_.show_thinking) {
          fe_->thinking_delta(text);
        }
      },
      [this, visible_block](const Value& b) { if (visible_block(b)) fe_->block_stop(b); },
      [&writing](size_t block, const std::string& tool, bool raw, std::string_view text) { writing.feed(block, tool, raw, text); },
      wants_summaries(),
  };
  const bool own_summary = cfg_.api != Api::AnthropicMessages && compact_now;  // an ordinary reply, which isn't for the user
  if (own_summary) {
    cbs = {};
    fe_->block_start("compaction");
  }

  Value parsed;  // the body, for the WebSocket, which sends it inside a message
  // One attempt: over the WebSocket where it can be used, else over HTTP.
  const auto deliver = [&](const std::vector<std::string>& hdrs) {
    const std::atomic<bool>* interrupt = compact_now ? nullptr : fe_->send_now();
    transport_ = "http";
    if (cfg_.websocket && cfg_.api == Api::OpenAIResponses && !socket_.unsupported()) {
      if (parsed.is_null()) parsed = json::parse(body);
      HttpResult r = socket_.stream(url, hdrs, parsed,
                                    [&acc](std::string_view type, std::string_view data) { acc.handle(type, data); }, *cancel_,
                                    interrupt);
      if (!socket_.fell_back()) {
        transport_ = socket_.last_was_incremental() ? "websocket-incremental" : "websocket";
        return r;
      }
    }
    SseParser sse([&acc](std::string_view ev, std::string_view data) { acc.handle(ev, data); });
    return http_.post_stream(url, hdrs, body, [&sse](std::string_view d) { sse.feed(d); }, *cancel_, 0, interrupt);
  };

  // Counts what an attempt used, even if it was cut off.
  const auto record = [&](const HttpResult& r, std::chrono::steady_clock::time_point started, bool complete) {
    if (cfg_.provider == "cerebras" && complete && acc.usage.output > 0 && acc.completion_seconds > 0) {
      const double rate = acc.usage.output / acc.completion_seconds;
      if (std::isfinite(rate)) generation_rate_sum_ += rate, ++generation_requests_;
    }
    if (complete) request_started_ = started;  // a cache entry lasts from the start
    totals_ += acc.usage;
    totals_ += acc.compaction_usage;
    Usage used = acc.usage;
    used += acc.compaction_usage;
    ++requests_;
    const auto elapsed = std::chrono::steady_clock::now() - started;
    note_usage(used, compact_now, complete, r.error.empty() ? r.status : 0, body.size(),
               std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  };

  // Something optional was refused: go on without it. Says what was given up, or nullptr.
  const auto give_up_option = [&](const HttpResult& r) -> const char* {
    const auto refused = [&r](const char* what) { return r.status == 400 && r.error_body.find(what) != std::string::npos; };
    if (sent_long_cache && (refused("prompt_cache_retention") || refused("prompt_cache_options") || refused("ttl"))) {
      long_cache_ = false;  // not every model or gateway takes it; the cache still works, for less time
      return "this model doesn't take the long prompt cache lifetime; using the default";
    }
    if (wants_summaries() && refused("reasoning.summary")) {
      summaries_refused_ = true;  // OpenAI only gives them to verified organizations
      return "OpenAI doesn't give this account reasoning summaries, so the model's thinking isn't shown";
    }
    return nullptr;
  };

  // The request itself is at fault: leave it to the caller, who may be able to change it.
  const auto reject = [&](const std::string& problem, bool too_long, const std::string& wording) {
    rejected = {problem, too_long};
    if (too_long) learn_window(wording);
    return false;
  };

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
    const auto started = std::chrono::steady_clock::now();
    timing_ = {started};
    const HttpResult r = [&] {
      HttpResult result = deliver(hdrs);
      if (!result.aborted && answered(result)) acc.finish();
      return result;
    }();
    const bool complete = acc.done && acc.error_type.empty();
    record(r, started, complete);

    if (r.aborted && !(complete && !cancel_->load())) {
      interrupted_ = !cancel_->load();
      return false;
    }
    if (complete) {  // whatever happened to the connection after that
      if (own_summary) {
        as_compaction(acc, [this](std::string text) { return tagged(kNoteTag, std::move(text)); });
        fe_->block_stop(Value(Object{{"type", "compaction"},
                                     {"content", acc.stop_reason == "compaction" ? Value("") : Value()}}));
      }
      return true;
    }

    std::string problem = describe_failure(r, acc);
    if (r.error.empty() && !answered(r)) {
      if (r.status == 401 && cfg_.get_token && rejected_token.empty()) {
        rejected_token = token;  // get another one, once
        continue;
      }
      if (const char* dropped = give_up_option(r)) {
        body = build_body(count, compact_now);
        parsed = Value();
        fe_->notice(Frontend::Level::Info, dropped);
        continue;
      }
      if (r.status == 400 || r.status == 413)
        return reject(problem, r.status == 413 || says_too_long(r.error_body), r.error_body);
    } else if (r.error.empty() && !acc.error_type.empty() && cfg_.api != Api::AnthropicMessages &&
               (says_too_long(problem) || acc.error_type == "invalid_prompt")) {
      if (acc.got_content) fe_->reply_discarded();
      return reject(problem, says_too_long(problem), problem);
    }

    const bool can_retry = worth_retrying(r, acc);
    if (problem.find("subscription_sharing_usage_limit_exceeded") != std::string::npos)
      problem += " (manage usage: https://chatgpt.com/settings/usage)";
    if (!can_retry || attempt >= kMaxAttempts) {
      fe_->notice(Frontend::Level::Error, problem);
      return false;
    }
    // No tool runs until the whole reply is in, so it is safe to start over.
    if (acc.got_content) fe_->reply_discarded();
    const double wait = std::min<double>(r.retry_after > 0 ? r.retry_after : (1 << (attempt - 1)), 60);
    fe_->notice(Frontend::Level::Info, retry_notice(problem, wait, attempt));
    const bool waited = pause(wait, [&] {
      if (cancel_->load()) return true;
      if (compact_now || !send_now()) return false;
      partial_.clear();  // the user was told to ignore it
      interrupted_ = true;
      return true;
    });
    if (!waited) return false;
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
                    {"woken", woken_}});
  const auto& checks = feedback_.metrics();
  line.set("feedback_ms", checks.elapsed_ms + checks.observation_ms);
  line.set("feedback_check_ms", checks.elapsed_ms);
  line.set("feedback_checks", checks.checks);
  line.set("feedback_skipped", checks.skipped);
  line.set("feedback_timed_out", checks.timed_out);
  line.set("watch", cfg_.feedback && cfg_.watch);
  line.set("full_snapshots", checks.full_snapshots);
  line.set("incremental_snapshots", checks.incremental_snapshots);
  line.set("watch_fallbacks", checks.watch_fallbacks);
  line.set("tool_ms", tool_ms_);
  line.set("parallel_reads", parallel_reads_);
  line.set("tool_attempts", tool_attempts_);
  line.set("tool_executions", tool_executions_);
  line.set("input", u.input);
  line.set("cache_read", u.cache_read);
  line.set("cache_write", u.cache_write);
  line.set("output", u.output);
  line.set("reasoning", u.reasoning);
  if (std::string_view(kind) == "reply") {
    if (timing_.first_delta >= 0) line.set("first_delta_ms", timing_.first_delta);
    if (timing_.first_text >= 0) line.set("first_text_ms", timing_.first_text);
    if (timing_.first_tool >= 0) line.set("first_tool_ms", timing_.first_tool);
    line.set("transport", transport_);
  }
  if (!ok && status) line.set("status", static_cast<double>(status));
  if (cost) line.set("cost_usd", *cost);
  if (!cfg_.role.empty()) line.set("role", cfg_.role);
  append_line(cfg_.usage_log, line.dump());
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
  constexpr auto kCacheLife = std::chrono::minutes(5);
  const int64_t expected = std::min(cache_base_, prompt);
  if (!compact_now && !cache_warned_ && expected >= kMinCached && now - cache_time_ < kCacheLife &&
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
    if (cache_base_ >= kMinCached)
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
  const bool shifted = cfg_.api == Api::AnthropicMessages && info_.effort_updates;
  ToolResults results = tool_results_from(messages_, from, shifted, rejected.problem);
  guess_suspects(results, rejected.too_long);
  std::vector<std::vector<Value*>> attempts;
  if (!results.suspects.empty()) attempts.push_back(results.suspects);
  if (results.suspects.size() != results.all.size()) attempts.push_back(results.all);

  std::vector<Value> originals;
  for (const Value* b : results.all) originals.push_back(*b);
  bool ok = false;
  Rejected again;
  for (size_t n = 0; n < attempts.size() && !ok; ++n) {
    for (Value* b : attempts[n]) withhold(*b, rejected.problem);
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
  for (size_t i = 0; i < results.all.size(); ++i) *results.all[i] = std::move(originals[i]);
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
