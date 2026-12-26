// Idle cache warming: refreshing the prompt cache before it expires, when that pays.
#include "agent.hpp"
#include "agent_internal.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace ax {

using json::Value;

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kWarmIdle = std::chrono::minutes(30);  // pi's limit: later than that, the user rarely comes back soon
constexpr double kIdleChance = 0.15;                  // that the next prompt comes before the entry expires (pi's figure)
constexpr double kMinSaving = 0.05;                   // dollars a refresh must save on average
constexpr int kMinTtl = 10;                           // seconds: the margin a refresh needs before the entry expires
constexpr size_t kMaxReply = 1u << 20;
constexpr long kTimeoutMs = 60000;

// Whether refreshing pays for itself: the chance the user is back in time, times what a miss would cost
// more than a hit, against what the refresh costs (a cache read, with no output).
bool worth_refreshing(const CacheInfo& c, bool long_lived, int64_t prompt_tokens) {
  const double per_token = c.input_price / 1e6 * static_cast<double>(prompt_tokens);
  const double hit = per_token * c.read;
  const double miss = per_token * (long_lived ? c.long_write : c.write) - hit;
  return kIdleChance * miss - hit >= kMinSaving;
}

// How long the entry lasts, in seconds.
int entry_ttl(const CacheInfo& c, const std::string& kept, const std::string& base_url) {
  // For the tests, which can't wait five minutes: only with a server on this machine.
  const char* test = std::getenv("SERANE_TEST_CACHE_TTL");
  if (test && base_url.rfind("http://127.0.0.1:", 0) == 0) return std::atoi(test);
  return kept == "long" ? c.long_ttl : c.short_ttl;
}

// Shortly before the entry expires: after 90% of its life, and at least ten seconds early.
std::chrono::milliseconds refresh_delay(int ttl) {
  return std::chrono::milliseconds(static_cast<int64_t>(std::min(ttl * 900.0, ttl * 1000.0 - 10000)));
}

struct Request {
  std::string url;
  std::vector<std::string> headers;
  std::string body;
};

// The warming thread: sends `request` when due, and again each time it works, until told to stop.
// A template since Warmer is private to Agent.
template <class Warmer>
void keep_warm(Warmer& w, const Request& request, Clock::time_point due, std::chrono::milliseconds delay,
               Clock::time_point idle_since) {
  HttpClient http;
  for (;;) {
    {
      std::unique_lock lock(w.mu);
      if (w.cv.wait_until(lock, due, [&w] { return w.stop; })) return;
    }
    if (Clock::now() - idle_since > kWarmIdle) return;
    bool aborted = false;
    const auto done = Warmer::refresh(http, request.url, request.headers, request.body, w.cancel, aborted);
    if (!aborted) {
      std::lock_guard lock(w.mu);
      w.done.push_back(done);
    }
    if (!done.ok) return;  // nothing to gain from trying again
    due = done.at + delay;
  }
}

}  // namespace

Agent::Warmer::Refresh Agent::Warmer::refresh(HttpClient& http, const std::string& url, const std::vector<std::string>& headers,
                                              const std::string& body, const std::atomic<bool>& cancel, bool& aborted) {
  Refresh done;
  done.at = Clock::now();
  std::string reply;
  const auto collect = [&reply](std::string_view d) {
    if (reply.size() < kMaxReply) reply.append(d);
  };
  const HttpResult r = http.post_stream(url, headers, body, collect, cancel, kTimeoutMs);
  aborted = r.aborted;
  done.status = r.status;
  done.bytes = body.size();
  done.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - done.at).count();
  if (r.aborted || !r.error.empty() || r.status != 200) return done;
  Value v;
  if (!json::try_parse(reply, v) || !v["usage"].is_object()) return done;
  const Value& usage = v["usage"];
  const auto count = [&usage](const char* field) { return static_cast<int64_t>(usage[field].as_num()); };
  done.usage.input = count("input_tokens");
  done.usage.cache_read = count("cache_read_input_tokens");
  done.usage.cache_write = count("cache_creation_input_tokens");
  done.usage.output = count("output_tokens");
  done.ok = true;
  return done;
}

void Agent::start_warming() {
  stop_warming();
  const CacheInfo& c = info_.cache;
  const std::string kept = retention();
  if (!cfg_.cache_warming || cfg_.api != Api::AnthropicMessages || cancel_->load()) return;
  if (c.style != CacheInfo::Style::Anthropic || kept == "none" || c.input_price <= 0 || last_prompt_ <= 0) return;
  // Only a turn that ended with a reply: the request that wrote the cache was everything before it.
  if (messages_.size() < 2 || messages_.back()["role"].as_str() != "assistant" || unaccepted() != messages_.size()) return;
  const int ttl = entry_ttl(c, kept, cfg_.base_url);
  const auto now = Clock::now();
  const auto expires = std::chrono::seconds(ttl) - std::chrono::seconds(kMinTtl);
  if (ttl <= kMinTtl || now - request_started_ >= expires) return;  // it has expired already
  if (!worth_refreshing(c, kept == "long", last_prompt_)) return;

  Request request;
  std::string token, error;
  if (!headers(false, "", request.headers, token, error)) return;
  for (std::string& h : request.headers)
    if (h.rfind("accept:", 0) == 0) h = "accept: application/json";
  // Exactly the last request, which can't end with the model's reply, without output and without streaming.
  request.body = build_body(messages_.size() - 1, false, true);
  request.url = cfg_.base_url + "/v1/messages";

  const auto delay = refresh_delay(ttl);
  auto w = std::make_unique<Warmer>();
  w->thread = std::thread([wp = w.get(), request = std::move(request), first = request_started_ + delay, delay, now] {
    keep_warm(*wp, request, first, delay, now);
  });
  warmer_ = std::move(w);
}

void Agent::stop_warming() {
  if (!warmer_) return;
  {
    std::lock_guard lock(warmer_->mu);
    warmer_->stop = true;
  }
  warmer_->cancel.store(true);
  warmer_->cv.notify_all();
  if (warmer_->thread.joinable()) warmer_->thread.join();
  for (const Warmer::Refresh& d : warmer_->done) {
    totals_ += d.usage;
    ++requests_;
    log_usage(d.usage, "warm", d.ok, d.status, d.bytes, d.elapsed_ms);
    if (d.ok) {
      cache_time_ = d.at;  // the entry was used then, so it lasts from there
      request_started_ = d.at;
    }
  }
  warmer_.reset();
}

}  // namespace ax
