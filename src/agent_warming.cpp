// Idle cache warming: refreshing the prompt cache before it expires, when that pays.
#include "agent.hpp"
#include "agent_internal.hpp"

#include <cmath>
#include <cstdlib>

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

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;


}  // namespace

namespace {

constexpr auto kWarmIdle = std::chrono::minutes(30);  // pi's limit: later than that, the user rarely comes back soon
constexpr double kIdleChance = 0.15;                  // that the next prompt comes before the entry expires (pi's figure)
constexpr double kMinSaving = 0.05;                   // dollars a refresh must save on average

}  // namespace

void Agent::start_warming() {
  stop_warming();
  const CacheInfo& c = info_.cache;
  const std::string kept = retention();
  if (!cfg_.cache_warming || cfg_.api != Api::AnthropicMessages || cancel_->load() || c.style != CacheInfo::Style::Anthropic ||
      kept == "none" || c.input_price <= 0 || last_prompt_ <= 0)
    return;
  // Only a turn that ended with a reply: the request that wrote the cache was everything before it.
  if (messages_.size() < 2 || messages_.back()["role"].as_str() != "assistant" || unaccepted() != messages_.size()) return;
  int ttl = kept == "long" ? c.long_ttl : c.short_ttl;
  // For the tests, which can't wait five minutes: only with a server on this machine.
  if (const char* t = std::getenv("PIKACHU_TEST_CACHE_TTL"); t && cfg_.base_url.rfind("http://127.0.0.1:", 0) == 0) ttl = std::atoi(t);
  const auto life = std::chrono::seconds(ttl);
  const auto delay = std::chrono::milliseconds(static_cast<int64_t>(std::min(ttl * 900.0, ttl * 1000.0 - 10000)));
  const auto now = std::chrono::steady_clock::now();
  if (ttl <= 10 || now - request_started_ >= life - std::chrono::seconds(10)) return;  // it has expired already

  // Whether refreshing pays for itself: the chance the user is back in time, times what a miss would cost
  // more than a hit, against what the refresh costs (a cache read, with no output).
  const double per_token = c.input_price / 1e6 * static_cast<double>(last_prompt_);
  const double hit = per_token * c.read;
  const double miss = per_token * (kept == "long" ? c.long_write : c.write) - hit;
  if (kIdleChance * miss - hit < kMinSaving) return;

  std::vector<std::string> hdrs;
  std::string token, error;
  if (!headers(false, "", hdrs, token, error)) return;
  for (std::string& h : hdrs)
    if (h.rfind("accept:", 0) == 0) h = "accept: application/json";
  // Exactly the last request, which can't end with the model's reply, without output and without streaming.
  std::string body = build_body(messages_.size() - 1, false, true);
  std::string url = cfg_.base_url + "/v1/messages";

  auto w = std::make_unique<Warmer>();
  Warmer* wp = w.get();
  const auto first = request_started_ + delay;
  w->thread = std::thread([wp, url = std::move(url), hdrs = std::move(hdrs), body = std::move(body), first, delay, now] {
    HttpClient http;
    auto due = first;
    for (;;) {
      {
        std::unique_lock<std::mutex> lock(wp->mu);
        if (wp->cv.wait_until(lock, due, [wp] { return wp->stop; })) return;
      }
      const auto at = std::chrono::steady_clock::now();
      if (at - now > kWarmIdle) return;
      std::string reply;
      HttpResult r = http.post_stream(url, hdrs, body, [&reply](std::string_view d) {
        if (reply.size() < (1u << 20)) reply.append(d);
      }, wp->cancel, 60000);
      Warmer::Refresh done;
      done.at = at;
      done.status = r.status;
      done.bytes = body.size();
      done.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - at).count();
      Value v;
      if (!r.aborted && r.error.empty() && r.status == 200 && json::try_parse(reply, v) && v["usage"].is_object()) {
        const Value& u = v["usage"];
        done.usage.input = static_cast<int64_t>(u["input_tokens"].as_num());
        done.usage.cache_read = static_cast<int64_t>(u["cache_read_input_tokens"].as_num());
        done.usage.cache_write = static_cast<int64_t>(u["cache_creation_input_tokens"].as_num());
        done.usage.output = static_cast<int64_t>(u["output_tokens"].as_num());
        done.ok = true;
      }
      {
        std::lock_guard<std::mutex> lock(wp->mu);
        if (!r.aborted) wp->done.push_back(done);
      }
      if (!done.ok) return;  // nothing to gain from trying again
      due = at + delay;
    }
  });
  warmer_ = std::move(w);
}

void Agent::stop_warming() {
  if (!warmer_) return;
  {
    std::lock_guard<std::mutex> lock(warmer_->mu);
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
