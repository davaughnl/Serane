#include "catalog.hpp"

#include <cstdlib>
#include <cstring>
#include <iterator>

namespace ax {

namespace {

struct Claude {
  const char* id;
  double price, read;  // $ per million input tokens, and cache reads as a multiple of it
  int64_t window;
  bool effort_updates;  // per-message effort (beta mid-conversation-output-config-2026-07-01)
};

// From Anthropic's model table (November 2026). Cache writes are 1.25x for 5 minutes and 2x for an hour.
constexpr Claude kClaude[] = {
    {"claude-fable-5-2", 8, 0.025, 1000000, true},   {"claude-mythos-5-2", 8, 0.025, 1000000, true},
    {"claude-fable-5-1", 10, 0.025, 1000000, true},  {"claude-mythos-5-1", 10, 0.025, 1000000, true},
    {"claude-fable-5", 10, 0.1, 1000000, false},     {"claude-mythos-5", 10, 0.1, 1000000, false},
    {"claude-opus-5-5", 4, 0.05, 1000000, true},     {"claude-opus-5", 5, 0.1, 1000000, true},
    {"claude-opus-4-8", 5, 0.1, 1000000, false},     {"claude-opus-4-7", 5, 0.1, 1000000, false},
    {"claude-opus-4-6", 5, 0.1, 1000000, false},     {"claude-sonnet-5-5", 2, 0.05, 1000000, true},
    {"claude-sonnet-5", 2, 0.1, 1000000, false},     {"claude-sonnet-4-6", 3, 0.1, 1000000, false},
    {"claude-haiku-5-5", 0.10, 0.1, 1000000, true},  {"claude-haiku-4-5", 1, 0.1, 200000, false},
};

// OpenAI's models that take configuration_update items (as pi lists them, October 2026).
constexpr const char* kOpenAIEffortUpdates[] = {"gpt-6-astra", "gpt-6-sol",     "gpt-6-luna",  "gpt-6.1-sol",
                                                "gpt-6.1-terra", "gpt-6.2-astra", "gpt-6.2-sol"};
// Where cache reads cost 0.05x instead of 0.1x.
constexpr const char* kOpenAIHalfReads[] = {"gpt-6.2-astra", "gpt-6.2-sol", "gpt-6.1-sol", "gpt-6.1-terra"};

// "anthropic/claude-opus-5.5" -> "claude-opus-5-5"; a date suffix is kept, and matched below.
std::string claude_id(const std::string& model) {
  std::string id = model.substr(model.find('/') == std::string::npos ? 0 : model.find('/') + 1);
  for (char& c : id)
    if (c == '.') c = '-';
  return id;
}

const Claude* find_claude(const std::string& model) {
  const std::string id = claude_id(model);
  for (const Claude& c : kClaude) {
    const size_t n = std::strlen(c.id);
    if (id.compare(0, n, c.id) != 0) continue;
    // Exactly, or with a date ("-20261101"), but not another model that starts the same ("claude-opus-5-5").
    if (id.size() == n) return &c;
    if (id.size() == n + 9 && id[n] == '-' && id.find_first_not_of("0123456789", n + 1) == std::string::npos) return &c;
  }
  return nullptr;
}

// 5.6 for "gpt-5.6", "openai/gpt-5.6-mini"; 6 for "gpt-6-sol"; 0 if it isn't one of OpenAI's own names.
double gpt_version(const std::string& model) {
  const size_t at = model.find("gpt-");
  if (at == std::string::npos || (at != 0 && model[at - 1] != '/') || model.find("gpt-oss") != std::string::npos) return 0;
  return std::strtod(model.c_str() + at + 4, nullptr);
}

bool listed(const std::string& model, const char* const* begin, const char* const* end) {
  const std::string id = model.substr(model.find('/') == std::string::npos ? 0 : model.find('/') + 1);
  for (const char* const* p = begin; p != end; ++p)
    if (id == *p) return true;
  return false;
}

}  // namespace

ModelInfo model_info(const std::string& provider, const std::string& model) {
  ModelInfo m;
  CacheInfo& c = m.cache;
  const Claude* claude = find_claude(model);
  if (claude) m.context_window = claude->window;

  if (provider == "anthropic") {
    c.style = CacheInfo::Style::Anthropic;
    c.short_ttl = 300;
    c.long_ttl = 3600;
    c.long_value = "1h";
    if (claude) {
      c.input_price = claude->price;
      c.read = claude->read;
      m.effort_updates = claude->effort_updates;
    }
    return m;
  }
  if (provider == "vercel") {
    c.style = CacheInfo::Style::Vercel;
    if (claude) {  // the gateway adds Anthropic's cache markers; others cache by themselves
      c.short_ttl = 300;
      c.long_ttl = 3600;
      c.long_value = "1h";
    }
    return m;
  }
  if (provider.rfind("opencode", 0) == 0) {
    c.style = CacheInfo::Style::OpenCode;
    return m;
  }
  if (provider == "openai" || provider == "chatgpt") {
    const double v = gpt_version(model);
    if (v >= 5.6) {
      c.short_ttl = 1800;
      c.write = 1.25;
      c.long_write = 2.5;
      c.read = listed(model, std::begin(kOpenAIHalfReads), std::end(kOpenAIHalfReads)) ? 0.05 : 0.1;
      // A ChatGPT plan's requests are like Codex's: a cache key and nothing else, and no configuration_update items.
      if (provider == "openai") {
        c.style = CacheInfo::Style::OpenAIOptions;
        c.long_ttl = 43200;
        c.long_value = "12h";
        m.effort_updates = listed(model, std::begin(kOpenAIEffortUpdates), std::end(kOpenAIEffortUpdates));
      }
    } else if (v > 0 && provider == "openai") {
      c.short_ttl = 300;  // in memory: 5 to 10 minutes
      c.long_ttl = 86400;
      c.long_value = "24h";
    }
    return m;
  }
  return m;  // xai and anything else: a cache key, which xAI uses to pick the server
}

}  // namespace ax
