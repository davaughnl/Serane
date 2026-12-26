#include "model_list.hpp"

#include <algorithm>
#include <thread>

#include "agent.hpp"
#include "provider.hpp"

namespace ax {

namespace {

constexpr long kTimeoutMs = 10000;

// What one provider answered.
struct Reply {
  std::vector<std::string> ids;
  std::string error;
};

// The connected providers to ask, the one in use first.
std::vector<const Provider*> providers_to_ask(const std::string& in_use, const std::string& only) {
  std::vector<const Provider*> ready = ready_providers();
  if (!only.empty()) std::erase_if(ready, [&](const Provider* p) { return p->id != only; });
  std::stable_partition(ready.begin(), ready.end(), [&](const Provider* p) { return p->id == in_use; });
  return ready;
}

void ask(const Config& base, const Provider& p, Reply& reply) {
  Config cfg = base;
  if (p.id == base.provider || set_provider(cfg, p.id, p.models[0].id, reply.error))
    list_models(cfg, reply.ids, reply.error, kTimeoutMs);
}

std::vector<Reply> ask_all(const Config& base, const std::vector<const Provider*>& providers) {
  std::vector<Reply> replies(providers.size());
  std::vector<std::thread> threads;  // not jthread: Apple's libc++ lacks it
  for (size_t i = 0; i < providers.size(); ++i)
    threads.emplace_back([&, i] { ask(base, *providers[i], replies[i]); });
  for (std::thread& t : threads) t.join();
  return replies;
}

// A listed id may be followed, after two spaces, by a note in parentheses.
ListedModel listed_model(const std::string& provider, std::string id) {
  std::string note;
  if (const size_t at = id.find("  ("); at != std::string::npos) {
    note = id.substr(at + 2);
    id.resize(at);
  }
  return {provider, std::move(id), std::move(note)};
}

void add_models(const Provider& p, const Reply& reply, ModelList& out) {
  for (const std::string& id : reply.ids) out.models.push_back(listed_model(p.id, id));
  if (!reply.ids.empty()) return;
  out.problems.push_back(p.label + ": " + (reply.error.empty() ? "it listed no models" : reply.error));
  for (const ProviderModel& m : p.models) out.models.push_back({p.id, m.id, "suggested; the list couldn't be loaded"});
}

}  // namespace

ModelList connected_models(const Config& base, const std::string& only) {
  const std::vector<const Provider*> providers = providers_to_ask(base.provider, only);
  const std::vector<Reply> replies = ask_all(base, providers);
  ModelList out;
  for (size_t i = 0; i < providers.size(); ++i) add_models(*providers[i], replies[i], out);
  return out;
}

}  // namespace ax
