#include "catalog.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "stream.hpp"

namespace ax {

namespace {

struct Claude {
  const char* id;
  double price, output, read;  // $ per million input and output tokens, and cache reads as a multiple of the input
  int64_t window;
  bool effort_updates;  // per-message effort (beta mid-conversation-output-config-2026-07-01)
  int64_t long_over = 0;  // prompts over this many tokens pay kClaudeLong times the prices (Haiku 5.5)
};

constexpr double kClaudeLong = 5;

// From Anthropic's pricing page (checked December 2026). Cache writes are 1.25x for 5 minutes and 2x for an hour.
constexpr Claude kClaude[] = {
    {"claude-fable-5-2", 8, 40, 0.025, 1000000, true},   {"claude-mythos-5-2", 8, 40, 0.025, 1000000, true},
    {"claude-fable-5-1", 10, 50, 0.025, 1000000, true},  {"claude-mythos-5-1", 10, 50, 0.025, 1000000, true},
    {"claude-fable-5", 10, 50, 0.1, 1000000, false},     {"claude-mythos-5", 10, 50, 0.1, 1000000, false},
    {"claude-opus-5-5", 4, 20, 0.05, 1000000, true},     {"claude-opus-5", 5, 25, 0.1, 1000000, true},
    {"claude-opus-4-8", 5, 25, 0.1, 1000000, false},     {"claude-opus-4-7", 5, 25, 0.1, 1000000, false},
    {"claude-opus-4-6", 5, 25, 0.1, 1000000, false},     {"claude-sonnet-5-5", 2, 10, 0.05, 1000000, true},
    {"claude-sonnet-5", 2, 10, 0.1, 1000000, false},     {"claude-sonnet-4-6", 3, 15, 0.1, 1000000, false},
    {"claude-haiku-5-5", 0.10, 0.50, 0.1, 1000000, true, 100000},
    {"claude-haiku-4-5", 1, 5, 0.1, 200000, false},
};

// OpenAI's list prices after the July 30, 2026 cut, in $ per million input and output tokens. Cached input costs 0.1x
// the input price and cache writes 1.25x (2.5x for a 12-hour lifetime), in model_info. Prompts over 272K tokens pay
// 2x the input and 1.5x the output prices for the whole request.
struct OpenAIPrice {
  const char* id;
  double input, output;
};
constexpr OpenAIPrice kOpenAIPrices[] = {
    {"gpt-5.6-luna", 0.20, 1.20}, {"gpt-5.6-terra", 2, 12}, {"gpt-5.6-sol", 5, 30}, {"gpt-6.3-astra", 8, 40}};
constexpr int64_t kOpenAILongOver = 272000;
constexpr double kOpenAILongInput = 2, kOpenAILongOutput = 1.5;

// OpenAI's models that take configuration_update items (as pi lists them, October 2026).
constexpr std::string_view kOpenAIEffortUpdates[] = {"gpt-6-astra",   "gpt-6-sol",     "gpt-6-luna",  "gpt-6.1-sol",
                                                     "gpt-6.1-terra", "gpt-6.2-astra", "gpt-6.2-sol"};
// Where cache reads cost 0.05x instead of 0.1x.
constexpr std::string_view kOpenAIHalfReads[] = {"gpt-6.3-astra", "gpt-6.2-astra", "gpt-6.2-sol", "gpt-6.1-sol",
                                                 "gpt-6.1-terra"};

// "anthropic/claude-opus-5.5" -> "claude-opus-5.5".
std::string bare_id(const std::string& model) { return model.substr(model.find('/') + 1); }  // npos + 1 is 0

template <size_t N>
bool listed(const std::string& model, const std::string_view (&ids)[N]) {
  return std::ranges::find(ids, bare_id(model)) != std::end(ids);
}

// Exactly, or with a date ("-20261101"), but not another model that starts the same ("claude-opus-5-5"), which
// is why a dot counts as a dash.
const Claude* find_claude(const std::string& model) {
  std::string id = bare_id(model);
  std::ranges::replace(id, '.', '-');
  for (const Claude& c : kClaude) {
    const std::string_view name = c.id;
    if (!id.starts_with(name)) continue;
    const std::string_view rest = std::string_view(id).substr(name.size());
    if (rest.empty() || (rest.size() == 9 && rest[0] == '-' && rest.find_first_not_of("0123456789", 1) == rest.npos))
      return &c;
  }
  return nullptr;
}

// 5.6 for "gpt-5.6", "openai/gpt-5.6-mini"; 6 for "gpt-6-sol"; 0 if it isn't one of OpenAI's own names.
double gpt_version(const std::string& model) {
  const size_t at = model.find("gpt-");
  if (at == std::string::npos || (at != 0 && model[at - 1] != '/') || model.find("gpt-oss") != std::string::npos) return 0;
  return std::strtod(model.c_str() + at + 4, nullptr);
}

// The marks Anthropic's cache takes, whether asked for directly or through a gateway.
void anthropic_cache_lifetimes(CacheInfo& c) {
  c.short_ttl = 300;
  c.long_ttl = 3600;
  c.long_value = "1h";
}

void describe_anthropic(ModelInfo& m, const Claude* claude) {
  m.cache.style = CacheInfo::Style::Anthropic;
  anthropic_cache_lifetimes(m.cache);
  if (!claude) return;
  m.cache.input_price = claude->price;
  m.cache.read = claude->read;
  m.effort_updates = claude->effort_updates;
  m.price = {claude->price, claude->output, claude->long_over, kClaudeLong, kClaudeLong};
}

void describe_openai(ModelInfo& m, const std::string& model, bool api) {
  const std::string id = bare_id(model);
  for (const OpenAIPrice& p : kOpenAIPrices)
    if (id == p.id) m.price = {p.input, p.output, kOpenAILongOver, kOpenAILongInput, kOpenAILongOutput};

  CacheInfo& c = m.cache;
  const double version = gpt_version(model);
  m.custom_tools = version >= 5;
  if (version >= 5.6) {
    c.short_ttl = 1800;
    c.write = 1.25;
    c.long_write = 2.5;
    c.read = listed(model, kOpenAIHalfReads) ? 0.05 : 0.1;
    // A ChatGPT plan's requests are like Codex's: a cache key and nothing else, and no configuration_update items.
    if (!api) return;
    c.style = CacheInfo::Style::OpenAIOptions;
    c.long_ttl = 43200;
    c.long_value = "12h";
    m.effort_updates = listed(model, kOpenAIEffortUpdates);
  } else if (version > 0 && api) {
    c.short_ttl = 300;  // in memory: 5 to 10 minutes
    c.long_ttl = 86400;
    c.long_value = "24h";
  }
}

}  // namespace

ModelInfo model_info(const std::string& provider, const std::string& model) {
  ModelInfo m;
  const Claude* claude = find_claude(model);
  if (claude) m.context_window = claude->window;

  if (provider == "anthropic") {
    describe_anthropic(m, claude);
  } else if (provider == "vercel") {
    m.cache.style = CacheInfo::Style::Vercel;
    if (claude) anthropic_cache_lifetimes(m.cache);  // the gateway adds Anthropic's cache markers; others cache by themselves
  } else if (provider.starts_with("opencode")) {
    m.cache.style = CacheInfo::Style::OpenCode;
  } else if (provider == "openai" || provider == "chatgpt") {
    describe_openai(m, model, provider == "openai");
  }
  return m;  // xai and anything else keep the default: a cache key, which xAI uses to pick the server
}

std::optional<double> request_cost(const ModelInfo& info, const Usage& u, bool long_writes) {
  const Price& p = info.price;
  if (p.input <= 0 || p.output <= 0) return std::nullopt;
  const double writes = long_writes ? info.cache.long_write : info.cache.write;
  const double input = u.input * p.input + u.cache_read * p.input * info.cache.read + u.cache_write * p.input * writes;
  const double output = u.output * p.output;
  // The prompt is all of the input, cache reads and cache writes, and a long prompt pays more for all of it.
  const bool long_prompt = p.long_over > 0 && u.input + u.cache_read + u.cache_write > p.long_over;
  return (long_prompt ? input * p.long_input + output * p.long_output : input + output) / 1e6;
}

}  // namespace ax
